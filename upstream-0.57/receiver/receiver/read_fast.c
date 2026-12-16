#ifndef READ_FAST_C
#define READ_FAST_C
/* ---- Receiver 88: reading a file the fast way ----------------------------
 * Receiver App 0.6's read test (2026-11-24, 8 GB off the M.2): through the system's cache
 * 408 MB/s with 8 readers, which is how 87 read; with O_DIRECT 1816 MB/s for one reader and
 * 3216 for eight in 1 MB pieces on 2.3 cores; in pieces of 8 MB and up, eight or more readers
 * fell to about 2000 on 5 to 10 cores. So: O_DIRECT, 1 MB a read, eight reads at once at most.
 * The buffer has to be 64 KB aligned; a read O_DIRECT refuses (a file's odd-sized end) goes
 * again through the cache. */
#define READ_PIECE   ((size_t)1 << 20)
#define READ_AT_ONCE 8
static pthread_mutex_t read_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t read_gate_cond = PTHREAD_COND_INITIALIZER;
static int read_gate_in;

__attribute__((unused)) static int read_open(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECT);
    if (fd < 0 && errno == EINVAL) fd = open(path, O_RDONLY);
    return fd;
}

/* n bytes at off into dst: the bytes read (fewer at the file's end), or -1 with errno */
__attribute__((unused)) static ssize_t read_fast(int fd, uint8_t *dst, uint64_t off, size_t n) {
    size_t got = 0;
    while (got < n) {
        size_t part = n - got < READ_PIECE ? n - got : READ_PIECE;
        pthread_mutex_lock(&read_gate_lock);
        while (read_gate_in >= READ_AT_ONCE) pthread_cond_wait(&read_gate_cond, &read_gate_lock);
        read_gate_in++;
        pthread_mutex_unlock(&read_gate_lock);
        ssize_t r = pread(fd, dst + got, part, (off_t)(off + got));
        if (r < 0 && errno == EINVAL && O_DIRECT) {
            int flags = fcntl(fd, F_GETFL);
            if (flags >= 0 && (flags & O_DIRECT)) {
                fcntl(fd, F_SETFL, flags & ~O_DIRECT);
                r = pread(fd, dst + got, part, (off_t)(off + got));
            } else errno = EINVAL;
        }
        int e = errno;
        pthread_mutex_lock(&read_gate_lock);
        read_gate_in--;
        pthread_cond_signal(&read_gate_cond);
        pthread_mutex_unlock(&read_gate_lock);
        if (r < 0 && e == EINTR) continue;
        if (r < 0) return errno = e ? e : EIO, -1;
        if (r == 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

/* a 64 KB aligned buffer of n bytes with room for a header right before it: *base is what to free() */
__attribute__((unused)) static uint8_t *read_buffer(size_t n, void **base) {
    *base = NULL;
    if (posix_memalign(base, 65536, 65536 + (n ? n : 1)) != 0) return *base = NULL, NULL;
    return (uint8_t *)*base + 65536;
}
#endif
