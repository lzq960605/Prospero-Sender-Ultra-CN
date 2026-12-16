/* receiver 74: recycled blocks (spare pool).
 *
 * 2026-10-30 PS5 runs: the M.2 (bfs) writes ~610 MB/s into files that
 * already have their blocks and ~455 MB/s into new ones, and the PS5 has no
 * posix_fallocate (ENOSYS, receiver 73), so blocks can't be reserved
 * without writing them. So the blocks of deleted games are kept: the trash
 * thread moves each large file of a deleted folder into <drive>/.pw-spare
 * instead of unlinking it (up to spare_gb in all), and a new large file on
 * that drive is a spare renamed into place and trimmed to its size, then
 * overwritten by the send.
 *
 * spare_gb (receiver.conf, live, 0-1000, default 120): the pool's cap; 0
 * keeps nothing and deletes what is there. recycle (0/1, default 1): new
 * files take spares. A write that finds the drive full (ENOSPC) empties the
 * pool and goes again, so the pool never costs space a send needs.
 * Only /mnt/ drives: the internal drive (/data, nullfs) is left as it was. */

#include <dirent.h>

#define SPARE_MIN   (64ull << 20)    /* files this large are kept */
#define SPARE_MAX   1024              /* files in the pool at most */

static int spare_gb = 120;
/* receiver 77: when a delete on a /mnt drive put large files in its trash
 * that aren't in the pool yet (mono_us of the delete; 0: none) */
static volatile uint64_t spare_refill_pending;
#define SPARE_REFILL_WAIT_US (20ull * 1000000)
static int recycle = 1;

typedef struct { char path[96]; uint64_t size; } spare_t;
static spare_t spares[SPARE_MAX];
static int spare_count;
static uint64_t spare_bytes;
static unsigned spare_serial;
static pthread_mutex_t spare_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t st_recycled;           /* files made from spares, for the log */
static int spare_purge(const char *why);

/* "/mnt/ext1/.pw-spare" for a path on /mnt/ext1; 0 when path isn't on a /mnt/ drive */
static int spare_dir_for(const char *path, char *dir, size_t size) {
    if (strncmp(path, "/mnt/", 5)) return 0;
    const char *end = strchr(path + 5, '/');
    if (!end || end == path + 5) return 0;
    snprintf(dir, size, "%.*s/.pw-spare", (int)(end - path), path);
    return 1;
}

static void spare_add_locked(const char *path, uint64_t size) {
    if (spare_count >= SPARE_MAX) return;
    snprintf(spares[spare_count].path, sizeof(spares[0].path), "%s", path);
    spares[spare_count].size = size;
    spare_count++;
    spare_bytes += size;
}

/* the trash thread, for each file of a deleted folder: 1 when it was kept
 * (renamed into the pool), 0 when it should be deleted */
static int spare_keep(const char *path, uint64_t size) {
    char dir[96], to[128];
    if (size < SPARE_MIN || !live_get(&spare_gb) || !spare_dir_for(path, dir, sizeof(dir))) return 0;
    pthread_mutex_lock(&spare_lock);
    int room = spare_count < SPARE_MAX && spare_bytes + size <= ((uint64_t)live_get(&spare_gb) << 30);
    unsigned n = ++spare_serial;
    pthread_mutex_unlock(&spare_lock);
    if (!room) return 0;
    mkdir(dir, 0777);
    snprintf(to, sizeof(to), "%s/%llu-%u", dir, (unsigned long long)mono_us(), n);
    if (rename(path, to) != 0) return 0;
    pthread_mutex_lock(&spare_lock);
    spare_add_locked(to, size);
    pthread_mutex_unlock(&spare_lock);
    return 1;
}

/* A new large file at path: a spare of its drive renamed to it (the best
 * fit: the smallest at least as large, else the largest). 1 when one was. */
static int spare_take(const char *path, uint64_t size) {
    char dir[96];
    if (!live_get(&spare_gb) && __atomic_load_n(&spare_count, __ATOMIC_RELAXED)) spare_purge("spare_gb = 0");
    if (!live_get(&recycle) || size < SPARE_MIN || !spare_dir_for(path, dir, sizeof(dir))) return 0;
    /* receiver 77: a game just deleted has its large files going into the
     * pool (svc_port's trash thread, first thing): wait for them, at most
     * SPARE_REFILL_WAIT_US after the delete */
    for (uint64_t since; (since = __atomic_load_n(&spare_refill_pending, __ATOMIC_ACQUIRE)) &&
                         mono_us() - since < SPARE_REFILL_WAIT_US;)
        usleep(20000);
    size_t dlen = strlen(dir);
    pthread_mutex_lock(&spare_lock);
    int best = -1;
    for (int i = 0; i < spare_count; i++) {
        if (strncmp(spares[i].path, dir, dlen)) continue;
        if (best < 0) { best = i; continue; }
        int fits = spares[i].size >= size, best_fits = spares[best].size >= size;
        if (fits ? (!best_fits || spares[i].size < spares[best].size)
                 : (!best_fits && spares[i].size > spares[best].size)) best = i;
    }
    spare_t got = {{0}, 0};
    if (best >= 0) {
        got = spares[best];
        spares[best] = spares[--spare_count];
        spare_bytes -= got.size;
    }
    pthread_mutex_unlock(&spare_lock);
    if (best < 0) return 0;
    char parent[1024];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) { *slash = '\0'; mkdir_p(parent); }
    if (rename(got.path, path) != 0) {
        unlink(got.path);       /* gone or unusable: out of the pool either way */
        return 0;
    }
    uint64_t n = __atomic_add_fetch(&st_recycled, 1, __ATOMIC_RELAXED);
    if (n <= 3 || n % 25 == 0) {
        char line[1300];
        snprintf(line, sizeof(line), "spare: %s made from a %.0f MB spare (%llu so far, pool %.1f GB in %d files)", path,
                 (double)got.size / 1048576.0, (unsigned long long)n, (double)spare_bytes / 1073741824.0, spare_count);
        lan_log(line, "", 0);
    }
    return 1;
}

/* Deletes the whole pool (the drive is full, or spare_gb is 0): the files removed */
static int spare_purge(const char *why) {
    pthread_mutex_lock(&spare_lock);
    int n = spare_count;
    uint64_t bytes = spare_bytes;
    spare_t *copy = n ? malloc(sizeof(spare_t) * (size_t)n) : NULL;
    if (copy) memcpy(copy, spares, sizeof(spare_t) * (size_t)n);
    if (copy || !n) { spare_count = 0; spare_bytes = 0; }
    pthread_mutex_unlock(&spare_lock);
    if (!copy) return 0;
    for (int i = 0; i < n; i++) unlink(copy[i].path);
    free(copy);
    char line[200];
    snprintf(line, sizeof(line), "spare: pool emptied (%s): %d files, %.1f GB", why, n, (double)bytes / 1073741824.0);
    lan_log(line, "", 0);
    return n;
}

/* At the start: the pool a receiver before this one left on dir's drive */
static void spare_scan(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char child[128];
    pthread_mutex_lock(&spare_lock);
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        struct stat st;
        snprintf(child, sizeof(child), "%s/%s", dir, e->d_name);
        if (stat(child, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size >= SPARE_MIN)
            spare_add_locked(child, (uint64_t)st.st_size);
    }
    int n = spare_count;
    uint64_t bytes = spare_bytes;
    pthread_mutex_unlock(&spare_lock);
    closedir(d);
    char line[200];
    snprintf(line, sizeof(line), "spare: %d files, %.1f GB of recycled blocks in %s", n, (double)bytes / 1073741824.0, dir);
    lan_log(line, "", 0);
}
