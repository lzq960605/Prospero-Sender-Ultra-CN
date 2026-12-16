/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* ---- Receiver 86: rename, copy and read-at on the service port ------------
 * What a file manager needs beside list and delete, done on the PS5 itself:
 *
 *   SVC_RENAME    body: from \0 to \0. Renames (or moves within one drive).
 *                 Answer: int32 errno (0: done).
 *   SVC_COPY      body: from \0 to \0. Starts a copy of a file or a whole
 *                 folder in the background, one at a time. Answer: int32
 *                 errno (0: started), files (u32), bytes (u64) to copy.
 *   SVC_COPYSTAT  body: "" (or "cancel"). Answer: state (u8: 0 none yet,
 *                 1 copying, 2 done, 3 failed, 4 cancelled), int32 errno,
 *                 files done (u32), files in all (u32), bytes done (u64),
 *                 bytes in all (u64).
 *   SVC_READAT    body: "<offset>\t<length>\t<path>". Answer: int32 errno,
 *                 the file's size (u64), bytes that follow (u32), the bytes.
 *                 At most SVC_READ_MAX a request; the PC asks piece by piece.
 *
 * Rename and copy take the paths delete takes (svc_trash_for: below /data/
 * or a /mnt drive, deep enough, no "..", not the trash) and never the spare
 * pool; nothing is overwritten: a destination that exists is EEXIST. */
#define SVC_RENAME   7
#define SVC_COPY     8
#define SVC_COPYSTAT 9
#define SVC_READAT   10
#define FO_BUF (8u << 20)

static int fo_path_ok(const char *path) {
    char trash[96];
    return strlen(path) < 1000 && svc_trash_for(path, trash, sizeof(trash)) && !strstr(path, "/.pw-spare");
}

/* body: from \0 to \0 (the caller ended the body with one more \0) */
static int fo_two(const char *body, uint32_t len, const char **from, const char **to) {
    size_t a = strnlen(body, len);
    if (a == 0 || a + 1 >= len) return 0;
    size_t b = strnlen(body + a + 1, len - a - 1);
    if (b == 0) return 0;
    *from = body;
    *to = body + a + 1;
    return 1;
}

static void svc_rename(int sock, const char *body, uint32_t len) {
    const char *from = "", *to = "";
    int32_t err = 0;
    struct stat st;
    if (!fo_two(body, len, &from, &to)) err = EINVAL;
    else if (!fo_path_ok(from) || !fo_path_ok(to)) err = EPERM;
    else if (lstat(from, &st) < 0) err = errno;
    else if (lstat(to, &st) == 0) err = EEXIST;
    else if (rename(from, to) < 0) err = errno;
    if (err != EINVAL) {
        char line[2300];
        snprintf(line, sizeof(line), "service port: rename %s -> %s%s", from, to, err ? " failed" : "");
        lan_log(line, "", err);
    }
    svc_send_all(sock, &err, 4);
}

/* One copy at a time: what it is doing, for SVC_COPYSTAT */
static struct {
    char from[1024], to[1024];
    int state;                 /* 0 none yet, 1 copying, 2 done, 3 failed, 4 cancelled */
    int cancel;
    int32_t err;
    uint32_t files, total_files;
    uint64_t bytes, total;
} fo_job;
static pthread_mutex_t fo_lock = PTHREAD_MUTEX_INITIALIZER;

/* receiver 88: a copy reads past the system's cache (read_fast), and a file of 8 MB and up
 * going to the M.2 is written as the receiver writes its own: blocks reserved, O_DIRECT, 8 MB
 * pieces (the drive lab: 7% over not reserving; the read test: 408 MB/s through the cache).
 * The internal drive keeps the cache for writing: O_DIRECT there made 231 MB/s. */
#ifndef FO_DIRECT_TO
#define FO_DIRECT_TO "/mnt/ext"      /* the M.2 and other added drives (tests: their own folder) */
#endif
static int fo_copy_file(const char *from, const char *to) {
    int in = read_open(from);
    if (in < 0) return errno ? errno : EIO;
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (out < 0) {
        int e = errno ? errno : EIO;
        close(in);
        return e;
    }
    struct stat st;
    uint64_t size = fstat(in, &st) == 0 && st.st_size > 0 ? (uint64_t)st.st_size : 0;
    if (size >= FO_BUF && !strncmp(to, FO_DIRECT_TO, strlen(FO_DIRECT_TO))) {
#ifdef __FreeBSD__
        uint64_t args[4] = {(size + FO_BUF - 1) / FO_BUF * FO_BUF, 0, 0x80, 0};
        ioctl(out, IOCTL_ALLOCBLOCKS, args);
#endif
        if (ftruncate(out, (off_t)size) == 0 && O_DIRECT) {
            int flags = fcntl(out, F_GETFL);
            if (flags >= 0) fcntl(out, F_SETFL, flags | O_DIRECT);
        }
    }
    void *base = NULL;
    uint8_t *buf = read_buffer(FO_BUF, &base);
    int err = buf ? 0 : ENOMEM;
    uint64_t at = 0;
    while (!err) {
        if (__atomic_load_n(&fo_job.cancel, __ATOMIC_ACQUIRE)) { err = ECANCELED; break; }
        ssize_t r = read_fast(in, buf, at, FO_BUF);
        if (r < 0) { err = errno ? errno : EIO; break; }
        if (r == 0) break;
        for (ssize_t done = 0; done < r;) {
            ssize_t n = pwrite(out, buf + done, (size_t)(r - done), (off_t)(at + (uint64_t)done));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EINVAL && O_DIRECT) {         /* O_DIRECT and the file's odd-sized end */
                int flags = fcntl(out, F_GETFL);
                if (flags >= 0 && (flags & O_DIRECT)) {
                    fcntl(out, F_SETFL, flags & ~O_DIRECT);
                    continue;
                }
                errno = EINVAL;
            }
            if (n <= 0) { err = n < 0 && errno ? errno : EIO; break; }
            done += n;
            __atomic_add_fetch(&fo_job.bytes, (uint64_t)n, __ATOMIC_RELEASE);
        }
        at += (uint64_t)r;
    }
    free(base);
    close(in);
    if (close(out) < 0 && !err) err = errno ? errno : EIO;
    if (err) unlink(to);
    else __atomic_add_fetch(&fo_job.files, 1, __ATOMIC_RELEASE);
    return err;
}

/* A file, a symlink (made anew, never followed) or a folder with all in it */
static int fo_copy_tree(const char *from, const char *to, int depth) {
    struct stat st;
    if (depth > 48) return ELOOP;
    if (lstat(from, &st) < 0) return errno ? errno : EIO;
    if (S_ISLNK(st.st_mode)) {
        char target[1024];
        ssize_t n = rx_readlink(from, target, sizeof(target) - 1);
        if (n < 0) return errno ? errno : EIO;
        target[n] = '\0';
        if (rx_symlink(target, to) < 0) return errno ? errno : EIO;
        __atomic_add_fetch(&fo_job.files, 1, __ATOMIC_RELEASE);
        __atomic_add_fetch(&fo_job.bytes, (uint64_t)st.st_size, __ATOMIC_RELEASE);     /* as the total counts it */
        return 0;
    }
    if (S_ISREG(st.st_mode)) return fo_copy_file(from, to);
    if (!S_ISDIR(st.st_mode)) return 0;            /* a device or a socket: left out */
    if (mkdir(to, 0777) < 0) return errno ? errno : EIO;
    DIR *d = opendir(from);
    if (!d) return errno ? errno : EIO;
    int err = 0;
    struct dirent *e;
    char *a = malloc(2200);                         /* not on the stack: folders nest */
    if (!a) err = ENOMEM;
    while (!err && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *b = a + 1100;
        if ((size_t)snprintf(a, 1100, "%s/%s", from, e->d_name) >= 1100 ||
            (size_t)snprintf(b, 1100, "%s/%s", to, e->d_name) >= 1100) err = ENAMETOOLONG;
        else err = fo_copy_tree(a, b, depth + 1);
    }
    free(a);
    closedir(d);
    return err;
}

static void *fo_copy_thread(void *arg) {
    (void)arg;
    uint64_t t0 = mono_us();
    int err = fo_copy_tree(fo_job.from, fo_job.to, 0);
    if (err) {                                      /* what was copied so far goes again: no half copies */
        uint32_t f = 0, left = 0;
        uint64_t b = 0;
        svc_tree(fo_job.to, 1, &f, &b, &left);
    }
    char line[2400];
    double s = (double)(mono_us() - t0) / 1e6;
    uint64_t bytes = __atomic_load_n(&fo_job.bytes, __ATOMIC_ACQUIRE);
    snprintf(line, sizeof(line), "service port: copy %s -> %s: %u files, %llu MB in %.1f s (%.0f MB/s)%s", fo_job.from,
             fo_job.to, __atomic_load_n(&fo_job.files, __ATOMIC_ACQUIRE), (unsigned long long)(bytes >> 20), s,
             s > 0 ? (double)bytes / 1048576.0 / s : 0.0, err == ECANCELED ? ", cancelled" : err ? ", failed" : "");
    lan_log(line, "", err == ECANCELED ? 0 : err);
    pthread_mutex_lock(&fo_lock);
    fo_job.err = err;
    fo_job.state = !err ? 2 : err == ECANCELED ? 4 : 3;
    pthread_mutex_unlock(&fo_lock);
    return NULL;
}

static void svc_copy(int sock, const char *body, uint32_t len) {
    const char *from = "", *to = "";
    int32_t err = 0;
    uint32_t files = 0, left = 0;
    uint64_t bytes = 0;
    struct stat st;
    if (!fo_two(body, len, &from, &to)) err = EINVAL;
    else if (!fo_path_ok(from) || !fo_path_ok(to)) err = EPERM;
    else if (lstat(from, &st) < 0) err = errno;
    else if (lstat(to, &st) == 0) err = EEXIST;
    else {
        size_t n = strlen(from);                    /* a folder into itself would never end */
        if (!strncmp(to, from, n) && (to[n] == '/' || to[n] == '\0')) err = EINVAL;
    }
    if (!err) {
        pthread_mutex_lock(&fo_lock);
        if (fo_job.state == 1) {
            err = EBUSY;
        } else {
            svc_tree(from, 0, &files, &bytes, &left);
            memset(&fo_job, 0, sizeof(fo_job));
            snprintf(fo_job.from, sizeof(fo_job.from), "%s", from);
            snprintf(fo_job.to, sizeof(fo_job.to), "%s", to);
            fo_job.total_files = files;
            fo_job.total = bytes;
            fo_job.state = 1;
            pthread_t tid;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 1u << 20);
            if (pthread_create(&tid, &attr, fo_copy_thread, NULL) != 0) {
                fo_job.state = 0;
                err = EAGAIN;
            } else {
                pthread_detach(tid);
            }
            pthread_attr_destroy(&attr);
        }
        pthread_mutex_unlock(&fo_lock);
    }
    uint8_t out[4 + 4 + 8];
    memcpy(out, &err, 4);
    memcpy(out + 4, &files, 4);
    memcpy(out + 8, &bytes, 8);
    svc_send_all(sock, out, sizeof(out));
}

static void svc_copystat(int sock, const char *body, uint32_t len) {
    (void)len;
    if (!strcmp(body, "cancel")) __atomic_store_n(&fo_job.cancel, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&fo_lock);
    uint8_t state = (uint8_t)fo_job.state;
    int32_t err = fo_job.err;
    uint32_t total_files = fo_job.total_files;
    uint64_t total = fo_job.total;
    pthread_mutex_unlock(&fo_lock);
    uint32_t files = __atomic_load_n(&fo_job.files, __ATOMIC_ACQUIRE);
    uint64_t bytes = __atomic_load_n(&fo_job.bytes, __ATOMIC_ACQUIRE);
    uint8_t out[1 + 4 + 4 + 4 + 8 + 8];
    out[0] = state;
    memcpy(out + 1, &err, 4);
    memcpy(out + 5, &files, 4);
    memcpy(out + 9, &total_files, 4);
    memcpy(out + 13, &bytes, 8);
    memcpy(out + 21, &total, 8);
    svc_send_all(sock, out, sizeof(out));
}

static void svc_readat(int sock, const char *body, uint32_t len) {
    (void)len;
    char *end;
    int32_t err = 0;
    uint64_t size = 0;
    uint32_t got = 0;
    uint8_t *data = NULL;
    void *data_base = NULL;
    const char *path = "";
    unsigned long long off = strtoull(body, &end, 10), want = 0;
    if (*end != '\t') {
        err = EINVAL;
    } else {
        want = strtoull(end + 1, &end, 10);
        if (*end != '\t') err = EINVAL;
        else path = end + 1;
    }
    if (!err && (path[0] != '/' || has_dotdot(path) || want > SVC_READ_MAX)) err = EPERM;
    if (!err) {
        int fd = read_open(path);           /* receiver 88: as OP_READAT reads */
        struct stat st;
        if (fd < 0) {
            err = errno ? errno : EIO;
        } else if (fstat(fd, &st) < 0) {
            err = errno ? errno : EIO;
        } else if (!S_ISREG(st.st_mode)) {
            err = EISDIR;
        } else {
            size = (uint64_t)st.st_size;
            uint64_t n = off < size ? size - off : 0;
            if (n > want) n = want;
            data = read_buffer((size_t)n, &data_base);
            if (!data) err = ENOMEM;
            else {
                ssize_t r = read_fast(fd, data, off, (size_t)n);
                if (r < 0) err = errno ? errno : EIO;
                else got = (uint32_t)r;
            }
            if (err) got = 0;
        }
        if (fd >= 0) close(fd);
    }
    uint8_t head[4 + 8 + 4];
    memcpy(head, &err, 4);
    memcpy(head + 4, &size, 8);
    memcpy(head + 12, &got, 4);
    if (svc_send_all(sock, head, sizeof(head)) == 0 && got) svc_send_all(sock, data, got);
    free(data_base);
}
