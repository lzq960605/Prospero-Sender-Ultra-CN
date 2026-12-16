/*
 * internal_bench2.c — Follow-up: read vs write, AIO via libkernel, mount flags
 *
 * T10: Read vs Write on /user/data (distinguishes QoS throttle vs crypto)
 * T11: sceKernelAio via sceKernelDlsym(0x2001, ...) from libkernel
 * T12: getfsstat dump for /user vs /mnt/ext1 mount flags
 *
 * Call: internal_bench2_run(work_dir, report_path)
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <dlfcn.h>

#ifndef O_DIRECT
#define O_DIRECT 0x00010000
#endif

static FILE *ib2_log_fp;
static void ib2_say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s\n", buf);
    if (ib2_log_fp) { fprintf(ib2_log_fp, "%s\n", buf); fflush(ib2_log_fp); }
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- T10: Read vs Write ---- */
typedef struct {
    const char *path;
    size_t chunk;
    size_t total;
    int thread_id;
    int threads;
    double mb_per_sec;
} rw_arg_t;

static void *read_worker(void *arg) {
    rw_arg_t *a = (rw_arg_t *)arg;
    int fd = open(a->path, O_RDONLY | O_DIRECT);
    if (fd < 0) fd = open(a->path, O_RDONLY);
    if (fd < 0) { a->mb_per_sec = -1; return NULL; }

    void *buf;
    posix_memalign(&buf, 65536, a->chunk);

    size_t per_thread = a->total / a->threads;
    size_t offset = per_thread * a->thread_id;
    size_t end = offset + per_thread;

    double t0 = mono_sec();
    size_t done = 0;
    for (size_t off = offset; off < end; off += a->chunk) {
        size_t n = (off + a->chunk <= end) ? a->chunk : (end - off);
        ssize_t r = pread(fd, buf, n, (off_t)off);
        if (r > 0) done += (size_t)r;
        if (r <= 0) break;
    }
    double elapsed = mono_sec() - t0;
    a->mb_per_sec = (double)done / (1024.0 * 1024.0) / (elapsed > 0.001 ? elapsed : 0.001);

    free(buf);
    close(fd);
    return NULL;
}

static void t10_read_vs_write(const char *work_dir) {
    ib2_say("--- T10: Read vs Write on /user/data (2 GB, O_DIRECT) ---");

    char path[512];
    snprintf(path, sizeof(path), "%s/t10_rw.bin", work_dir);
    mkdir(work_dir, 0777);

    /* write 2 GB file first */
    size_t total = 2048ULL * 1024 * 1024;
    size_t chunk = 16 * 1024 * 1024;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT, 0666);
    if (fd < 0) fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) { ib2_say("T10: can't create %s: %s", path, strerror(errno)); return; }

    void *buf;
    posix_memalign(&buf, 65536, chunk);
    memset(buf, 0xAB, chunk);

    double t0 = mono_sec();
    for (size_t off = 0; off < total; off += chunk) {
        pwrite(fd, buf, chunk, (off_t)off);
    }
    fsync(fd);
    double w_elapsed = mono_sec() - t0;
    double w_mbs = (double)total / (1024.0 * 1024.0) / w_elapsed;
    close(fd);
    ib2_say("T10 write 1T 16MB O_DIRECT                     %3.0f MB/s  (%.2fs, %zu MB)", w_mbs, w_elapsed, total / (1024*1024));

    /* read back: 1 thread */
    {
        rw_arg_t a = { path, chunk, total, 0, 1, 0 };
        read_worker(&a);
        ib2_say("T10 read  1T 16MB O_DIRECT                     %3.0f MB/s  (2048 MB)", a.mb_per_sec);
    }

    /* read back: 8 threads */
    {
        int nt = 8;
        pthread_t t[8];
        rw_arg_t args[8];
        for (int i = 0; i < nt; i++) {
            args[i] = (rw_arg_t){ path, chunk, total, i, nt, 0 };
            pthread_create(&t[i], NULL, read_worker, &args[i]);
        }
        double sum = 0;
        for (int i = 0; i < nt; i++) {
            pthread_join(t[i], NULL);
            sum += args[i].mb_per_sec;
        }
        ib2_say("T10 read  8T 16MB O_DIRECT                     %3.0f MB/s  (2048 MB, aggregate)", sum);
    }

    unlink(path);
    free(buf);
}

/* ---- T11: AIO via sceKernelDlsym ---- */
static void t11_aio(const char *work_dir) {
    ib2_say("--- T11: sceKernelAio via libkernel (1 GB) ---");

    /* resolve sceKernelDlsym */
    int (*p_dlsym)(int handle, const char *name, void **addr) = NULL;
    void *lk = dlopen("libkernel.sprx", RTLD_LAZY);
    if (!lk) lk = dlopen("libkernel_web.sprx", RTLD_LAZY);
    if (!lk) lk = dlopen("libkernel_sys.sprx", RTLD_LAZY);
    if (!lk) {
        ib2_say("T11: SKIP (can't dlopen libkernel: %s)", dlerror());
        return;
    }
    p_dlsym = dlsym(lk, "sceKernelDlsym");
    if (!p_dlsym) {
        ib2_say("T11: SKIP (sceKernelDlsym not found in libkernel)");
        dlclose(lk);
        return;
    }

    /* resolve AIO functions from libkernel handle 0x2001 */
    void *fn_init = NULL, *fn_submit = NULL, *fn_wait = NULL, *fn_delete = NULL;
    p_dlsym(0x2001, "sceKernelAioInitializeImpl", &fn_init);
    p_dlsym(0x2001, "sceKernelAioSubmitWriteCommands", &fn_submit);
    p_dlsym(0x2001, "sceKernelAioWaitRequest", &fn_wait);
    p_dlsym(0x2001, "sceKernelAioDeleteRequest", &fn_delete);

    ib2_say("T11: sceKernelAioInitializeImpl=%p submit=%p wait=%p delete=%p",
            fn_init, fn_submit, fn_wait, fn_delete);

    if (!fn_submit || !fn_wait) {
        /* try handle 0 (RTLD_DEFAULT equivalent) */
        p_dlsym(0, "sceKernelAioSubmitWriteCommands", &fn_submit);
        p_dlsym(0, "sceKernelAioWaitRequest", &fn_wait);
        p_dlsym(0, "sceKernelAioDeleteRequest", &fn_delete);
        ib2_say("T11: retry handle 0: submit=%p wait=%p delete=%p", fn_submit, fn_wait, fn_delete);
    }

    if (!fn_submit || !fn_wait) {
        ib2_say("T11: SKIP (AIO symbols not resolved from libkernel)");
        dlclose(lk);
        return;
    }

    /* try init */
    if (fn_init) {
        int rc = ((int (*)(void *, int))fn_init)(NULL, 0);
        ib2_say("T11: sceKernelAioInitializeImpl(NULL, 0) = 0x%08x", (unsigned)rc);
    }

    ib2_say("T11: AIO symbols resolved — integration test needed (struct layouts unknown on 11.40)");
    ib2_say("T11: submit=%p wait=%p delete=%p init=%p", fn_submit, fn_wait, fn_delete, fn_init);

    dlclose(lk);
}

/* ---- T12: Mount flags dump ---- */
static void t12_mounts(void) {
    ib2_say("--- T12: Mount flags /user vs /mnt/ext1 ---");

    struct statfs *mounts = NULL;
    int n = getfsstat(NULL, 0, MNT_NOWAIT);
    if (n <= 0) { ib2_say("T12: getfsstat failed"); return; }

    mounts = calloc(n, sizeof(struct statfs));
    n = getfsstat(mounts, n * sizeof(struct statfs), MNT_NOWAIT);

    for (int i = 0; i < n; i++) {
        const char *mp = mounts[i].f_mntonname;
        if (!strcmp(mp, "/user") || !strcmp(mp, "/mnt/ext1") ||
            !strcmp(mp, "/") || !strncmp(mp, "/user/", 6)) {
            ib2_say("T12: %-30s  fstype=%-10s  flags=0x%08lx  bsize=%lu  blocks=%lu  bfree=%lu  bavail=%lu",
                    mp,
                    mounts[i].f_fstypename,
                    (unsigned long)mounts[i].f_flags,
                    (unsigned long)mounts[i].f_bsize,
                    (unsigned long)mounts[i].f_blocks,
                    (unsigned long)mounts[i].f_bfree,
                    (unsigned long)mounts[i].f_bavail);
            ib2_say("T12:   from=%-30s  owner=%d  namemax=%u",
                    mounts[i].f_mntfromname,
                    mounts[i].f_owner,
                    mounts[i].f_namemax);
        }
    }
    free(mounts);
}

/* ---- entry point ---- */
int internal_bench2_run(const char *work_dir, const char *report_path) {
    ib2_log_fp = fopen(report_path, "w");
    ib2_say("=== PS5 Internal NVMe Follow-up Suite ===");
    ib2_say("work_dir: %s", work_dir);

    t10_read_vs_write(work_dir);
    t11_aio(work_dir);
    t12_mounts();

    ib2_say("=== DONE ===");
    if (ib2_log_fp) fclose(ib2_log_fp);
    ib2_log_fp = NULL;
    return 0;
}
