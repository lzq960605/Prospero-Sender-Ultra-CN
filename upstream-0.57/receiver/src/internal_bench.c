/*
 * internal_bench.c — PS5 Internal NVMe / BFS Write Bottleneck Isolation Suite
 *
 * Isolates why /user (internal SSD) caps around 180-230 MB/s while /mnt/ext1 (M.2)
 * hits 837-2200 MB/s. Tests 8 hypotheses in ~60-90s and cleans up all temp files:
 *
 *   T1: Baseline (1T, 1 fd, 4 MB, O_DIRECT)
 *   T2: Chunk size sweep (64 KB, 256 KB, 1 MB, 4 MB, 16 MB, 32 MB, O_DIRECT)
 *   T3: O_DIRECT vs Buffered (write-only & total-with-fsync, 4 MB & 16 MB)
 *   T4: Multi-thread SAME file — shared fd vs per-thread fd (4T, 8T, 12T)
 *   T5: Multi-FILE parallel (1, 2, 4, 8 separate files) — separates vnode lock vs global throttle
 *   T6: Allocation mode — fresh grow vs ftruncate-sparse vs overwrite preallocated
 *   T7: Vectored pwritev() (16 x 1 MB gather per syscall)
 *   T8: PS5 native AIO (sceKernelAioSubmitWriteCommands, LOW/MID/HIGH prio, QD=4 & QD=16)
 *
 * Integration:
 *   - Call `internal_bench_run("/user/data/prospero-sender/ibench", "/data/prospero-sender/ibench-report.txt", NULL)`
 *     from the receiver app (or pass a real BFS app.pkg path as 3rd arg to also benchmark BFS container writes
 *     starting at offset 65536).
 *   - Or compile standalone with -DINTERNAL_BENCH_MAIN for CLI/payload execution.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <dlfcn.h>

#ifndef O_DIRECT
#define O_DIRECT 0x00010000
#endif

#define IB_ALIGN        65536u
#define IB_SIZE_1G      (1024ULL * 1024ULL * 1024ULL)
#define IB_SIZE_2G      (2048ULL * 1024ULL * 1024ULL)
#define IB_BFS_BOUNDARY(e) ((e) == EINVAL || (e) == 45 || (e) == 95)

/* ---- logging ---- */
static FILE *ib_log_fp = NULL;

static void ib_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    fprintf(stdout, "[ibench] %s\n", buf);
    fflush(stdout);
    if (ib_log_fp) {
        fprintf(ib_log_fp, "%s\n", buf);
        fflush(ib_log_fp);
    }
}

static double ib_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void *ib_alloc_buf(size_t sz) {
    void *p = NULL;
    if (posix_memalign(&p, IB_ALIGN, sz) != 0 || !p) return NULL;
    /* Non-zero incompressible-ish pattern so controller/compression can't cheat */
    uint64_t *q = (uint64_t *)p;
    uint64_t x = 0x9e3779b97f4a7c15ULL;
    size_t n = sz / sizeof(uint64_t);
    for (size_t i = 0; i < n; i++) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        q[i] = x * 0x2545F4914F6CDD1DULL;
    }
    return p;
}

static int ib_open_write(const char *path, int direct, int create_trunc) {
    int flags = O_WRONLY;
    if (create_trunc) flags |= O_CREAT | O_TRUNC;
    if (direct) flags |= O_DIRECT;
    int fd = open(path, flags, 0666);
    if (fd < 0 && direct) {
        /* fallback check */
        ib_log("  WARN: O_DIRECT open failed on %s (%s), retrying buffered", path, strerror(errno));
        fd = open(path, flags & ~O_DIRECT, 0666);
    }
    return fd;
}

/* ---- T1 / T2 / T3 / T6 single-thread helper ---- */
static void ib_run_single(const char *label, const char *path, uint64_t total_bytes,
                          size_t chunk_sz, int direct, int pre_mode /* 0=fresh, 1=ftruncate, 2=overwrite */) {
    void *buf = ib_alloc_buf(chunk_sz);
    if (!buf) {
        ib_log("%-42s SKIP (alloc %zu failed)", label, chunk_sz);
        return;
    }

    int create_trunc = (pre_mode != 2);
    int fd = ib_open_write(path, direct, create_trunc);
    if (fd < 0) {
        ib_log("%-42s FAIL open: %s", label, strerror(errno));
        free(buf);
        return;
    }

    if (pre_mode == 1) {
        if (ftruncate(fd, (off_t)total_bytes) != 0)
            ib_log("  WARN: ftruncate failed: %s", strerror(errno));
    }

    double t0 = ib_now();
    uint64_t done = 0;
    int err = 0;
    while (done < total_bytes) {
        size_t len = chunk_sz;
        if (done + len > total_bytes) len = (size_t)(total_bytes - done);
        ssize_t w = pwrite(fd, buf, len, (off_t)done);
        if (w != (ssize_t)len) {
            err = errno ? errno : EIO;
            break;
        }
        done += (uint64_t)w;
    }
    double t1 = ib_now();
    fsync(fd);
    double t2 = ib_now();
    close(fd);
    free(buf);

    double dt_w = (t1 - t0) > 0.001 ? (t1 - t0) : 0.001;
    double dt_s = (t2 - t0) > 0.001 ? (t2 - t0) : 0.001;
    double mb = (double)done / 1048576.0;
    if (err) {
        ib_log("%-42s ERR=%d (%s) after %.0f MB (%.0f MB/s)", label, err, strerror(err), mb, mb / dt_w);
    } else if (direct) {
        ib_log("%-42s %6.0f MB/s  (%.2fs, %.0f MB)", label, mb / dt_s, dt_s, mb);
    } else {
        ib_log("%-42s %6.0f MB/s  (write %.0f MB/s, +fsync %.2fs)", label, mb / dt_s, mb / dt_w, dt_s);
    }
}

/* ---- T4 / T5 multi-thread worker ---- */
typedef struct {
    int tid;
    int shared_fd;          /* >= 0 to use shared fd, -1 to open own fd */
    char path[512];
    int direct;
    uint64_t start_off;
    uint64_t bytes;
    size_t chunk_sz;
    uint64_t written;
    int err;
} ib_worker_t;

static void *ib_worker_fn(void *arg) {
    ib_worker_t *w = (ib_worker_t *)arg;
    void *buf = ib_alloc_buf(w->chunk_sz);
    if (!buf) { w->err = ENOMEM; return NULL; }

    int fd = w->shared_fd;
    int own_fd = 0;
    if (fd < 0) {
        /* If each thread has its own file (start_off == 0 & separate path), create it;
         * if multiple fds to the same file, open existing without O_TRUNC. */
        int flags = O_WRONLY | (w->direct ? O_DIRECT : 0);
        if (w->start_off == 0) flags |= O_CREAT;
        fd = open(w->path, flags, 0666);
        if (fd < 0) { w->err = errno; free(buf); return NULL; }
        own_fd = 1;
    }

    uint64_t done = 0;
    while (done < w->bytes) {
        size_t len = w->chunk_sz;
        if (done + len > w->bytes) len = (size_t)(w->bytes - done);
        ssize_t n = pwrite(fd, buf, len, (off_t)(w->start_off + done));
        if (n != (ssize_t)len) {
            w->err = errno ? errno : EIO;
            break;
        }
        done += (uint64_t)n;
    }

    if (own_fd) {
        fsync(fd);
        close(fd);
    }
    w->written = done;
    free(buf);
    return NULL;
}

static void ib_run_mt(const char *label, const char *dir, int nthreads, int mode,
                      /* mode: 0=same file shared fd, 1=same file per-thread fd, 2=separate files */
                      uint64_t total_bytes, size_t chunk_sz, int direct) {
    if (nthreads > 16) nthreads = 16;
    ib_worker_t workers[16];
    pthread_t th[16];
    memset(workers, 0, sizeof(workers));

    char shared_path[512];
    snprintf(shared_path, sizeof(shared_path), "%s/mt_shared.bin", dir);
    int shared_fd = -1;

    uint64_t per_thread = (total_bytes / (uint64_t)nthreads) & ~(uint64_t)(IB_ALIGN - 1);
    if (mode == 0 || mode == 1) {
        shared_fd = ib_open_write(shared_path, direct, 1);
        if (shared_fd < 0) {
            ib_log("%-42s FAIL open: %s", label, strerror(errno));
            return;
        }
        ftruncate(shared_fd, (off_t)(per_thread * (uint64_t)nthreads));
        if (mode == 1) {
            close(shared_fd);
            shared_fd = -1;
        }
    }

    double t0 = ib_now();
    for (int i = 0; i < nthreads; i++) {
        workers[i].tid = i;
        workers[i].direct = direct;
        workers[i].chunk_sz = chunk_sz;
        workers[i].bytes = per_thread;
        if (mode == 0) {
            workers[i].shared_fd = shared_fd;
            workers[i].start_off = (uint64_t)i * per_thread;
            snprintf(workers[i].path, sizeof(workers[i].path), "%s", shared_path);
        } else if (mode == 1) {
            workers[i].shared_fd = -1;
            workers[i].start_off = (uint64_t)i * per_thread;
            snprintf(workers[i].path, sizeof(workers[i].path), "%s", shared_path);
        } else {
            workers[i].shared_fd = -1;
            workers[i].start_off = 0;
            snprintf(workers[i].path, sizeof(workers[i].path), "%s/mt_file_%02d.bin", dir, i);
            unlink(workers[i].path);
        }
        pthread_create(&th[i], NULL, ib_worker_fn, &workers[i]);
    }

    uint64_t sum = 0;
    int any_err = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(th[i], NULL);
        sum += workers[i].written;
        if (workers[i].err && !any_err) any_err = workers[i].err;
    }

    if (shared_fd >= 0) {
        fsync(shared_fd);
        close(shared_fd);
    }
    double dt = ib_now() - t0;
    if (dt < 0.001) dt = 0.001;

    /* cleanup */
    if (mode == 0 || mode == 1) {
        unlink(shared_path);
    } else {
        for (int i = 0; i < nthreads; i++) unlink(workers[i].path);
    }

    double mb = (double)sum / 1048576.0;
    if (any_err) {
        ib_log("%-42s ERR=%d (%s) after %.0f MB (%.0f MB/s)", label, any_err, strerror(any_err), mb, mb / dt);
    } else {
        ib_log("%-42s %6.0f MB/s  (%.2fs, %.0f MB)", label, mb / dt, dt, mb);
    }
}

/* ---- T7: pwritev() vectored gather ---- */
static void ib_run_pwritev(const char *label, const char *path, uint64_t total_bytes, int iov_cnt, size_t seg_sz) {
    struct iovec iov[16];
    if (iov_cnt > 16) iov_cnt = 16;
    for (int i = 0; i < iov_cnt; i++) {
        iov[i].iov_base = ib_alloc_buf(seg_sz);
        iov[i].iov_len = seg_sz;
        if (!iov[i].iov_base) {
            for (int j = 0; j < i; j++) free(iov[j].iov_base);
            ib_log("%-42s SKIP (alloc failed)", label);
            return;
        }
    }

    int fd = ib_open_write(path, 1, 1);
    if (fd < 0) {
        ib_log("%-42s FAIL open: %s", label, strerror(errno));
        for (int i = 0; i < iov_cnt; i++) free(iov[i].iov_base);
        return;
    }

    size_t step = (size_t)iov_cnt * seg_sz;
    double t0 = ib_now();
    uint64_t done = 0;
    int err = 0;
    while (done + step <= total_bytes) {
        ssize_t w = pwritev(fd, iov, iov_cnt, (off_t)done);
        if (w != (ssize_t)step) { err = errno ? errno : EIO; break; }
        done += (uint64_t)w;
    }
    fsync(fd);
    double dt = ib_now() - t0;
    close(fd);
    unlink(path);
    for (int i = 0; i < iov_cnt; i++) free(iov[i].iov_base);

    if (dt < 0.001) dt = 0.001;
    double mb = (double)done / 1048576.0;
    if (err) ib_log("%-42s ERR=%d (%s)", label, err, strerror(err));
    else     ib_log("%-42s %6.0f MB/s  (%.2fs, %.0f MB)", label, mb / dt, dt, mb);
}

/* ---- T8: PS5 Native AIO (sceKernelAioSubmitWriteCommands) ---- */
typedef struct {
    int64_t offset;
    size_t  nbyte;
    void   *buf;
    int     fd;
    int     _pad;
} ib_aio_req_t;

typedef int32_t ib_aio_id_t;
typedef int (*fn_aio_submit_t)(ib_aio_req_t *reqs, size_t count, int prio, ib_aio_id_t *ids);
typedef int (*fn_aio_wait_t)(ib_aio_id_t id, int *state, uint32_t *usec);
typedef int (*fn_aio_del_t)(ib_aio_id_t id, int *state);

static void ib_run_aio(const char *label, const char *path, uint64_t total_bytes,
                       size_t chunk_sz, int qd, int prio) {
    fn_aio_submit_t p_submit = (fn_aio_submit_t)dlsym(RTLD_DEFAULT, "sceKernelAioSubmitWriteCommands");
    fn_aio_wait_t   p_wait   = (fn_aio_wait_t)dlsym(RTLD_DEFAULT, "sceKernelAioWaitRequest");
    fn_aio_del_t    p_del    = (fn_aio_del_t)dlsym(RTLD_DEFAULT, "sceKernelAioDeleteRequest");

    if (!p_submit || !p_wait) {
        ib_log("%-42s SKIP (sceKernelAio symbols not resolved)", label);
        return;
    }
    if (qd > 16) qd = 16;

    void *bufs[16] = {0};
    for (int i = 0; i < qd; i++) {
        bufs[i] = ib_alloc_buf(chunk_sz);
        if (!bufs[i]) {
            for (int j = 0; j < i; j++) free(bufs[j]);
            ib_log("%-42s SKIP (alloc failed)", label);
            return;
        }
    }

    int fd = ib_open_write(path, 1, 1);
    if (fd < 0) {
        ib_log("%-42s FAIL open: %s", label, strerror(errno));
        for (int i = 0; i < qd; i++) free(bufs[i]);
        return;
    }
    ftruncate(fd, (off_t)total_bytes);

    ib_aio_req_t reqs[16];
    ib_aio_id_t  ids[16];
    double t0 = ib_now();
    uint64_t off = 0;
    int rc = 0;

    while (off < total_bytes) {
        int batch = 0;
        for (int i = 0; i < qd && off < total_bytes; i++) {
            size_t len = chunk_sz;
            if (off + len > total_bytes) len = (size_t)(total_bytes - off);
            reqs[i].offset = (int64_t)off;
            reqs[i].nbyte  = len;
            reqs[i].buf    = bufs[i];
            reqs[i].fd     = fd;
            reqs[i]._pad   = 0;
            ids[i]         = 0;
            off += len;
            batch++;
        }
        rc = p_submit(reqs, (size_t)batch, prio, ids);
        if (rc != 0) break;
        for (int i = 0; i < batch; i++) {
            int state = 0;
            rc = p_wait(ids[i], &state, NULL);
            if (p_del) p_del(ids[i], &state);
            if (rc != 0) break;
        }
        if (rc != 0) break;
    }

    fsync(fd);
    double dt = ib_now() - t0;
    close(fd);
    unlink(path);
    for (int i = 0; i < qd; i++) free(bufs[i]);

    if (dt < 0.001) dt = 0.001;
    double mb = (double)off / 1048576.0;
    if (rc != 0) {
        ib_log("%-42s FAIL rc=0x%08x after %.0f MB", label, (unsigned)rc, mb);
    } else {
        ib_log("%-42s %6.0f MB/s  (%.2fs, %.0f MB)", label, mb / dt, dt, mb);
    }
}

/* ---- T9: Optional live BFS container test (starts at 64 KB to skip FIH/SC head) ---- */
static void ib_run_bfs_probe(const char *bfs_pkg_path, size_t chunk_sz, int nthreads) {
    struct stat st;
    if (stat(bfs_pkg_path, &st) != 0 || st.st_size < (off_t)(128ULL << 20)) {
        ib_log("BFS probe skipped: %s not usable", bfs_pkg_path);
        return;
    }
    /* Cap probe to 1 GB (or half the container) starting at offset 65536 */
    uint64_t max_bytes = IB_SIZE_1G;
    if ((uint64_t)st.st_size < max_bytes + (128ULL << 20))
        max_bytes = ((uint64_t)st.st_size - (64ULL << 20)) & ~(uint64_t)(IB_ALIGN - 1);

    char label[64];
    snprintf(label, sizeof(label), "T9 BFS %dT per-fd %zuMB O_DIRECT", nthreads, chunk_sz >> 20);

    ib_worker_t workers[16];
    pthread_t th[16];
    memset(workers, 0, sizeof(workers));
    if (nthreads > 16) nthreads = 16;

    uint64_t per_thread = (max_bytes / (uint64_t)nthreads) & ~(uint64_t)(IB_ALIGN - 1);
    double t0 = ib_now();
    for (int i = 0; i < nthreads; i++) {
        workers[i].tid = i;
        workers[i].shared_fd = -1;
        workers[i].direct = 1;
        workers[i].chunk_sz = chunk_sz;
        workers[i].start_off = 65536ULL + (uint64_t)i * per_thread;
        workers[i].bytes = per_thread;
        snprintf(workers[i].path, sizeof(workers[i].path), "%s", bfs_pkg_path);
        pthread_create(&th[i], NULL, ib_worker_fn, &workers[i]);
    }
    uint64_t sum = 0;
    int err = 0;
    for (int i = 0; i < nthreads; i++) {
        pthread_join(th[i], NULL);
        sum += workers[i].written;
        if (workers[i].err && !err) err = workers[i].err;
    }
    double dt = ib_now() - t0;
    if (dt < 0.001) dt = 0.001;
    double mb = (double)sum / 1048576.0;
    if (err && !IB_BFS_BOUNDARY(err))
        ib_log("%-42s ERR=%d (%s) after %.0f MB", label, err, strerror(err), mb);
    else
        ib_log("%-42s %6.0f MB/s  (%.2fs, %.0f MB)", label, mb / dt, dt, mb);
}

/* ---- Entry point ---- */
int internal_bench_run(const char *work_dir, const char *report_path, const char *optional_bfs_pkg) {
    mkdir(work_dir, 0777);
    if (report_path && *report_path)
        ib_log_fp = fopen(report_path, "w");

    ib_log("=== PS5 Internal NVMe / BFS Bottleneck Suite ===");
    ib_log("work_dir: %s", work_dir);

    char fpath[512];
    snprintf(fpath, sizeof(fpath), "%s/single.bin", work_dir);

    /* T1 + T2: Chunk size sweep (O_DIRECT, 1T, 1 GB) */
    ib_log("--- T1/T2: Single-thread O_DIRECT chunk sweep (1 GB) ---");
    ib_run_single("T2a 1T  64KB O_DIRECT", fpath, IB_SIZE_1G, 64ULL << 10, 1, 0);
    ib_run_single("T2b 1T 256KB O_DIRECT", fpath, IB_SIZE_1G, 256ULL << 10, 1, 0);
    ib_run_single("T2c 1T   1MB O_DIRECT", fpath, IB_SIZE_1G, 1ULL << 20, 1, 0);
    ib_run_single("T1  1T   4MB O_DIRECT (baseline)", fpath, IB_SIZE_1G, 4ULL << 20, 1, 0);
    ib_run_single("T2d 1T  16MB O_DIRECT", fpath, IB_SIZE_1G, 16ULL << 20, 1, 0);
    ib_run_single("T2e 1T  32MB O_DIRECT", fpath, IB_SIZE_1G, 32ULL << 20, 1, 0);

    /* T3: Buffered vs O_DIRECT */
    ib_log("--- T3: Buffered + fsync vs O_DIRECT (1 GB) ---");
    ib_run_single("T3a 1T   4MB buffered+fsync", fpath, IB_SIZE_1G, 4ULL << 20, 0, 0);
    ib_run_single("T3b 1T  16MB buffered+fsync", fpath, IB_SIZE_1G, 16ULL << 20, 0, 0);

    /* T6: Allocation mode (uses existing single.bin for T6c overwrite) */
    ib_log("--- T6: Allocation mode (grow vs ftruncate-sparse vs overwrite, 1 GB) ---");
    ib_run_single("T6a 1T   4MB O_DIRECT fresh-grow", fpath, IB_SIZE_1G, 4ULL << 20, 1, 0);
    ib_run_single("T6c 1T   4MB O_DIRECT overwrite-alloc", fpath, IB_SIZE_1G, 4ULL << 20, 1, 2);
    ib_run_single("T6b 1T   4MB O_DIRECT ftruncate-sparse", fpath, IB_SIZE_1G, 4ULL << 20, 1, 1);
    unlink(fpath);

    /* T4: Multi-thread SAME file (shared fd vs per-thread fd) */
    ib_log("--- T4: Multi-thread SAME file (shared fd vs per-thread fd, 2 GB) ---");
    ib_run_mt("T4a  4T same-file shared-fd   4MB", work_dir, 4,  0, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T4b  4T same-file per-fd      4MB", work_dir, 4,  1, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T4c  8T same-file shared-fd   4MB", work_dir, 8,  0, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T4d  8T same-file per-fd      4MB", work_dir, 8,  1, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T4e 12T same-file per-fd     16MB", work_dir, 12, 1, IB_SIZE_2G, 16ULL << 20, 1);

    /* T5: Multi-FILE parallel (vnode lock vs global /user throttle) */
    ib_log("--- T5: Multi-FILE parallel O_DIRECT (2 GB total) ---");
    ib_run_mt("T5a  1 file   1T  4MB O_DIRECT", work_dir, 1, 2, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T5b  2 files  2T  4MB O_DIRECT", work_dir, 2, 2, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T5c  4 files  4T  4MB O_DIRECT", work_dir, 4, 2, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T5d  8 files  8T  4MB O_DIRECT", work_dir, 8, 2, IB_SIZE_2G, 4ULL << 20, 1);
    ib_run_mt("T5e  8 files  8T 16MB O_DIRECT", work_dir, 8, 2, IB_SIZE_2G, 16ULL << 20, 1);

    /* T7: Vectored pwritev() */
    ib_log("--- T7: Vectored pwritev() (1 GB) ---");
    ib_run_pwritev("T7  1T pwritev 16x1MB O_DIRECT", fpath, IB_SIZE_1G, 16, 1ULL << 20);

    /* T8: PS5 Native AIO (prio: 1=LOW, 2=MID, 3=HIGH) */
    ib_log("--- T8: PS5 Native AIO (sceKernelAioSubmitWriteCommands, 1 GB) ---");
    ib_run_aio("T8a AIO QD=4  prio=LOW(1)   4MB", fpath, IB_SIZE_1G, 4ULL << 20, 4,  1);
    ib_run_aio("T8b AIO QD=4  prio=MID(2)   4MB", fpath, IB_SIZE_1G, 4ULL << 20, 4,  2);
    ib_run_aio("T8c AIO QD=4  prio=HIGH(3)  4MB", fpath, IB_SIZE_1G, 4ULL << 20, 4,  3);
    ib_run_aio("T8d AIO QD=16 prio=HIGH(3)  4MB", fpath, IB_SIZE_1G, 4ULL << 20, 16, 3);
    ib_run_aio("T8e AIO QD=8  prio=HIGH(3) 16MB", fpath, IB_SIZE_1G, 16ULL << 20, 8, 3);

    /* T9: Optional live BFS container comparison */
    if (optional_bfs_pkg && *optional_bfs_pkg) {
        ib_log("--- T9: Live BFS container (%s) ---", optional_bfs_pkg);
        ib_run_bfs_probe(optional_bfs_pkg, 4ULL << 20, 1);
        ib_run_bfs_probe(optional_bfs_pkg, 16ULL << 20, 1);
        ib_run_bfs_probe(optional_bfs_pkg, 4ULL << 20, 8);
        ib_run_bfs_probe(optional_bfs_pkg, 16ULL << 20, 12);
    }

    ib_log("=== DONE ===");
    rmdir(work_dir);
    if (ib_log_fp) {
        fclose(ib_log_fp);
        ib_log_fp = NULL;
    }
    return 0;
}

#ifdef INTERNAL_BENCH_MAIN
int main(int argc, char **argv) {
    const char *dir = (argc > 1) ? argv[1] : "/user/data/prospero-sender/ibench";
    const char *rep = (argc > 2) ? argv[2] : "/data/prospero-sender/ibench-report.txt";
    const char *bfs = (argc > 3) ? argv[3] : NULL;
    return internal_bench_run(dir, rep, bfs);
}
#endif
