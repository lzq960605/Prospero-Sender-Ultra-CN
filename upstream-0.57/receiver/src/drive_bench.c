/* Prospero Receiver App 0.2: the M.2 write test.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Asked for by writing /data/prospero-sender/bench-request.conf (its first number: GB per run, 2-9,
 * 8 when there is none). Test data is made in game memory first, then written to
 * /mnt/ext1/.pw-bench with 1, 2, 4, 8, 16 and 24 writers, a file each, the way the receiver
 * writes large files (blocks reserved, O_DIRECT, 8 MB pieces), then once more for three times
 * as long with the fastest count. Every file is deleted. Results: bench-report.txt beside it. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#define BENCH_REQUEST "/data/prospero-sender/bench-request.conf"
#define BENCH_REPORT  "/data/prospero-sender/bench-report.txt"
#define BENCH_DIR     "/mnt/ext1/.pw-bench"
#define BENCH_BLOCK   ((size_t)64 << 20)
#define BENCH_PIECE   ((size_t)8 << 20)
#define BENCH_ALLOCBLOCKS 0xC02066A1ul          /* the receiver's "reserve" */
#define BENCH_WRITERS_MAX 24

static void bench_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void bench_say(const char *format, ...) {
    char line[700];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    int fd = open(BENCH_REPORT, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    if (write(fd, line, (size_t)n) == n) fsync(fd);
    close(fd);
}

static double bench_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

typedef struct {
    int id, writers, fd, err, reserved;
    uint64_t bytes, written;
    uint8_t **blocks;
    int nblocks;
    volatile int *go;
    volatile int ready;
    char path[128];
} bench_writer_t;

static void *bench_writer(void *arg) {
    bench_writer_t *w = arg;
    snprintf(w->path, sizeof(w->path), BENCH_DIR "/bench-%02d-of-%02d.bin", w->id + 1, w->writers);
    unlink(w->path);
    w->fd = open(w->path, O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT, 0666);
    if (w->fd < 0) w->err = errno ? errno : EIO;
    if (!w->err) {
        uint64_t args[4] = {(w->bytes + BENCH_PIECE - 1) / BENCH_PIECE * BENCH_PIECE, 0, 0x80, 0};
        w->reserved = ioctl(w->fd, BENCH_ALLOCBLOCKS, args) == 0;
        if (ftruncate(w->fd, (off_t)w->bytes) < 0) w->err = errno ? errno : EIO;
    }
    w->ready = 1;
    while (!*w->go) usleep(500);
    for (uint64_t at = 0; !w->err && at < w->bytes; at += BENCH_PIECE) {
        const uint8_t *from = w->blocks[((uint64_t)w->id * 5 + at / BENCH_BLOCK) % (uint64_t)w->nblocks] + (at % BENCH_BLOCK);
        size_t todo = BENCH_PIECE, done = 0;
        while (done < todo) {
            ssize_t n = pwrite(w->fd, from + done, todo - done, (off_t)(at + done));
            if (n <= 0) {
                w->err = errno ? errno : EIO;
                break;
            }
            done += (size_t)n;
        }
        w->written += done;
    }
    if (w->fd >= 0) {
        if (!w->err && fsync(w->fd) < 0 && errno != EINVAL) w->err = errno;
        close(w->fd);
    }
    return NULL;
}

/* One run: writers files of total/writers bytes each. The MB/s, or -1 when it failed. */
static double bench_run(int writers, uint64_t total, uint8_t **blocks, int nblocks, const char *label) {
    static bench_writer_t w[BENCH_WRITERS_MAX];
    pthread_t tid[BENCH_WRITERS_MAX];
    volatile int go = 0;
    uint64_t each = total / (uint64_t)writers / BENCH_PIECE * BENCH_PIECE;
    memset(w, 0, sizeof(w));
    int started = 0;
    for (int i = 0; i < writers; i++) {
        w[i].id = i;
        w[i].writers = writers;
        w[i].bytes = each;
        w[i].blocks = blocks;
        w[i].nblocks = nblocks;
        w[i].go = &go;
        w[i].fd = -1;
        if (pthread_create(&tid[i], NULL, bench_writer, &w[i]) != 0) break;
        started++;
    }
    double opening = bench_now();
    for (int waited = 0; waited < 60000; waited++) {        /* every file open and reserved before the clock starts */
        int ready = 0;
        for (int i = 0; i < started; i++) ready += w[i].ready;
        if (ready == started) break;
        usleep(1000);
    }
    double began = bench_now();
    go = 1;
    for (int i = 0; i < started; i++) pthread_join(tid[i], NULL);
    double took = bench_now() - began;
    uint64_t written = 0;
    int err = 0, reserved = 0;
    for (int i = 0; i < started; i++) {
        written += w[i].written;
        reserved += w[i].reserved;
        if (w[i].err && !err) err = w[i].err;
    }
    double removing = bench_now();
    for (int i = 0; i < started; i++) unlink(w[i].path);
    double removed = bench_now() - removing;
    double rate = took > 0 ? (double)written / 1048576.0 / took : 0;
    if (err || started < writers) {
        bench_say("%s%2d writers: FAILED after %.1f GB (%s)", label, writers, (double)written / 1073741824.0,
                  err ? strerror(err) : "a writer thread could not start");
        return -1;
    }
    bench_say("%s%2d writers: %6.0f MB/s  (%.1f GB in %.2f s; opening and reserving %.2f s, %d of %d reserved; deleting %.2f s)",
              label, writers, rate, (double)written / 1073741824.0, took, began - opening, reserved, started, removed);
    return rate;
}

static void bench_all(int gb) {
    unlink(BENCH_REPORT);
    bench_say("M.2 write test: %d GB per run, test data in game memory, files in " BENCH_DIR, gb);
    mkdir(BENCH_DIR, 0777);
    uint64_t total = (uint64_t)gb << 30;
    int want = (int)(total / BENCH_BLOCK), nblocks = 0;
    uint8_t **blocks = calloc((size_t)want, sizeof(*blocks));
    if (!blocks) {
        bench_say("FAILED: no memory for the block list");
        bench_say("done");
        return;
    }
    double filling = bench_now();
    uint64_t seed = 0x9E3779B97F4A7C15ull ^ (uint64_t)time(NULL);
    for (; nblocks < want; nblocks++) {
        void *p = NULL;
        if (posix_memalign(&p, 65536, BENCH_BLOCK) != 0 || !p) break;
        uint64_t *words = p;
        for (size_t i = 0; i < BENCH_BLOCK / 8; i++) {       /* data that doesn't compress or repeat */
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            words[i] = seed;
        }
        blocks[nblocks] = p;
    }
    bench_say("memory: %d MB of test data made in %.1f s%s", (int)((uint64_t)nblocks * BENCH_BLOCK >> 20), bench_now() - filling,
              nblocks < want ? " (less than asked: the blocks are written more than once)" : "");
    if (nblocks >= 8) {
        static const int counts[] = {1, 2, 4, 8, 16, 24};
        double best = 0;
        int best_writers = 0;
        for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
            double rate = bench_run(counts[i], total, blocks, nblocks, "");
            if (rate > best) {
                best = rate;
                best_writers = counts[i];
            }
        }
        if (best_writers) {
            double rate = bench_run(best_writers, total * 3, blocks, nblocks, "sustained, ");
            bench_say("result: fastest with %d writers, %.0f MB/s over %d GB; %.0f MB/s over %d GB", best_writers, best, gb,
                      rate > 0 ? rate : 0.0, gb * 3);
        } else bench_say("result: no run finished");
    } else bench_say("FAILED: under 512 MB of memory for test data");
    for (int i = 0; i < nblocks; i++) free(blocks[i]);
    free(blocks);
    rmdir(BENCH_DIR);
    bench_say("done");
}

/* ---- Receiver App 0.5: the drive lab ------------------------------------
 * The first test found the M.2 level at about 2,000 MB/s from 4 writers up. This one looks for
 * anything that moves that: it writes 6 GB again and again, each time changing one thing
 * (piece size, the system's cache, reserving, writing over old files, one file for all
 * writers, zeros, priority, three other ways of writing), then the internal drive for
 * comparison, then 18 GB the fastest way. Asked for with "lab" in bench-request.conf. */
#include <aio.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/uio.h>

#define LAB_DIR_INTERNAL "/data/prospero-sender/.pw-bench"
enum { LAB_PWRITE, LAB_PWRITEV, LAB_MMAP, LAB_AIO };

typedef struct {
    const char *name;
    int writers;
    size_t piece;
    int direct, reserve, shared, overwrite, zeros, nice0, internal, method;
    uint64_t total;
} lab_case_t;

typedef struct {
    const lab_case_t *c;
    int id, fd, err, reserved, keep;        /* keep: 1 the files stay (to be written over), 2 they are there already */
    uint64_t bytes, base, written;
    uint8_t **blocks;
    int nblocks;
    volatile int *go;
    volatile int ready;
    char path[128];
} lab_writer_t;

static int (*lab_aio_write)(struct aiocb *);
static int (*lab_aio_error)(const struct aiocb *);
static ssize_t (*lab_aio_return)(struct aiocb *);
static int lab_aio_looked;

static const uint8_t *lab_source(const lab_writer_t *w, uint64_t at) {
    if (w->c->zeros) return w->blocks[w->nblocks];          /* one block of zeros, kept after the others */
    return w->blocks[((uint64_t)w->id * 5 + at / BENCH_BLOCK) % (uint64_t)w->nblocks] + (at % BENCH_BLOCK);
}

static void *lab_writer(void *arg) {
    lab_writer_t *w = arg;
    const lab_case_t *c = w->c;
    const char *dir = c->internal ? LAB_DIR_INTERNAL : BENCH_DIR;
    if (c->shared) snprintf(w->path, sizeof(w->path), "%s/lab-shared.bin", dir);
    else snprintf(w->path, sizeof(w->path), "%s/lab-%02d.bin", dir, w->id + 1);
    int flags = (c->method == LAB_MMAP ? O_RDWR : O_WRONLY) | (c->direct ? O_DIRECT : 0);
    if (c->shared || w->keep == 2) {
        w->fd = open(w->path, flags);                       /* made and sized before the clock starts */
    } else {
        unlink(w->path);
        w->fd = open(w->path, flags | O_CREAT | O_TRUNC, 0666);
    }
    if (w->fd < 0) w->err = errno ? errno : EIO;
    if (!w->err && !c->shared && w->keep != 2) {
        if (c->reserve) {
            uint64_t args[4] = {(w->bytes + BENCH_PIECE - 1) / BENCH_PIECE * BENCH_PIECE, 0, 0x80, 0};
            w->reserved = ioctl(w->fd, BENCH_ALLOCBLOCKS, args) == 0;
        }
        if (ftruncate(w->fd, (off_t)w->bytes) < 0) w->err = errno ? errno : EIO;
    }
    w->ready = 1;
    while (!*w->go) usleep(500);
    size_t piece = c->piece;
    if (w->err) {
    } else if (c->method == LAB_MMAP) {
        uint8_t *map = mmap(NULL, (size_t)w->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd, (off_t)w->base);
        if (map == MAP_FAILED) {
            w->err = errno ? errno : EIO;
        } else {
            for (uint64_t at = 0; at < w->bytes; at += piece) {
                memcpy(map + at, lab_source(w, at), piece);
                w->written += piece;
            }
            if (msync(map, (size_t)w->bytes, MS_SYNC) < 0) w->err = errno ? errno : EIO;
            munmap(map, (size_t)w->bytes);
        }
    } else if (c->method == LAB_AIO) {
        enum { DEPTH = 4 };
        struct aiocb cb[DEPTH];
        int busy[DEPTH] = {0};
        uint64_t at = 0;
        int flying = 0;
        double waited = bench_now();
        if (!lab_aio_write || !lab_aio_error || !lab_aio_return) w->err = ENOSYS;
        while (!w->err && (at < w->bytes || flying)) {
            int moved = 0;
            for (int i = 0; i < DEPTH && !w->err; i++) {
                if (busy[i]) {
                    int e = lab_aio_error(&cb[i]);
                    if (e == EINPROGRESS) continue;
                    ssize_t n = lab_aio_return(&cb[i]);
                    busy[i] = 0;
                    flying--;
                    moved = 1;
                    if (e || n != (ssize_t)piece) w->err = e ? e : EIO;
                    else w->written += piece;
                }
                if (!busy[i] && at < w->bytes && !w->err) {
                    memset(&cb[i], 0, sizeof(cb[i]));
                    cb[i].aio_fildes = w->fd;
                    cb[i].aio_buf = (void *)(uintptr_t)lab_source(w, at);
                    cb[i].aio_nbytes = piece;
                    cb[i].aio_offset = (off_t)(w->base + at);
                    if (lab_aio_write(&cb[i]) < 0) {
                        w->err = errno ? errno : EIO;
                        break;
                    }
                    busy[i] = 1;
                    flying++;
                    at += piece;
                    moved = 1;
                }
            }
            if (moved) waited = bench_now();
            else if (bench_now() - waited > 30) w->err = ETIMEDOUT;
            else usleep(200);
        }
    } else {
        for (uint64_t at = 0; !w->err && at < w->bytes; at += piece) {
            const uint8_t *from = lab_source(w, at);
            size_t done = 0;
            while (done < piece) {
                ssize_t n;
                if (c->method == LAB_PWRITEV && !done) {
                    struct iovec parts[8];
                    for (int i = 0; i < 8; i++) {
                        parts[i].iov_base = (void *)(uintptr_t)(from + (piece / 8) * (size_t)i);
                        parts[i].iov_len = piece / 8;
                    }
                    n = pwritev(w->fd, parts, 8, (off_t)(w->base + at));
                } else {
                    n = pwrite(w->fd, from + done, piece - done, (off_t)(w->base + at + done));
                }
                if (n <= 0) {
                    w->err = errno ? errno : EIO;
                    break;
                }
                done += (size_t)n;
            }
            w->written += done;
        }
    }
    if (w->fd >= 0) {
        if (!w->err && fsync(w->fd) < 0 && errno != EINVAL) w->err = errno;
        close(w->fd);
    }
    return NULL;
}

/* Every CPU's ticks (user, nice, system, interrupt, idle), the kernel's threads included: what the
 * app's own figure can't show, such as the console encrypting what goes to the M.2. */
#define LAB_CPUS_MAX 32
#ifdef __FreeBSD__
#include <sys/sysctl.h>
static int lab_cpu_ticks(long *ticks) {
    size_t len = sizeof(long) * 5 * LAB_CPUS_MAX;
    if (sysctlbyname("kern.cp_times", ticks, &len, NULL, 0) < 0) return 0;
    return (int)(len / sizeof(long) / 5);
}
#else
static int lab_cpu_ticks(long *ticks) {
    (void)ticks;
    return 0;                               /* the PC test build has no such figure */
}
#endif

static double lab_cpu(void) {
    struct rusage u;
    if (getrusage(RUSAGE_SELF, &u) < 0) return 0;
    return (double)u.ru_utime.tv_sec + (double)u.ru_utime.tv_usec / 1e6 + (double)u.ru_stime.tv_sec + (double)u.ru_stime.tv_usec / 1e6;
}

/* One pass of a case. keep as in lab_writer_t. The MB/s, or -1 (said when it counts). */
static double lab_pass(const lab_case_t *c, uint8_t **blocks, int nblocks, int keep, int say, const char *label) {
    static lab_writer_t w[BENCH_WRITERS_MAX];
    pthread_t tid[BENCH_WRITERS_MAX];
    volatile int go = 0;
    uint64_t each = c->total / (uint64_t)c->writers / BENCH_BLOCK * BENCH_BLOCK;
    const char *dir = c->internal ? LAB_DIR_INTERNAL : BENCH_DIR;
    mkdir(dir, 0777);
    memset(w, 0, sizeof(w));
    int shared_ok = 1, shared_reserved = 0;
    char shared_path[128];
    snprintf(shared_path, sizeof(shared_path), "%s/lab-shared.bin", dir);
    if (c->shared) {                                        /* one file for every writer: made, reserved and sized here */
        unlink(shared_path);
        int fd = open(shared_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) shared_ok = 0;
        else {
            uint64_t args[4] = {each * (uint64_t)c->writers, 0, 0x80, 0};
            if (c->reserve) shared_reserved = ioctl(fd, BENCH_ALLOCBLOCKS, args) == 0;
            if (ftruncate(fd, (off_t)(each * (uint64_t)c->writers)) < 0) shared_ok = 0;
            close(fd);
        }
    }
    int started = 0;
    for (int i = 0; shared_ok && i < c->writers; i++) {
        w[i].c = c;
        w[i].id = i;
        w[i].bytes = each;
        w[i].base = c->shared ? each * (uint64_t)i : 0;
        w[i].blocks = blocks;
        w[i].nblocks = nblocks;
        w[i].go = &go;
        w[i].fd = -1;
        w[i].keep = keep;
        if (pthread_create(&tid[i], NULL, lab_writer, &w[i]) != 0) break;
        started++;
    }
    for (int waited = 0; waited < 60000; waited++) {
        int ready = 0;
        for (int i = 0; i < started; i++) ready += w[i].ready;
        if (ready == started) break;
        usleep(1000);
    }
    int nice_was = 0;
    if (c->nice0) {
        errno = 0;
        nice_was = getpriority(PRIO_PROCESS, 0);
        setpriority(PRIO_PROCESS, 0, 0);
    }
    static long ticks0[5 * LAB_CPUS_MAX], ticks1[5 * LAB_CPUS_MAX];
    int cpus = lab_cpu_ticks(ticks0);
    double cpu0 = lab_cpu(), began = bench_now();
    go = 1;
    for (int i = 0; i < started; i++) pthread_join(tid[i], NULL);
    double took = bench_now() - began, cpu = lab_cpu() - cpu0;
    char whole[96] = "the whole PS5's CPU not readable";
    if (cpus > 0 && lab_cpu_ticks(ticks1) == cpus) {
        double busy_cores = 0, busiest = 0;
        for (int i = 0; i < cpus; i++) {
            long all = 0;
            for (int k = 0; k < 5; k++) all += ticks1[i * 5 + k] - ticks0[i * 5 + k];
            double busy = all > 0 ? 1.0 - (double)(ticks1[i * 5 + 4] - ticks0[i * 5 + 4]) / (double)all : 0;
            busy_cores += busy;
            if (busy > busiest) busiest = busy;
        }
        snprintf(whole, sizeof(whole), "the whole PS5 %.1f of %d cores, the busiest core %.0f%%", busy_cores, cpus, busiest * 100.0);
    }
    if (c->nice0) setpriority(PRIO_PROCESS, 0, nice_was);
    uint64_t written = 0;
    int err = 0, reserved = shared_reserved ? started : 0;
    for (int i = 0; i < started; i++) {
        written += w[i].written;
        reserved += w[i].reserved;
        if (w[i].err && !err) err = w[i].err;
    }
    if (keep != 1) {
        for (int i = 0; i < started; i++) unlink(w[i].path);
        unlink(shared_path);
    }
    if (!shared_ok || err || started < c->writers) {
        if (say) bench_say("%-40s not possible here: %s", c->name, !shared_ok ? "the file could not be made" : err ? strerror(err) : "a thread could not start");
        return -1;
    }
    double rate = took > 0 ? (double)written / 1048576.0 / took : 0;
    if (say)
        bench_say("%s%-40s %5.0f MB/s   %.1f GB in %.2f s; CPU: the app %.1f cores, %s; %d of %d reserved", label, c->name, rate,
                  (double)written / 1073741824.0, took, took > 0 ? cpu / took : 0.0, whole, reserved, started);
    return rate;
}

static void lab_all(void) {
    unlink(BENCH_REPORT);
    bench_say("M.2 drive lab: 6 GB a run, one thing changed at a time (the first line is the way the receiver writes)");
    if (!lab_aio_looked) {
        lab_aio_looked = 1;
        lab_aio_write = (int (*)(struct aiocb *))dlsym(RTLD_DEFAULT, "aio_write");
        lab_aio_error = (int (*)(const struct aiocb *))dlsym(RTLD_DEFAULT, "aio_error");
        lab_aio_return = (ssize_t (*)(struct aiocb *))dlsym(RTLD_DEFAULT, "aio_return");
    }
    mkdir(BENCH_DIR, 0777);
    const uint64_t total = (uint64_t)6 << 30;
    const int want = (int)(total / BENCH_BLOCK);
    int nblocks = 0;
    uint8_t **blocks = calloc((size_t)want + 1, sizeof(*blocks));
    if (!blocks) {
        bench_say("FAILED: no memory for the block list");
        bench_say("done");
        return;
    }
    uint64_t seed = 0x9E3779B97F4A7C15ull ^ (uint64_t)time(NULL);
    for (; nblocks < want; nblocks++) {
        void *p = NULL;
        if (posix_memalign(&p, (size_t)2 << 20, BENCH_BLOCK) != 0 || !p) break;
        uint64_t *words = p;
        for (size_t i = 0; i < BENCH_BLOCK / 8; i++) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            words[i] = seed;
        }
        blocks[nblocks] = p;
    }
    void *zeros = NULL;
    if (nblocks >= 8 && posix_memalign(&zeros, (size_t)2 << 20, BENCH_BLOCK) == 0 && zeros) memset(zeros, 0, BENCH_BLOCK);
    if (nblocks < 8 || !zeros) {
        bench_say("FAILED: not enough memory for the test data");
    } else {
        blocks[nblocks] = zeros;
        const size_t MB = (size_t)1 << 20;
        /*  name                                    writers piece  direct reserve shared over zeros nice0 internal method   total */
        const lab_case_t cases[] = {
            {"as the receiver writes (8 MB pieces)", 8, 8 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 256 KB", 8, MB / 4, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 1 MB", 8, 1 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 4 MB", 8, 4 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 16 MB", 8, 16 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 32 MB", 8, 32 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 64 MB", 8, 64 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 64 MB, 4 writers", 4, 64 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 64 MB, 16 writers", 16, 64 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"pieces of 1 MB, 16 writers", 16, 1 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"space not reserved first", 8, 8 * MB, 1, 0, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"through the system's cache", 8, 8 * MB, 0, 1, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"through the cache, not reserved", 8, 8 * MB, 0, 0, 0, 0, 0, 0, 0, LAB_PWRITE, total},
            {"over files that are there already", 8, 8 * MB, 1, 1, 0, 1, 0, 0, 0, LAB_PWRITE, total},
            {"one file, 8 writers in it", 8, 8 * MB, 1, 1, 1, 0, 0, 0, 0, LAB_PWRITE, total},
            {"one file, 16 writers in it", 16, 8 * MB, 1, 1, 1, 0, 0, 0, 0, LAB_PWRITE, total},
            {"zeros in place of data", 8, 8 * MB, 1, 1, 0, 0, 1, 0, 0, LAB_PWRITE, total},
            {"normal priority (the receiver runs low)", 8, 8 * MB, 1, 1, 0, 0, 0, 1, 0, LAB_PWRITE, total},
            {"each piece as 8 parts in one call", 8, 8 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_PWRITEV, total},
            {"the file mapped into memory", 8, 8 * MB, 0, 1, 0, 0, 0, 0, 0, LAB_MMAP, total},
            {"asynchronous writes, 4 at once a writer", 8, 8 * MB, 1, 1, 0, 0, 0, 0, 0, LAB_AIO, total},
            {"the internal drive, for comparison", 4, 8 * MB, 1, 0, 0, 0, 0, 0, 1, LAB_PWRITE, total / 2},
        };
        const int count = (int)(sizeof(cases) / sizeof(cases[0]));
        double base = 0, best = 0;
        int best_case = -1;
        for (int i = 0; i < count; i++) {
            double rate;
            if (cases[i].overwrite) {
                rate = lab_pass(&cases[i], blocks, nblocks, 1, 0, "") < 0 ? -1 : 0;        /* made, not counted */
                rate = lab_pass(&cases[i], blocks, nblocks, rate < 0 ? 0 : 2, 1, "");      /* written over, counted, then deleted */
            } else {
                rate = lab_pass(&cases[i], blocks, nblocks, 0, 1, "");
            }
            if (i == 0) base = rate;
            if (!cases[i].internal && !cases[i].zeros && rate > best) {
                best = rate;
                best_case = i;
            }
        }
        if (best_case >= 0) {
            lab_case_t longer = cases[best_case];
            longer.total = total * 3;
            double rate;
            if (longer.overwrite) {
                rate = lab_pass(&longer, blocks, nblocks, 1, 0, "") < 0 ? -1 : 0;
                rate = lab_pass(&longer, blocks, nblocks, rate < 0 ? 0 : 2, 1, "18 GB: ");
            } else {
                rate = lab_pass(&longer, blocks, nblocks, 0, 1, "18 GB: ");
            }
            bench_say("result: the receiver's way %.0f MB/s; the fastest \"%s\" %.0f MB/s (%+.0f%%), %.0f MB/s over 18 GB", base,
                      cases[best_case].name, best, base > 0 ? (best / base - 1.0) * 100.0 : 0.0, rate > 0 ? rate : 0.0);
        } else bench_say("result: no run finished");
    }
    for (int i = 0; i <= nblocks; i++) free(blocks[i]);
    free(blocks);
    rmdir(BENCH_DIR);
    rmdir(LAB_DIR_INTERNAL);
    bench_say("done");
}

/* ---- Receiver App 0.6: the read test ------------------------------------
 * The lab found every way of writing level at about 2,000 MB/s, one writer at about half of
 * that. This reads back: 8 files of 1 GB are written to the M.2 the receiver's way, then
 * read with 1 to 16 readers, a few piece sizes, eight readers in one file, and the internal
 * drive for comparison. Reads at the write test's speed point at something both directions
 * pass through; much faster reads leave the writing path. Asked for with "read". */
#define READ_FILES 8
#define READ_FILE_BYTES ((uint64_t)1 << 30)
enum { READ_APART, READ_HALVES, READ_ONE_FILE };

typedef struct {
    const char *name;
    int readers, layout;
    size_t piece;
    int direct, internal, files;
} read_case_t;

typedef struct {
    const read_case_t *c;
    int id, err;
    uint64_t got;
    uint8_t *buffer;
    volatile int *go;
    volatile int ready;
} read_reader_t;

/* reads [from, from + length) of one file; 0 or an errno */
static int read_span(read_reader_t *r, int file, uint64_t from, uint64_t length) {
    char path[128];
    snprintf(path, sizeof(path), "%s/lab-%02d.bin", r->c->internal ? LAB_DIR_INTERNAL : BENCH_DIR, file + 1);
    int fd = open(path, O_RDONLY | (r->c->direct ? O_DIRECT : 0));
    if (fd < 0) return errno ? errno : EIO;
    int err = 0;
    for (uint64_t at = 0; !err && at < length;) {
        size_t want = length - at < r->c->piece ? (size_t)(length - at) : r->c->piece;
        ssize_t n = pread(fd, r->buffer, want, (off_t)(from + at));
        if (n < 0) err = errno ? errno : EIO;
        else if (n == 0) err = EIO;                         /* the file is shorter than it was made */
        else {
            at += (uint64_t)n;
            r->got += (uint64_t)n;
        }
    }
    close(fd);
    return err;
}

static void *read_reader(void *arg) {
    read_reader_t *r = arg;
    const read_case_t *c = r->c;
    r->ready = 1;
    while (!*r->go) usleep(500);
    if (!r->buffer) {
        r->err = ENOMEM;
    } else if (c->layout == READ_APART) {                   /* whole files, shared out between the readers */
        for (int f = r->id; !r->err && f < c->files; f += c->readers) r->err = read_span(r, f, 0, READ_FILE_BYTES);
    } else if (c->layout == READ_HALVES) {                  /* two readers a file, a half each */
        r->err = read_span(r, r->id / 2, (uint64_t)(r->id % 2) * (READ_FILE_BYTES / 2), READ_FILE_BYTES / 2);
    } else {                                                /* every reader in the first file, a part each, four times over */
        uint64_t part = READ_FILE_BYTES / (uint64_t)c->readers;
        for (int again = 0; !r->err && again < 4; again++) r->err = read_span(r, 0, part * (uint64_t)r->id, part);
    }
    return NULL;
}

static void read_pass(const read_case_t *c) {
    static read_reader_t r[BENCH_WRITERS_MAX];
    pthread_t tid[BENCH_WRITERS_MAX];
    volatile int go = 0;
    memset(r, 0, sizeof(r));
    int started = 0;
    for (int i = 0; i < c->readers; i++) {
        void *p = NULL;
        if (posix_memalign(&p, (size_t)2 << 20, c->piece) != 0) p = NULL;
        if (p) memset(p, 0, c->piece);                      /* its pages there before the clock starts */
        r[i].c = c;
        r[i].id = i;
        r[i].buffer = p;
        r[i].go = &go;
        if (pthread_create(&tid[i], NULL, read_reader, &r[i]) != 0) {
            free(p);
            break;
        }
        started++;
    }
    for (int waited = 0; waited < 60000; waited++) {
        int ready = 0;
        for (int i = 0; i < started; i++) ready += r[i].ready;
        if (ready == started) break;
        usleep(1000);
    }
    double cpu0 = lab_cpu(), began = bench_now();
    go = 1;
    for (int i = 0; i < started; i++) pthread_join(tid[i], NULL);
    double took = bench_now() - began, cpu = lab_cpu() - cpu0;
    uint64_t got = 0;
    int err = 0;
    for (int i = 0; i < started; i++) {
        got += r[i].got;
        if (r[i].err && !err) err = r[i].err;
        free(r[i].buffer);
    }
    if (err || started < c->readers) {
        bench_say("%-40s not possible here: %s", c->name, err ? strerror(err) : "a thread could not start");
        return;
    }
    bench_say("%-40s %5.0f MB/s   %.1f GB in %.2f s; CPU: the app %.1f cores", c->name, took > 0 ? (double)got / 1048576.0 / took : 0.0,
              (double)got / 1073741824.0, took, took > 0 ? cpu / took : 0.0);
}

/* the files the readers read: files of 1 GB each, written the receiver's way and left in place */
static int read_make(int internal, int files, uint8_t **blocks, int nblocks) {
    lab_case_t make = {internal ? "writing the internal drive's files" : "writing the files to read (8 writers)",
                       files, BENCH_PIECE, 1, !internal, 0, 0, 0, 0, internal, LAB_PWRITE, READ_FILE_BYTES * (uint64_t)files};
    return lab_pass(&make, blocks, nblocks, 1, 1, "") >= 0;
}

static void read_clear(int internal, int files) {
    for (int i = 0; i < files; i++) {
        char path[128];
        snprintf(path, sizeof(path), "%s/lab-%02d.bin", internal ? LAB_DIR_INTERNAL : BENCH_DIR, i + 1);
        unlink(path);
    }
    rmdir(internal ? LAB_DIR_INTERNAL : BENCH_DIR);
}

static void read_all(void) {
    unlink(BENCH_REPORT);
    bench_say("M.2 read test: 8 files of 1 GB written the receiver's way, then read back (nothing is kept in the system's cache)");
    const int want = 16;                                    /* 1 GB of test data, written around */
    int nblocks = 0;
    uint8_t **blocks = calloc((size_t)want + 1, sizeof(*blocks));
    uint64_t seed = 0x9E3779B97F4A7C15ull ^ (uint64_t)time(NULL);
    for (; blocks && nblocks < want; nblocks++) {
        void *p = NULL;
        if (posix_memalign(&p, (size_t)2 << 20, BENCH_BLOCK) != 0 || !p) break;
        uint64_t *words = p;
        for (size_t i = 0; i < BENCH_BLOCK / 8; i++) {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            words[i] = seed;
        }
        blocks[nblocks] = p;
    }
    if (!blocks || nblocks < 8) {
        bench_say("FAILED: not enough memory for the test data");
    } else if (!read_make(0, READ_FILES, blocks, nblocks)) {
        read_clear(0, READ_FILES);
    } else {
        const size_t MB = (size_t)1 << 20;
        /*  name                                  readers layout     piece  direct internal files */
        const read_case_t cases[] = {
            {"1 reader", 1, READ_APART, 8 * MB, 1, 0, READ_FILES},
            {"2 readers", 2, READ_APART, 8 * MB, 1, 0, READ_FILES},
            {"4 readers", 4, READ_APART, 8 * MB, 1, 0, READ_FILES},
            {"8 readers", 8, READ_APART, 8 * MB, 1, 0, READ_FILES},
            {"16 readers, two a file", 16, READ_HALVES, 8 * MB, 1, 0, READ_FILES},
            {"8 readers, pieces of 1 MB", 8, READ_APART, 1 * MB, 1, 0, READ_FILES},
            {"8 readers, pieces of 64 MB", 8, READ_APART, 64 * MB, 1, 0, READ_FILES},
            {"8 readers, through the system's cache", 8, READ_APART, 8 * MB, 0, 0, READ_FILES},
            {"one file, 8 readers in it", 8, READ_ONE_FILE, 8 * MB, 1, 0, READ_FILES},
            {"one file, 1 reader", 1, READ_ONE_FILE, 8 * MB, 1, 0, READ_FILES},
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) read_pass(&cases[i]);
        read_clear(0, READ_FILES);
        if (read_make(1, 4, blocks, nblocks)) {
            const read_case_t inside[] = {
                {"the internal drive, 1 reader", 1, READ_APART, 8 * MB, 1, 1, 4},
                {"the internal drive, 4 readers", 4, READ_APART, 8 * MB, 1, 1, 4},
            };
            for (size_t i = 0; i < sizeof(inside) / sizeof(inside[0]); i++) read_pass(&inside[i]);
        }
        read_clear(1, 4);
    }
    for (int i = 0; blocks && i < nblocks; i++) free(blocks[i]);
    free(blocks);
    bench_say("done");
}

static void *bench_watch(void *arg) {
    (void)arg;
    for (;;) {
        sleep(1);
        FILE *f = fopen(BENCH_REQUEST, "r");
        if (!f) continue;
        char word[16] = "";
        int gb = 8;
        if (fscanf(f, "%15s", word) != 1) word[0] = '\0';
        fclose(f);
        unlink(BENCH_REQUEST);
        if (!strncmp(word, "read", 4)) {
            read_all();                     /* 0.6: the files read back */
            continue;
        }
        if (!strncmp(word, "lab", 3)) {
            lab_all();                      /* 0.5: every way of writing, one after another */
            continue;
        }
        if (sscanf(word, "%d", &gb) != 1) gb = 8;
        if (gb < 2) gb = 2;
        if (gb > 9) gb = 9;
        bench_all(gb);
    }
    return NULL;
}

/* called once by main(), before the receiver starts */
void drive_bench_start(void) {
    pthread_t tid;
    unlink(BENCH_REQUEST);          /* one left by an earlier launch is not run again */
    if (pthread_create(&tid, NULL, bench_watch, NULL) == 0) pthread_detach(tid);
}
