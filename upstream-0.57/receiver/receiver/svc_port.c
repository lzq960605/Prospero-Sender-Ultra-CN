/* ---- Receiver 67: the service port (TCP 9031) ---------------------------
 * Two things the sender did over FTP, one request at a time, now done on
 * the PS5 itself:
 *
 *   Delete: a game's folder is renamed into a hidden trash folder on the
 *   same drive (/data/.pw-trash, /mnt/ext1/.pw-trash), which is instant, and
 *   a thread here deletes it in the background. Over FTP it was one LIST a
 *   folder and one DELE a file, over Wi-Fi: minutes for a big game.
 *
 *   Get logs: folder listings and files (or only their last bytes) in one
 *   answer each, LZ4 packed. Over FTP it was one RETR (a new data
 *   connection) a file and one LIST a folder, whole lane logs of 1-6 MB.
 *
 * On the console's own networking (Wi-Fi, its Ethernet port at 10.0.0.2):
 * the USB lanes' TCP is the receiver's own and answers only small replies.
 *
 * A request: "PWS1", op (u8), body length (u32 LE), body.
 *   SVC_DELETE  body: the path. Answer: status (u8: 1 moved to the trash,
 *               2 not there, 3 deleted in place, 0 failed), files (u32),
 *               bytes (u64), message length (u16), message.
 *   SVC_LIST    body: folders, each ending in \0. Answer: raw (u32),
 *               packed (u32; = raw: not packed), the text: for each folder
 *               "D\t<errno>\t<path>\n" then "<f|d|l>\t<size>\t<mtime>\t<name>\n".
 *   SVC_READ    body: "<tail bytes>\t<path>\0" each (tail 0: all of it).
 *               Answer: count (u32), then each: path length (u16), path,
 *               errno (i32), size (u64), offset read from (u64), raw (u32),
 *               packed (u32; = raw: not packed), the bytes.
 *   SVC_WRITE   body: the path, \0, the bytes (a .conf in /data/prospero-sender
 *               only: the sender's rtl-link.conf frame sizes). Answer: u8 1/0.
 * The connection takes requests until it closes. */
#include <dirent.h>
#ifdef __FreeBSD__
#include <sys/ioctl.h>
#include <dlfcn.h>
#endif

extern int playgo_helper_health(uint32_t *out_cpu, uint32_t *out_m2) __attribute__((weak));

static int32_t svc_read_health(uint32_t *out_cpu, uint32_t *out_m2) {
    *out_cpu = 0xFFFFFFFFu;
    *out_m2 = 0xFFFFFFFFu;
#ifdef __FreeBSD__
    /* Never issue kernel/NVMe ioctls while lanes are parked or app is exiting/suspending. */
    if (receiver_lanes_parked_flag) return 0;
#ifndef RECEIVER_PAYLOAD
    /* PKG App: delegate both CPU and M.2 NVMe temp polling to install-helper-9.elf
     * (separate root payload process on 127.0.0.1:9038) so the Syscore title process
     * never touches /dev/nvme1 or kernel thermal ioctls. */
    if (playgo_helper_health)
        (void)playgo_helper_health(out_cpu, out_m2);
    return 0;
#else
    /* Standalone Payload ELF: already a non-title root payload process. */
    static int (*get_cpu_t)(int *) = NULL;
    static int cpu_t_tried = 0;
    if (!cpu_t_tried) {
        cpu_t_tried = 1;
        get_cpu_t = (int (*)(int *))dlsym(RTLD_DEFAULT, "sceKernelGetCpuTemperature");
        if (!get_cpu_t) {
            int (*p_kdlsym)(int, const char *, void **) = (int (*)(int, const char *, void **))dlsym(RTLD_DEFAULT, "sceKernelDlsym");
            if (p_kdlsym) {
                void *addr = NULL;
                if (p_kdlsym(0x2001, "sceKernelGetCpuTemperature", &addr) == 0 && addr) get_cpu_t = (int (*)(int *))addr;
                else if (p_kdlsym(1, "sceKernelGetCpuTemperature", &addr) == 0 && addr) get_cpu_t = (int (*)(int *))addr;
            }
        }
    }
    if (get_cpu_t) {
        int t = -1;
        if (get_cpu_t(&t) == 0 && t > 0 && t < 150) *out_cpu = (uint32_t)t;
    }
    int fd = open("/dev/nvme1", O_RDONLY);
    if (fd < 0) fd = open("/dev/nvme1", O_RDWR);
    if (fd >= 0) {
        struct {
            uint8_t opc, fuse_psdt; uint16_t cid; uint32_t nsid, r2, r3;
            uint64_t mptr, prp1, prp2; uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
            uint32_t c_cdw0, c_r1; uint16_t c_sqhd, c_sqid, c_cid, c_status;
            void *buf; uint32_t len, is_read; void *driver_lock;
        } pt;
        static uint8_t page[512] __attribute__((aligned(64)));
        memset(&pt, 0, sizeof(pt));
        memset(page, 0, sizeof(page));
        pt.opc = 0x02;
        pt.nsid = 0xFFFFFFFFu;
        pt.cdw10 = 0x02u | (127u << 16);
        pt.buf = page;
        pt.len = sizeof(page);
        pt.is_read = 1;
        if (ioctl(fd, _IOWR('n', 0, pt), &pt) == 0) {
            uint16_t tk = (uint16_t)page[1] | ((uint16_t)page[2] << 8);
            int tc = (int)tk - 273;
            if (tc > 0 && tc < 150) {
                uint32_t used = page[5];
                *out_m2 = (used << 16) | ((uint32_t)tc & 0xFFFFu);
            }
        }
        close(fd);
    }
#endif
#endif
    return 0;
}
#define SVC_DELETE 1
#define SVC_LIST   2
#define SVC_READ   3
#define SVC_WRITE  4
#define SVC_DRIVE  5     /* receiver 75: "check\tMB\tfolder" / "sync\t0\tfolder": the drive check;
                            receiver 76: "wake\tMB\t/mnt/extN" reads to wake the drive */
#define SVC_LB     6     /* receiver 85: the leaderboard mailbox, lb_relay.c */
#define SVC_QUIT   99    /* 0.56: loopback-only hot-swap quit for standalone payload ELF */
#define SVC_READ_MAX (64u << 20)     /* one file's bytes in an answer, at most */
#define SVC_BODY_MAX (1u << 20)

/* An LZ4 block (what lz4.block.decompress(uncompressed_size=) reads):
 * greedy, one 4,096-entry hash table. Text logs pack 5-10x. cap must be at
 * least n + n / 255 + 16; -1 when it isn't. */
static int lz4_compress_block(const uint8_t *src, int n, uint8_t *dst, int cap) {
    enum { MINMATCH = 4, MFLIMIT = 12, LASTLITERALS = 5, HASH_BITS = 12 };
    static __thread uint32_t table[1 << HASH_BITS];
    memset(table, 0, sizeof(table));
    uint8_t *op = dst, *oend = dst + cap;
    int anchor = 0, ip = 0;
    if (n > MFLIMIT) {
        int limit = n - MFLIMIT;
        while (ip < limit) {
            uint32_t seq, at;
            memcpy(&seq, src + ip, 4);
            uint32_t h = (seq * 2654435761u) >> (32 - HASH_BITS);
            int ref = (int)table[h] - 1;
            table[h] = (uint32_t)ip + 1;
            if (ref < 0 || ip - ref > 65535 || (memcpy(&at, src + ref, 4), at != seq)) {
                ip++;
                continue;
            }
            while (ip > anchor && ref > 0 && src[ip - 1] == src[ref - 1]) ip--, ref--;
            int mlen = MINMATCH, maxm = n - LASTLITERALS - ip;
            while (mlen < maxm && src[ip + mlen] == src[ref + mlen]) mlen++;
            int lit = ip - anchor;
            if (op + 1 + lit / 255 + 1 + lit + 2 + mlen / 255 + 1 > oend) return -1;
            uint8_t *token = op++;
            if (lit >= 15) {
                *token = 15 << 4;
                int l = lit - 15;
                for (; l >= 255; l -= 255) *op++ = 255;
                *op++ = (uint8_t)l;
            } else {
                *token = (uint8_t)(lit << 4);
            }
            memcpy(op, src + anchor, (size_t)lit);
            op += lit;
            int off = ip - ref;
            *op++ = (uint8_t)off;
            *op++ = (uint8_t)(off >> 8);
            int ml = mlen - MINMATCH;
            if (ml >= 15) {
                *token |= 15;
                ml -= 15;
                for (; ml >= 255; ml -= 255) *op++ = 255;
                *op++ = (uint8_t)ml;
            } else {
                *token |= (uint8_t)ml;
            }
            ip += mlen;
            anchor = ip;
        }
    }
    int lit = n - anchor;
    if (op + 1 + lit / 255 + 1 + lit > oend) return -1;
    if (lit >= 15) {
        *op++ = 15 << 4;
        int l = lit - 15;
        for (; l >= 255; l -= 255) *op++ = 255;
        *op++ = (uint8_t)l;
    } else {
        *op++ = (uint8_t)(lit << 4);
    }
    memcpy(op, src + anchor, (size_t)lit);
    op += lit;
    return (int)(op - dst);
}

/* ---- Receiver 90: the service port over an adapter lane -----------------
 * A lane (rtl_link.c) has its own TCP, not a socket. Its connection to port
 * 9031 is served by the same code as a socket's: the "sock" the handlers
 * are given is SVC_LANE_BASE + a place in svc_lanes, and what they send is
 * gathered and goes out once per request (each send on a lane waits for the
 * PC's acknowledgement, so many small ones would crawl). */
#define SVC_LANE_BASE 0x40000000
#define SVC_LANES 64
#define SVC_LANE_FLUSH (4u << 20)
static struct {
    conn_t *conn;                   /* NULL: free */
    uint8_t *out;
    size_t len, cap;
    int failed;
} svc_lanes[SVC_LANES];
static pthread_mutex_t svc_lanes_lock = PTHREAD_MUTEX_INITIALIZER;

static int svc_lane_flush(int place) {
    conn_t *c = svc_lanes[place].conn;
    if (svc_lanes[place].len && !svc_lanes[place].failed &&
        (!c->reply_big || c->reply_big(c, svc_lanes[place].out, svc_lanes[place].len) < 0))
        svc_lanes[place].failed = 1;
    svc_lanes[place].len = 0;
    return svc_lanes[place].failed ? -1 : 0;
}

static int svc_lane_send(int place, const void *buf, size_t len) {
    if (svc_lanes[place].failed) return -1;
    if (svc_lanes[place].len + len > svc_lanes[place].cap) {
        size_t cap = svc_lanes[place].cap ? svc_lanes[place].cap : 65536;
        while (cap < svc_lanes[place].len + len) cap *= 2;
        uint8_t *more = realloc(svc_lanes[place].out, cap);
        if (!more) {
            svc_lanes[place].failed = 1;
            return -1;
        }
        svc_lanes[place].out = more;
        svc_lanes[place].cap = cap;
    }
    memcpy(svc_lanes[place].out + svc_lanes[place].len, buf, len);
    svc_lanes[place].len += len;
    return svc_lanes[place].len >= SVC_LANE_FLUSH ? svc_lane_flush(place) : 0;
}

static int svc_recv_all(int sock, void *buf, size_t len) {
    if (sock < SVC_LANE_BASE) return recv_all(sock, buf, len);
    conn_t *c = svc_lanes[sock - SVC_LANE_BASE].conn;
    return len ? c->read_all(c, buf, len) : 0;
}

static int svc_send_all(int sock, const void *buf, size_t len) {
    if (sock >= SVC_LANE_BASE) return len ? svc_lane_send(sock - SVC_LANE_BASE, buf, len) : 0;
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(sock, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* raw (u32), packed (u32), the bytes: packed when that's smaller */
static int svc_send_packed(int sock, const uint8_t *data, uint32_t len) {
    uint32_t cap = len + len / 255 + 16;
    uint8_t *packed = len >= 64 ? malloc(cap) : NULL;
    int plen = packed ? lz4_compress_block(data, (int)len, packed, (int)cap) : -1;
    int use = plen > 0 && (uint32_t)plen < len;
    uint32_t head[2] = {len, use ? (uint32_t)plen : len};
    int r = svc_send_all(sock, head, 8) < 0 || svc_send_all(sock, use ? packed : data, head[1]) < 0 ? -1 : 0;
    free(packed);
    return r;
}

/* ---- Delete ------------------------------------------------------------- */

#ifdef MUX_SVC_TEST
static const char *svc_test_root;     /* tests: the folder deletes may happen in, its trash inside it */
#endif

/* The trash folder on path's drive ("" when path may not be deleted). Only
 * below /data/ or a /mnt/ drive, three levels down at least, no "..". */
static int svc_trash_for(const char *path, char *trash, size_t size) {
    if (path[0] != '/' || has_dotdot(path) || strstr(path, "/.pw-trash")) return 0;
    int slashes = 0;
    for (const char *p = path; *p; p++) slashes += *p == '/';
    size_t n = strlen(path);
    if (n < 2 || path[n - 1] == '/') return 0;
#ifdef MUX_SVC_TEST
    if (svc_test_root) {
        size_t r = strlen(svc_test_root);
        if (strncmp(path, svc_test_root, r) || path[r] != '/' || !strchr(path + r + 1, '/')) return 0;
        snprintf(trash, size, "%s/.pw-trash", svc_test_root);
        return 1;
    }
#endif
    if (!strncmp(path, "/data/", 6) && slashes >= 3) {
        snprintf(trash, size, "/data/.pw-trash");
        return 1;
    }
    if (!strncmp(path, "/mnt/", 5) && slashes >= 4) {      /* /mnt/ext1/prospero-sender/games/x */
        const char *end = strchr(path + 5, '/');
        snprintf(trash, size, "%.*s/.pw-trash", (int)(end - path), path);
        return 1;
    }
    return 0;
}

static volatile uint64_t svc_yield_count;

/* Counts (and with del, deletes) a tree: files and bytes. Symlinks are
 * removed, never followed. del 2 (receiver 77): only moves the large files
 * into the spare pool, deleting nothing. */
static void svc_tree(const char *path, int del, uint32_t *files, uint64_t *bytes, uint32_t *left) {
    struct stat st;
    if (lstat(path, &st) < 0) return;
    if (del == 2) {
        if (S_ISREG(st.st_mode)) {
            if (spare_keep(path, (uint64_t)st.st_size)) {
                (*files)++;
                *bytes += (uint64_t)st.st_size;
            }
            return;
        }
        if (!S_ISDIR(st.st_mode)) return;
    } else if (!S_ISDIR(st.st_mode)) {
        (*files)++;
        *bytes += (uint64_t)st.st_size;
        /* receiver 74: a large file's blocks go to the spare pool instead */
        if (del && S_ISREG(st.st_mode) && spare_keep(path, (uint64_t)st.st_size)) return;
        if (del && unlink(path) < 0) (*left)++;
        if (del && ++svc_yield_count % 256 == 0) usleep(200);   /* a send going on comes first */
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        char child[1100];
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if ((size_t)snprintf(child, sizeof(child), "%s/%s", path, e->d_name) >= sizeof(child)) {
                (*left)++;
                continue;
            }
            svc_tree(child, del, files, bytes, left);
        }
        closedir(d);
    }
    if (del == 1 && rmdir(path) < 0) (*left)++;
}

static pthread_mutex_t svc_trash_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t svc_trash_more = PTHREAD_COND_INITIALIZER;
static char svc_trashes[4][64];      /* the trash folders seen (the ones on the drives, then any found later) */
static int svc_trash_wanted;

static void svc_trash_note(const char *trash) {
    pthread_mutex_lock(&svc_trash_lock);
    int i = 0;
    while (i < 4 && svc_trashes[i][0] && strcmp(svc_trashes[i], trash)) i++;
    if (i < 4 && !svc_trashes[i][0]) snprintf(svc_trashes[i], sizeof(svc_trashes[i]), "%s", trash);
    svc_trash_wanted = 1;
    pthread_cond_signal(&svc_trash_more);
    pthread_mutex_unlock(&svc_trash_lock);
}

/* Empties the trash folders, then waits for more (a receiver started anew
 * finishes what the last one left) */
static void *svc_trash_thread(void *arg) {
    (void)arg;
    while (1) {
        pthread_mutex_lock(&svc_trash_lock);
        while (!svc_trash_wanted) pthread_cond_wait(&svc_trash_more, &svc_trash_lock);
        svc_trash_wanted = 0;
        char trashes[4][64];
        memcpy(trashes, svc_trashes, sizeof(trashes));
        pthread_mutex_unlock(&svc_trash_lock);
        /* receiver 77: first the large files of every trash on a /mnt drive
         * into the spare pool (renames: a second or two), then new large
         * files waiting in spare_take get recycled blocks. 2026-10-30 20:33:
         * the /data trash took 18 s first, the new send's large files were
         * made on fresh blocks meanwhile, and the M.2 wrote 940 MB/s instead
         * of 1030-1100. */
        uint32_t pooled = 0, unused = 0;
        uint64_t pooled_bytes = 0, t_pool = mono_us();
        char sdir[96];
        for (int i = 0; i < 4 && trashes[i][0]; i++)
            if (spare_dir_for(trashes[i], sdir, sizeof(sdir))) svc_tree(trashes[i], 2, &pooled, &pooled_bytes, &unused);
        __atomic_store_n(&spare_refill_pending, 0, __ATOMIC_RELEASE);
        if (pooled) {
            char line[300];
            snprintf(line, sizeof(line), "service port: %u large files (%llu MB) from the trash into the spare pool in %.1f s",
                     pooled, (unsigned long long)(pooled_bytes >> 20), (double)(mono_us() - t_pool) / 1e6);
            lan_log(line, "", 0);
        }
        for (int i = 0; i < 4 && trashes[i][0]; i++) {
            DIR *d = opendir(trashes[i]);
            if (!d) continue;
            struct dirent *e;
            char child[1100];
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                snprintf(child, sizeof(child), "%s/%s", trashes[i], e->d_name);
                uint32_t files = 0, left = 0;
                uint64_t bytes = 0, t0 = mono_us();
                svc_tree(child, 1, &files, &bytes, &left);
                char line[1300];
                snprintf(line, sizeof(line), "service port: deleted %s from the trash: %u files, %llu MB in %.1f s%s",
                         child, files, (unsigned long long)(bytes >> 20), (double)(mono_us() - t0) / 1e6,
                         left ? " (some could not be deleted)" : "");
                lan_log(line, "", 0);
            }
            closedir(d);
        }
    }
    return NULL;
}

static void svc_delete(int sock, const char *path) {
    char trash[96], msg[1300] = "";
    uint8_t status = 0;
    uint32_t files = 0, left = 0;
    uint64_t bytes = 0;
    struct stat st;
    if (!svc_trash_for(path, trash, sizeof(trash))) {
        snprintf(msg, sizeof(msg), "%s is not a folder the service port deletes", path);
    } else if (lstat(path, &st) < 0) {
        status = 2;
    } else {
        svc_tree(path, 0, &files, &bytes, &left);
        mkdir(trash, 0777);
        static unsigned serial;
        const char *base = strrchr(path, '/') + 1;
        char to[1300];
        snprintf(to, sizeof(to), "%s/%llu-%u-%s", trash, (unsigned long long)mono_us(), ++serial, base);
        if (rename(path, to) == 0) {
            status = 1;
            char sdir[96];
            if (spare_dir_for(trash, sdir, sizeof(sdir)))       /* receiver 77: new large files wait for the pool */
                __atomic_store_n(&spare_refill_pending, mono_us(), __ATOMIC_RELEASE);
            svc_trash_note(trash);
        } else {
            int err = errno;      /* another drive than the trash's (EXDEV): deleted here and now */
            uint32_t f2 = 0;
            uint64_t b2 = 0;
            left = 0;
            svc_tree(path, 1, &f2, &b2, &left);
            status = left ? 0 : 3;
            snprintf(msg, sizeof(msg), "rename to the trash failed (errno %d): deleted in place%s", err,
                     left ? ", some of it could not be" : "");
        }
        char line[1500];
        snprintf(line, sizeof(line), "service port: delete %s: %u files, %llu MB, %s", path, files,
                 (unsigned long long)(bytes >> 20), status == 1 ? "moved to the trash" : msg);
        lan_log(line, "", 0);
    }
    uint16_t mlen = (uint16_t)strlen(msg);
    uint8_t head[1 + 4 + 8 + 2];
    head[0] = status;
    memcpy(head + 1, &files, 4);
    memcpy(head + 5, &bytes, 8);
    memcpy(head + 13, &mlen, 2);
    if (svc_send_all(sock, head, sizeof(head)) == 0) svc_send_all(sock, msg, mlen);
}

/* ---- Get logs ----------------------------------------------------------- */

typedef struct {
    char *p;
    size_t len, cap;
} svc_buf_t;

static void svc_put(svc_buf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void svc_put(svc_buf_t *b, const char *fmt, ...) {
    for (int tries = 0; tries < 2; tries++) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if (b->p && b->len + (size_t)n < b->cap) {
            b->len += (size_t)n;
            return;
        }
        size_t want = (b->cap ? b->cap * 2 : 65536) + (size_t)n + 1;
        char *p = realloc(b->p, want);
        if (!p) return;
        b->p = p;
        b->cap = want;
    }
}

static void svc_list(int sock, const char *body, uint32_t len) {
    svc_buf_t out = {0};
    for (uint32_t at = 0; at < len;) {
        const char *dir = body + at;
        size_t n = strnlen(dir, len - at);
        at += (uint32_t)n + 1;
        if (!n) continue;
        DIR *d = opendir(dir);
        svc_put(&out, "D\t%d\t%s\n", d ? 0 : errno, dir);
        if (!d) continue;
        struct dirent *e;
        char child[1100];
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            struct stat st;
            snprintf(child, sizeof(child), "%s/%s", dir, e->d_name);
            if (lstat(child, &st) < 0) continue;
            svc_put(&out, "%c\t%llu\t%lld\t%s\n", S_ISDIR(st.st_mode) ? 'd' : S_ISLNK(st.st_mode) ? 'l' : 'f',
                    (unsigned long long)st.st_size, (long long)st.st_mtime, e->d_name);
        }
        closedir(d);
    }
    svc_send_packed(sock, (const uint8_t *)(out.p ? out.p : ""), (uint32_t)out.len);
    free(out.p);
}

static void svc_read(int sock, const char *body, uint32_t len) {
    uint32_t count = 0;
    for (uint32_t at = 0; at < len;) {
        size_t n = strnlen(body + at, len - at);
        if (n) count++;
        at += (uint32_t)n + 1;
    }
    if (svc_send_all(sock, &count, 4) < 0) return;
    for (uint32_t at = 0; at < len;) {
        const char *item = body + at;
        size_t n = strnlen(item, len - at);
        at += (uint32_t)n + 1;
        if (!n) continue;
        char *end;
        unsigned long long tail = strtoull(item, &end, 10);
        const char *path = *end == '\t' ? end + 1 : item;
        if (*end != '\t') tail = 0;
        int32_t err = 0;
        uint64_t size = 0, from = 0;
        uint8_t *data = NULL;
        uint32_t got = 0;
        int fd = open(path, O_RDONLY);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) < 0) {
            err = errno ? errno : EIO;
        } else {
            size = (uint64_t)st.st_size;
            from = tail && size > tail ? size - tail : 0;
            uint64_t want = size - from;
            if (want > SVC_READ_MAX) from = size - SVC_READ_MAX, want = SVC_READ_MAX;
            data = malloc(want ? want : 1);
            if (!data) err = ENOMEM;
            while (data && got < want) {
                ssize_t r = pread(fd, data + got, want - got, (off_t)(from + got));
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) break;
                got += (uint32_t)r;
            }
        }
        if (fd >= 0) close(fd);
        uint16_t plen = (uint16_t)strlen(path);
        uint8_t head[2 + 4 + 8 + 8];
        memcpy(head, &plen, 2);
        memcpy(head + 2, &err, 4);
        memcpy(head + 6, &size, 8);
        memcpy(head + 14, &from, 8);
        int bad = svc_send_all(sock, head, sizeof(head)) < 0 || svc_send_all(sock, path, plen) < 0 ||
                  svc_send_packed(sock, data ? data : (const uint8_t *)"", got) < 0;
        free(data);
        if (bad) return;
    }
}

static void svc_write(int sock, const char *body, uint32_t len) {
    size_t plen = strnlen(body, len);
    uint8_t ok = 0;
    const char *root = "/data/prospero-sender/";
#ifdef MUX_SVC_TEST
    char test_root[600];
    if (svc_test_root) {
        snprintf(test_root, sizeof(test_root), "%s/", svc_test_root);
        root = test_root;
    }
#endif
    if (plen < len && !strncmp(body, root, strlen(root)) && !strchr(body + strlen(root), '/') &&
        plen > 5 && !strcmp(body + plen - 5, ".conf")) {
        char tmp[1100];
        snprintf(tmp, sizeof(tmp), "%s.new", body);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            size_t n = len - plen - 1;
            ok = fwrite(body + plen + 1, 1, n, f) == n;
            ok = fclose(f) == 0 && ok;
            ok = ok && rename(tmp, body) == 0;     /* whole, never half: the lanes read it every 2 s */
            if (!ok) unlink(tmp);
        }
    }
    svc_send_all(sock, &ok, 1);
}

/* receiver 75, "Preparing drive" (Muse's probe -> remediate -> re-probe): the
 * sender asks at the start of a send how fast the destination takes new
 * files. check: MB of new files written there (4 threads, 8 MB O_DIRECT
 * writes; receiver 77: no blocks reserved), timed, deleted. sync: sync()
 * and 10 s of quiet. Answer: int32 error (0 ok), uint32 MB/s x 10, uint32 ms. */
typedef struct { char path[600]; uint64_t size; int error; } svc_check_t;
static void *svc_check_part(void *arg) {
    svc_check_t *c = arg;
    void *buf = NULL;
    if (posix_memalign(&buf, 65536, 8u << 20) != 0) { c->error = ENOMEM; return NULL; }
    memset(buf, 0x5a, 8u << 20);
    int fd = open(c->path, O_WRONLY | O_CREAT | O_TRUNC | O_DIRECT, 0666);
    if (fd < 0 && errno == EINVAL) fd = open(c->path, O_WRONLY | O_CREAT | O_TRUNC, 0666);   /* tests: tmpfs */
    if (fd < 0) { c->error = errno; free(buf); return NULL; }
    /* receiver 77: no blocks reserved here. With them the check read ~875-900
     * MB/s whether the M.2 was slow or fast (r75/r76 sends, 2026-10-30); plain
     * new files, as m2_bench's check, read ~500-780 slow and ~1500 fast. */
    for (uint64_t off = 0; off < c->size; off += 8u << 20)
        if (pwrite(fd, buf, 8u << 20, (off_t)off) != (ssize_t)(8u << 20)) { c->error = errno ? errno : EIO; break; }
    close(fd);
    unlink(c->path);
    free(buf);
    return NULL;
}

/* receiver 76, wake: 2026-10-30 10:21 m2_bench T4 read 8 GB of a big file on
 * the M.2 and its new-file speed went from 779 to 1541 MB/s (a Sony move off
 * the M.2, which only reads it, did the same, twice). wake reads MB of the
 * drive's biggest file (4 threads, 8 MB O_DIRECT reads), each call going on
 * where the last left off. */
static char wake_file[600];
static uint64_t wake_size, wake_at;

static void svc_biggest(const char *dir, int depth, char *best, uint64_t *best_size) {
    if (depth > 6) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;           /* ., .., .pw-check, .pw-trash, .pw-spare */
        char path[600];
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path)) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) svc_biggest(path, depth + 1, best, best_size);
        else if (S_ISREG(st.st_mode) && (uint64_t)st.st_size > *best_size) {
            *best_size = (uint64_t)st.st_size;
            snprintf(best, 600, "%s", path);
        }
    }
    closedir(d);
}

typedef struct { uint64_t start, size, done; int error; } svc_wake_t;
static void *svc_wake_part(void *arg) {
    svc_wake_t *w = arg;
    void *buf = NULL;
    if (posix_memalign(&buf, 65536, 8u << 20) != 0) { w->error = ENOMEM; return NULL; }
    int fd = open(wake_file, O_RDONLY | O_DIRECT);
    if (fd < 0 && errno == EINVAL) fd = open(wake_file, O_RDONLY);       /* tests: tmpfs */
    if (fd < 0) { w->error = errno; free(buf); return NULL; }
    for (uint64_t off = w->start; off < w->start + w->size; off += 8u << 20) {
        ssize_t n = pread(fd, buf, 8u << 20, (off_t)off);
        if (n < 0) { w->error = errno; break; }
        if (n == 0) break;
        w->done += (uint64_t)n;
    }
    close(fd);
    free(buf);
    return NULL;
}

/* rate10: MB/s x 10 of the read; error ENOENT when the drive has no 1 GB+ file */
static int32_t svc_wake(const char *dir, unsigned mb, uint32_t *rate10) {
    char best[600] = "";
    uint64_t best_size = 0;
    svc_biggest(dir, 0, best, &best_size);
    if (best_size < (1ull << 30)) return ENOENT;
    if (strcmp(best, wake_file)) { snprintf(wake_file, sizeof(wake_file), "%s", best); wake_at = 0; }
    wake_size = best_size;
    uint64_t want = (uint64_t)mb << 20, part = want / 4;
    part -= part % (8u << 20);
    if (wake_at + 4 * part > wake_size) wake_at = 0;
    svc_wake_t parts[4];
    pthread_t t[4];
    int started[4] = {0, 0, 0, 0};
    uint64_t t0 = mono_us(), done = 0;
    for (int i = 0; i < 4; i++) {
        parts[i] = (svc_wake_t){wake_at + (uint64_t)i * part, part, 0, 0};
        if (pthread_create(&t[i], NULL, svc_wake_part, &parts[i]) == 0) started[i] = 1;
        else parts[i].error = EAGAIN;
    }
    for (int i = 0; i < 4; i++) if (started[i]) pthread_join(t[i], NULL);
    uint64_t took = mono_us() - t0;
    wake_at += 4 * part;
    int32_t error = 0;
    for (int i = 0; i < 4; i++) { done += parts[i].done; if (parts[i].error && !error) error = parts[i].error; }
    if (took) *rate10 = (uint32_t)((double)done / 1048576.0 / ((double)took / 1e6) * 10.0);
    char line[900];
    snprintf(line, sizeof(line), "drive wake: read %.0f MB of %s at %.0f MB/s%s", (double)done / 1048576.0, wake_file,
             *rate10 / 10.0, error ? " (with errors)" : "");
    lan_log(line, "", 0);
    return error;
}

static int32_t ps_take(const char *id, const char *prefix, uint32_t *count);   /* prefix_spare.c, receiver 80 */
static int32_t ps_make(const char *id, const char *prefix);

/* receiver 91 (Receiver App 0.15, src/playgo_fill.c): the fast install, Sony's slow copy skipped.
 * Weak: other builds of this receiver haven't got it, and answer ENOTSUP. */
int playgo_fast_begin(const char *uri, long asked_at) __attribute__((weak));
int playgo_fast_status(const char *uri, uint32_t *state, uint32_t *detail) __attribute__((weak));
int playgo_flip_install_loc(const char *pkg_path, const char *target) __attribute__((weak));

/* ---- drive space v1: "statfs\t0\t<path>" on the drive op (svc_port.c) ---------------------------------
 * Free and total space of the drive that holds <path> (or its nearest folder that exists, so a send's
 * folder can be asked about before it is made). Answer: error (0: known), free MiB (what a non-root
 * writer may use: f_bavail), total MiB, as two u32 (up to 4 PiB). Read-only: any path under /data, /user
 * or /mnt, no "..". An older receiver answers this op with EPERM or EINVAL; the sender then skips its check. */
#ifdef __linux__
#include <sys/vfs.h>
#else
#include <sys/param.h>
#include <sys/mount.h>
#endif
static int32_t ds_statfs(const char *path, uint32_t *free_mib, uint32_t *total_mib) {
    *free_mib = *total_mib = 0;
    if (strstr(path, "..") || (strncmp(path, "/data/", 6) && strcmp(path, "/data") && strncmp(path, "/user", 5) &&
                               strncmp(path, "/mnt/", 5)))
        return EPERM;
#ifdef MUX_SVC_TEST
    if (svc_test_root && !strncmp(path, "/data/", 6)) {          /* the PC test: the same path under its root */
        char p[1100];
        snprintf(p, sizeof(p), "%s%s", svc_test_root, path);
        path = strdup(p);
    }
#endif
    char at[1100];
    snprintf(at, sizeof(at), "%s", path);
    struct statfs st;
    for (;;) {
        if (statfs(at, &st) == 0) break;
        if (errno != ENOENT && errno != ENOTDIR) return errno;
        char *slash = strrchr(at, '/');
        if (!slash || slash == at) return ENOENT;
        *slash = '\0';                                            /* the folder above */
    }
    uint64_t bs = (uint64_t)st.f_bsize;
    uint64_t f = ((uint64_t)st.f_bavail * bs) >> 20, t = ((uint64_t)st.f_blocks * bs) >> 20;
    *free_mib = f > 0xffffffffu ? 0xffffffffu : (uint32_t)f;
    *total_mib = t > 0xffffffffu ? 0xffffffffu : (uint32_t)t;
    return 0;
}

static void svc_drive(int sock, const char *body, uint32_t len) {
    (void)len;
    char op[16] = "", dir[600] = "";
    unsigned mb = 0;
    int32_t error = 0;
    uint32_t rate10 = 0, ms = 0;
    if (sscanf(body, "%15[a-z0-9]\t%u\t%599[^\n]", op, &mb, dir) != 3) error = EINVAL;
    /* receiver 81: a pkg streamed into Sony's installer (pkg_stream.c):
     * "sopen\t0\t<id>\t<size>\t<name>", "sinst|sstat|sclose\t0\t<id>" */
    if (!error && (!strcmp(op, "sopen") || !strcmp(op, "sinst") || !strcmp(op, "sstat") || !strcmp(op, "sclose"))) {
        uint32_t a = 0, b = 0;
        if (!strcmp(op, "sopen")) error = pks_open(dir);
        else if (!strcmp(op, "sinst")) error = pks_install(dir);
        else if (!strcmp(op, "sstat")) error = pks_stat(dir, &a, &b);
        else error = pks_close(dir);
        uint8_t out[12];
        memcpy(out, &error, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    /* receiver 83: a pkg on the drive installed by Sony's installer, "linst\t0\t<path>", and the installed
     * copy's size, "lprog\t0\t<path under /user/app, /user/patch, /user/addcont>" (pkg_stream.c) */
    if (!error && !strcmp(op, "llink")) {                          /* receiver 84 */
#ifdef MUX_SVC_TEST
        pkl_test_root = svc_test_root;
#endif
        error = pkl_link(dir);
        uint8_t out[12] = {0};
        memcpy(out, &error, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && (!strcmp(op, "linst") || !strcmp(op, "lprog"))) {
        uint32_t a = 0, b = 0;
        int ok = !strstr(dir, "..");
        int inst = !strcmp(op, "linst");
        if (inst) ok = ok && (!strncmp(dir, "/data/", 6) || !strncmp(dir, "/mnt/ext", 8));
        else ok = ok && pkl_installing_path(dir);
#ifdef MUX_SVC_TEST
        if (svc_test_root && !strncmp(dir, svc_test_root, strlen(svc_test_root)) && !strstr(dir, "..")) ok = 1;
#endif
        if (!ok) error = EPERM;
        else if (inst) error = pkl_install(dir, &a, &b);
        else error = pkl_size(dir, &a, &b);
        uint8_t out[12];
        memcpy(out, &error, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    /* receiver 91: "finst\t0\t<pkg in /data/prospero-sender/install/>": Sony's installer is asked to install it,
     * then the app pauses the download, moves the pkg onto Sony's staging file and marks every piece in,
     * and resumes it (answer: error, the installer's answer, the fast install's start: 0 or an error);
     * "fstat\t0\t<the same path>": the fast install's state and detail (playgo_fill.c says what they are) */
    if (!error && (!strcmp(op, "finst") || !strcmp(op, "fstat"))) {
        uint32_t a = 0, b = 0, asked = 0;
        const char *target = NULL;
        if (!strcmp(op, "finst")) {
            char *tab = strchr(dir, '\t');
            if (tab) { *tab = '\0'; target = tab + 1; }
        }
        int ok = !strstr(dir, "..") && !strncmp(dir, PKL_INTERNAL_DIR, strlen(PKL_INTERNAL_DIR));
        char uri[700];
        snprintf(uri, sizeof(uri), "%s%s", strncmp(dir, "/data/", 6) ? "" : "/user", dir);   /* how the installer sees /data */
        if (!ok) error = EPERM;
        else if (!playgo_fast_begin || !playgo_fast_status) error = ENOTSUP;
        else if (!strcmp(op, "finst")) {
            if (target && target[0]) {
                error = playgo_flip_install_loc ? (uint32_t)playgo_flip_install_loc(dir, target) : ENOTSUP;
            }
            if (!error) {
                error = pkl_install(dir, &a, &asked);
                if (!error && a == 0) b = (uint32_t)playgo_fast_begin(uri, (long)asked);
            }
        } else {
            error = playgo_fast_status(uri, &a, &b);
        }
        uint8_t out[12];
        memcpy(out, &error, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    /* receiver 0.34: direct-to-app.pkg streaming (control port only).
     * "dopen\t0\t<pkg path>": install the sparse staging file, pause BGFT, open app.pkg for streaming.
     *   The pkg at <path> should already contain the FIH head+tail+app.si (sparse file).
     *   Answer: error, installer rc, stream_open rc (0 = ready).
     *   Bulk data goes through the bonded USB lanes to /@dstream/<id>/at/<base> (mux_receiver.c),
     *   NOT through this TCP 9031 control port. The lane writers call playgo_stream_write() directly.
     * "dfin\t0\t": finish streaming — write app.crc, fill piecemaps, resume. Answer: 4-byte error.
     * "dabort\t0\t": abort streaming — resume without filling. Answer: 4-byte error. */
    int playgo_stream_open(const char *uri, long asked_at) __attribute__((weak));
    int playgo_stream_finish(void) __attribute__((weak));
    int playgo_stream_abort(void) __attribute__((weak));
    int playgo_stream_arm(const char *path) __attribute__((weak));     /* stream buffer v1 */
    int playgo_stream_verify(uint64_t from_byte, uint64_t to_byte, uint8_t *out, uint32_t max_ranges,
                             uint32_t *count, uint32_t *bad_pieces) __attribute__((weak));     /* stream verify v1 */

    /* receiver 0.37: internal NVMe benchmark suites */
    int internal_bench_run(const char *work_dir, const char *report_path, const char *optional_bfs_pkg) __attribute__((weak));
    int internal_bench2_run(const char *work_dir, const char *report_path) __attribute__((weak));
    if (!error && !strcmp(op, "ibench")) {
        int32_t rc = ENOTSUP;
        if (internal_bench_run) {
            const char *bfs = (dir[0] && strcmp(dir, "0")) ? dir : NULL;
            rc = internal_bench_run("/user/data/prospero-sender/ibench",
                                    "/data/prospero-sender/ibench-report.txt",
                                    bfs);
        }
        uint8_t out[12] = {0};
        memcpy(out, &rc, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && !strcmp(op, "ibench2")) {
        int32_t rc = ENOTSUP;
        if (internal_bench2_run)
            rc = internal_bench2_run("/user/data/prospero-sender/ibench",
                                     "/data/prospero-sender/ibench2-report.txt");
        uint8_t out[12] = {0};
        memcpy(out, &rc, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }

    /* stream buffer v1: "darm\t0\t<pkg path>": hold the chunks for /@dstream/<its name> that come before "dopen"
     * has opened app.pkg (playgo_fill.c). Answer: error (0: armed). */
    if (!error && !strcmp(op, "darm")) {
        int32_t rc = strstr(dir, "..") || strncmp(dir, PKL_INTERNAL_DIR, strlen(PKL_INTERNAL_DIR)) ? EPERM
                     : playgo_stream_arm ? playgo_stream_arm(dir) : ENOTSUP;
        uint8_t out[12] = {0};
        memcpy(out, &rc, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && !strcmp(op, "dopen")) {
        uint32_t a = 0, b = 0, asked = 0;
        const char *target = NULL;
        char *tab = strchr(dir, '\t');
        if (tab) { *tab = '\0'; target = tab + 1; }
        int ok = !strstr(dir, "..") && !strncmp(dir, PKL_INTERNAL_DIR, strlen(PKL_INTERNAL_DIR));
        char uri[700];
        snprintf(uri, sizeof(uri), "%s%s", strncmp(dir, "/data/", 6) ? "" : "/user", dir);
        if (!ok) error = EPERM;
        else if (!playgo_stream_open) error = ENOTSUP;
        else {
            if (target && target[0]) {
                error = playgo_flip_install_loc ? (uint32_t)playgo_flip_install_loc(dir, target) : ENOTSUP;
            }
            if (!error) {
                error = pkl_install(dir, &a, &asked);
                if (!error && a == 0) b = (uint32_t)playgo_stream_open(uri, (long)asked);
            }
        }
        uint8_t out[12];
        memcpy(out, &error, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    /* stream verify v1: "dverify\t0\t<from byte>:<to byte>" (0:0: the whole body): what is held is written, then
     * what the stream wrote there is read back from the drive and compared (playgo_fill.c). Answer: error, the
     * number of ranges that follow, the number of pieces not right; then that many pairs of u64 (offset, length)
     * to send again to /@dstream/<name>. The stream stays open. May take minutes on a big pkg. */
    if (!error && !strcmp(op, "dverify")) {
        enum { DV_MAX = 1024 };
        unsigned long long from = 0, to = 0;
        uint32_t count = 0, bad = 0;
        uint8_t *ranges = malloc(DV_MAX * 16);
        int32_t rc = sscanf(dir, "%llu:%llu", &from, &to) != 2 ? EINVAL
                     : !ranges ? ENOMEM
                     : playgo_stream_verify ? playgo_stream_verify(from, to, ranges, DV_MAX, &count, &bad) : ENOTSUP;
        if (rc) count = 0;
        uint8_t out[12];
        memcpy(out, &rc, 4);
        memcpy(out + 4, &count, 4);
        memcpy(out + 8, &bad, 4);
        svc_send_all(sock, out, sizeof(out));
        if (count) svc_send_all(sock, ranges, (size_t)count * 16);
        free(ranges);
        return;
    }
    if (!error && !strcmp(op, "dfin")) {
        int32_t rc = playgo_stream_finish ? playgo_stream_finish() : ENOTSUP;
        uint8_t out[12] = {0};
        memcpy(out, &rc, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && !strcmp(op, "dabort")) {
        int32_t rc = playgo_stream_abort ? playgo_stream_abort() : ENOTSUP;
        uint8_t out[12] = {0};
        memcpy(out, &rc, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }

    /* receiver 80: the prefix spare, "ptake|pmake\t0\t<id>\t<prefix>" (prefix_spare.c checks the path) */
    if (!error && !strcmp(op, "statfs")) {                      /* drive space v1 */
        uint32_t a = 0, b = 0;
        int32_t rc = ds_statfs(dir, &a, &b);
        uint8_t out[12];
        memcpy(out, &rc, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && !strcmp(op, "health")) {                      /* 0.57: CPU + M.2 NVMe SMART temp */
        uint32_t a = 0xFFFFFFFFu, b = 0xFFFFFFFFu;
        int32_t rc = svc_read_health(&a, &b);
        uint8_t out[12];
        memcpy(out, &rc, 4);
        memcpy(out + 4, &a, 4);
        memcpy(out + 8, &b, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    if (!error && (!strcmp(op, "ptake") || !strcmp(op, "pmake"))) {
        char id[48] = "", prefix[600] = "";
        uint32_t count = 0;
        if (sscanf(dir, "%47[0-9a-f]\t%599[^\n]", id, prefix) != 2) error = EINVAL;
        else error = !strcmp(op, "ptake") ? ps_take(id, prefix, &count) : ps_make(id, prefix);
        uint8_t out[12];
        uint32_t zero = 0;
        memcpy(out, &error, 4);
        memcpy(out + 4, &count, 4);
        memcpy(out + 8, &zero, 4);
        svc_send_all(sock, out, sizeof(out));
        return;
    }
    const char *ok_roots[2] = {"/mnt/ext1/prospero-sender", "/data/prospero-sender"};
    int allowed = 0;
    for (int i = 0; i < 2; i++) if (!strncmp(dir, ok_roots[i], strlen(ok_roots[i]))) allowed = 1;
#ifdef MUX_SVC_TEST
    if (svc_test_root && !strncmp(dir, svc_test_root, strlen(svc_test_root))) allowed = 1;
#endif
    /* receiver 76: wake only reads, anywhere on an M.2 / USB drive */
    if (!strcmp(op, "wake") && !strncmp(dir, "/mnt/ext", 8)) allowed = 1;
    if (!error && (!allowed || strstr(dir, ".."))) error = EPERM;
    uint64_t t0 = mono_us();
    if (!error && !strcmp(op, "wake") && mb >= 64 && mb <= 16384) {
        error = svc_wake(dir, mb, &rate10);
    } else if (!error && !strcmp(op, "sync")) {
        sync();
        sleep(10);
    } else if (!error && !strcmp(op, "check") && mb >= 64 && mb <= 4096) {
        mkdir_p(dir);
        svc_check_t parts[4];
        pthread_t t[4];
        int started[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; i++) {
            snprintf(parts[i].path, sizeof(parts[i].path), "%s/.pw-check-%d", dir, i);
            parts[i].size = ((uint64_t)mb << 20) / 4;
            parts[i].size -= parts[i].size % (8u << 20);
            parts[i].error = 0;
            if (pthread_create(&t[i], NULL, svc_check_part, &parts[i]) == 0) started[i] = 1;
            else parts[i].error = EAGAIN;
        }
        for (int i = 0; i < 4; i++) if (started[i]) pthread_join(t[i], NULL);
        uint64_t took = mono_us() - t0;
        rmdir(dir);
        for (int i = 0; i < 4; i++) if (parts[i].error && !error) error = parts[i].error;
        if (!error && took) rate10 = (uint32_t)((double)((uint64_t)mb << 20) / 1048576.0 / ((double)took / 1e6) * 10.0);
        char line[800];
        snprintf(line, sizeof(line), "drive check: %s %u MB of new files at %.0f MB/s%s", dir, mb, rate10 / 10.0,
                 error ? " (with errors)" : "");
        lan_log(line, "", 0);
    } else if (!error) {
        error = EINVAL;
    }
    ms = (uint32_t)((mono_us() - t0) / 1000);
    uint8_t out[12];
    memcpy(out, &error, 4);
    memcpy(out + 4, &rate10, 4);
    memcpy(out + 8, &ms, 4);
    svc_send_all(sock, out, sizeof(out));
}

#include "lb_relay.c"     /* receiver 85 */
#include "file_ops.c"     /* receiver 86: rename, copy, read-at */

/* One connection's requests, until it ends or sends something that isn't one */
static void svc_requests(int sock) {
    char *body = malloc(SVC_BODY_MAX + 1);
    while (body) {
        uint8_t head[9];
        if (svc_recv_all(sock, head, sizeof(head)) < 0 || memcmp(head, "PWS1", 4)) break;
        uint32_t len;
        memcpy(&len, head + 5, 4);
        if (len > SVC_BODY_MAX || svc_recv_all(sock, body, len) < 0) break;
        body[len] = '\0';
        if (head[4] == SVC_DELETE) svc_delete(sock, body);
        else if (head[4] == SVC_LIST) svc_list(sock, body, len);
        else if (head[4] == SVC_READ) svc_read(sock, body, len);
        else if (head[4] == SVC_WRITE) svc_write(sock, body, len);
        else if (head[4] == SVC_DRIVE) svc_drive(sock, body, len);
        else if (head[4] == SVC_LB) svc_lb(sock, body, len);
        else if (head[4] == SVC_RENAME) svc_rename(sock, body, len);
        else if (head[4] == SVC_COPY) svc_copy(sock, body, len);
        else if (head[4] == SVC_COPYSTAT) svc_copystat(sock, body, len);
        else if (head[4] == SVC_READAT) svc_readat(sock, body, len);
#ifdef RECEIVER_PAYLOAD
        else if (head[4] == SVC_QUIT && sock < SVC_LANE_BASE) {
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            if (getpeername(sock, (struct sockaddr *)&peer, &plen) == 0 &&
                ntohl(peer.sin_addr.s_addr) == INADDR_LOOPBACK) {
                receiver_lanes_parked_flag = 1;
                uint8_t ack = 0;
                send(sock, &ack, 1, 0);
                close(sock);
                usleep(200000);
                _exit(0);
            }
            break;
        }
#endif
        else break;
        if (sock >= SVC_LANE_BASE && svc_lane_flush(sock - SVC_LANE_BASE) < 0) break;      /* receiver 90: the answer, whole */
    }
    free(body);
}

static void *svc_conn_thread(void *arg) {
    int sock = (int)(intptr_t)arg;
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    struct timeval tv = {120, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    svc_requests(sock);
    close(sock);
    return NULL;
}

/* Receiver 90: a lane's connection to the service port, on the lane's own thread for it.
 * Returns when the connection is over; the lane closes it. */
static void svc_serve_lane(conn_t *c) {
    int place = -1;
    pthread_mutex_lock(&svc_lanes_lock);
    for (int i = 0; i < SVC_LANES && place < 0; i++)
        if (!svc_lanes[i].conn) {
            memset(&svc_lanes[i], 0, sizeof(svc_lanes[i]));
            svc_lanes[i].conn = c;
            place = i;
        }
    pthread_mutex_unlock(&svc_lanes_lock);
    if (place < 0) return;
    svc_requests(SVC_LANE_BASE + place);
    pthread_mutex_lock(&svc_lanes_lock);
    free(svc_lanes[place].out);
    memset(&svc_lanes[place], 0, sizeof(svc_lanes[place]));
    pthread_mutex_unlock(&svc_lanes_lock);
}

static int svc_open_listener(int port) {
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) return -1;
    int opt = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);
    if (bind(server, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(server, 8) < 0) {
        close(server);
        return -1;
    }
    return server;
}

static void *svc_accept_thread(void *arg) {
    int port = (int)(intptr_t)arg;
    int server = -1;
    while (1) {
        if (lanes_parked()) {
            if (server >= 0) { close(server); server = -1; }
            usleep(200000);
            continue;
        }
        if (server < 0) {
            server = svc_open_listener(port);
            if (server < 0) { usleep(250000); continue; }
        }
        struct pollfd pfd = { .fd = server, .events = POLLIN };
        int pr = poll(&pfd, 1, 250);
        if (pr <= 0) continue;
        int sock = accept(server, NULL, NULL);
        if (sock < 0) {
            usleep(100000);
            continue;
        }
        pthread_t tid;
        if (pthread_create(&tid, NULL, svc_conn_thread, (void *)(intptr_t)sock) != 0) {
            close(sock);
            continue;
        }
        pthread_detach(tid);
    }
    return NULL;
}

/* The port and the trash thread; what an earlier receiver left in the
 * trash is deleted now */
__attribute__((unused)) static void svc_start(int port) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, svc_accept_thread, (void *)(intptr_t)port) == 0) pthread_detach(tid);
    if (pthread_create(&tid, NULL, svc_trash_thread, NULL) == 0) pthread_detach(tid);
    spare_scan("/mnt/ext1/.pw-spare");     /* receiver 74 */
#ifdef MUX_SVC_TEST
    if (svc_test_root) {
        char trash[600];
        snprintf(trash, sizeof(trash), "%s/.pw-trash", svc_test_root);
        svc_trash_note(trash);
        return;
    }
#endif
    svc_trash_note("/data/.pw-trash");
    svc_trash_note("/mnt/ext1/.pw-trash");
}

#ifdef MUX_SVC_TEST
/* tests/test_svc_port.py: built with -DMUX_STDIN_TEST -DMUX_SVC_TEST
 * -Dmain=mux_stdin_main; serves MUX_SVC_ROOT on MUX_SVC_PORT */
#undef main
/* receiver 81 (test_stream_81.py): MUX_DATA_PORT takes the sender's links' connections as 9030 does */
static void *svc_test_data(void *arg) {
    int listener = (int)(intptr_t)arg;
    while (1) {
        int sock = accept(listener, NULL, NULL);
        if (sock < 0) continue;
        int *one = malloc(sizeof(int));
        *one = sock;
        pthread_t t;
        if (pthread_create(&t, NULL, worker_thread, one) == 0) pthread_detach(t);
    }
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    svc_test_root = getenv("MUX_SVC_ROOT");
    if (getenv("MUX_PID_FILE")) ghost_clear();                      /* receiver 78: test_ghost_78.py */
    if (getenv("MUX_SLIP_DIR")) slip_start();                       /* receiver 77: test_ftp_slip_77.py */
    svc_start(getenv("MUX_SVC_PORT") ? atoi(getenv("MUX_SVC_PORT")) : SVC_PORT);
    if (getenv("MUX_FTP_PORT")) ftp_start(atoi(getenv("MUX_FTP_PORT")));
    if (getenv("MUX_STREAM_PORT")) pkgs_start(atoi(getenv("MUX_STREAM_PORT")));   /* receiver 81: test_stream_81.py */
    if (getenv("MUX_DATA_PORT")) {
        receiver_conf(0);
        int sock = socket(AF_INET, SOCK_STREAM, 0), opt = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons((uint16_t)atoi(getenv("MUX_DATA_PORT")));
        if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(sock, 32) == 0) {
            pthread_t t;
            if (pthread_create(&t, NULL, svc_test_data, (void *)(intptr_t)sock) == 0) pthread_detach(t);
        }
    }
    printf("ready\n");
    fflush(stdout);
    while (1) pause();
}
#endif
