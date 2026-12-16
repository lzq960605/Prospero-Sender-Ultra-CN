/* ---- Receiver 81: a pkg streamed straight into Sony's installer ----------
 * 2026-10-31: an 80 GB pkg sent as a file landed at ~560-600 MB/s however
 * many links or writers fed it: the PS5 writes one file a write at a time
 * (nvme_info the same minute: 1520 MB/s into four files). Sony's installer
 * writes a game its own, faster way, and takes a pkg from a web address
 * (ps5upload's Stream install hosts it on the PC; PKG Sender serves it the
 * same way). Here the receiver is the web server, on 127.0.0.1 on the PS5
 * itself, and the pkg's pieces come in over every link as usual.
 *
 * The sender sends the pkg as files under STREAM_PREFIX,
 * "/@stream/<id>/at/<base>" (the pkg from byte base on: its first and last
 * STREAM_PIN bytes go first, as files of their own, then the rest): their
 * pieces go into RAM here (pkgs_put), at base + the piece's offset, never
 * to a drive. The installer reads http://127.0.0.1:STREAM_PORT/<id>.pkg
 * (any byte ranges, any number of connections); a range not here yet waits
 * for its piece. Room: stream_mb (live key, MB). A piece the installer has
 * read past by STREAM_BEHIND goes, except the pkg's first and last
 * STREAM_PIN bytes (its header and tables, read more than once), which the
 * sender sends first. When the room is full, the next piece waits for the
 * installer to read on, so the links send at the installer's speed (its
 * answer is held). A piece the installer is waiting for always gets in.
 *
 * Service-port drive ops (svc_port.c): "sopen\t0\t<id>\t<size>\t<name>",
 * "sinst\t0\t<id>" (asks the installer), "sstat\t0\t<id>" (count = MB the
 * installer read, ms = MB received), "sclose\t0\t<id>". One pkg at a time.
 * Log lines start with "pkg stream:"; the installer's first requests are
 * logged one by one (how it reads a pkg isn't known yet). */

#define STREAM_PIN     (64ull << 20)
#define STREAM_BEHIND  (256ull << 20)
#define STREAM_WAIT_S  180           /* a range the installer waits for this long: the request fails */
#define STREAM_LOG_REQUESTS 64

typedef struct {
    uint64_t off;
    uint32_t len;
    uint8_t *data;
} ps_piece_t;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int open;
    char id[48];
    char name[200];
    uint64_t size;
    ps_piece_t *pieces;
    int count, cap;
    uint64_t cached;                 /* bytes in pieces */
    uint64_t received;               /* bytes put, all told */
    uint64_t served;                 /* bytes sent to the installer, all told */
    uint64_t serve_us, data_wait_us; /* receiver 83: time spent answering requests, and waiting for pieces in it */
    uint64_t last_done_us, idle_us;  /* receiver 83: time with no request open (the installer's own pauses) */
    int open_reqs;
    uint64_t read_hi;                /* the furthest byte the installer has read */
    uint64_t wanted;                 /* a byte a request waits for (UINT64_MAX: none) */
    uint64_t gone_below;             /* the lowest offset a piece was let go above STREAM_PIN */
    int requests, waits, clients;
    int install_rc;
    int installing;
    uint64_t opened_us;
} pks = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};

static int pks_pinned(uint64_t off, uint32_t len) {
    return off < STREAM_PIN || (pks.size > STREAM_PIN && off + len > pks.size - STREAM_PIN);
}

/* lets go of pieces the installer has read past (lock held) */
static void pks_trim(void) {
    if (pks.read_hi < STREAM_BEHIND) return;
    uint64_t below = pks.read_hi - STREAM_BEHIND;
    int keep = 0;
    for (int i = 0; i < pks.count; i++) {
        ps_piece_t *p = &pks.pieces[i];
        if (p->off + p->len <= below && !pks_pinned(p->off, p->len)) {
            if (pks.gone_below == 0 || p->off + p->len > pks.gone_below) pks.gone_below = p->off + p->len;
            pks.cached -= p->len;
            free(p->data);
            continue;
        }
        pks.pieces[keep++] = *p;
    }
    pks.count = keep;
}

static void pks_free_all(void) {
    for (int i = 0; i < pks.count; i++) free(pks.pieces[i].data);
    free(pks.pieces);
    pks.pieces = NULL;
    pks.count = pks.cap = 0;
    pks.cached = 0;
}

/* "/@stream/<id>/at/<base>" -> 1 when it's this stream's (*base set) */
static int pks_mine(const char *path, uint64_t *base) {
    size_t n = strlen(STREAM_PREFIX), idn = strlen(pks.id);
    unsigned long long at = 0;
    if (!pks.open || strncmp(path + n, pks.id, idn) || path[n + idn] != '/') return 0;
    if (sscanf(path + n + idn, "/at/%llu", &at) != 1) return 0;
    *base = at;
    return 1;
}

/* A piece from a connection's writer: 1 kept, 0 refused (no such stream). */
static int pkgs_put(const char *path, uint64_t off, const uint8_t *data, size_t len, uint64_t total) {
    (void)total;
    uint64_t base = 0;
    pthread_mutex_lock(&pks.lock);
    int mine = pks_mine(path, &base);
    off += base;
    if (!mine || off >= pks.size || len == 0 || off + len > pks.size) {
        int ok = mine && len == 0;
        pthread_mutex_unlock(&pks.lock);
        return ok;
    }
    for (int i = 0; i < pks.count; i++)
        if (pks.pieces[i].off == off && pks.pieces[i].len == len) {     /* sent again (a retry): kept as it is */
            pthread_mutex_unlock(&pks.lock);
            return 1;
        }
    uint64_t room = (uint64_t)live_get(&stream_mb) << 20;
    while (pks.open && pks_mine(path, &base) && pks.cached + len > room && !pks_pinned(off, (uint32_t)len) &&
           !(pks.wanted >= off && pks.wanted < off + len)) {
        pks_trim();
        if (pks.cached + len <= room) break;
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        pthread_cond_timedwait(&pks.cond, &pks.lock, &until);
        room = (uint64_t)live_get(&stream_mb) << 20;
    }
    if (!pks.open || !pks_mine(path, &base)) {
        pthread_mutex_unlock(&pks.lock);
        return 0;
    }
    uint8_t *copy = malloc(len);
    if (!copy) {
        pthread_mutex_unlock(&pks.lock);
        lan_log("pkg stream: out of memory for a piece", "", 0);
        return 0;
    }
    memcpy(copy, data, len);
    if (pks.count == pks.cap) {
        int cap = pks.cap ? pks.cap * 2 : 64;
        ps_piece_t *more = realloc(pks.pieces, (size_t)cap * sizeof(*more));
        if (!more) {
            free(copy);
            pthread_mutex_unlock(&pks.lock);
            return 0;
        }
        pks.pieces = more;
        pks.cap = cap;
    }
    pks.pieces[pks.count++] = (ps_piece_t){off, (uint32_t)len, copy};
    pks.cached += len;
    pks.received += len;
    pthread_cond_broadcast(&pks.cond);
    pthread_mutex_unlock(&pks.lock);
    return 1;
}

/* Up to len bytes at off for the installer: bytes copied, 0 if the stream
 * closed, -1 if that range is gone or never came. */
static ssize_t pks_get(uint64_t off, uint8_t *out, size_t len, const char *id) {
    pthread_mutex_lock(&pks.lock);
    uint64_t t0 = mono_us();
    int waited = 0;
    while (1) {
        if (!pks.open || strcmp(id, pks.id)) {
            pthread_mutex_unlock(&pks.lock);
            return 0;
        }
        for (int i = 0; i < pks.count; i++) {
            ps_piece_t *p = &pks.pieces[i];
            if (off >= p->off && off < p->off + p->len) {
                size_t n = (size_t)(p->off + p->len - off);
                if (n > len) n = len;
                memcpy(out, p->data + (off - p->off), n);
                if (off + n > pks.read_hi) pks.read_hi = off + n;
                pks.served += n;
                if (pks.wanted == off) pks.wanted = UINT64_MAX;
                if (waited) pks.data_wait_us += mono_us() - t0;
                pthread_cond_broadcast(&pks.cond);       /* room may have opened */
                pthread_mutex_unlock(&pks.lock);
                return (ssize_t)n;
            }
        }
        if (!pks_pinned(off, 1) && pks.gone_below && off < pks.gone_below) {
            pthread_mutex_unlock(&pks.lock);
            char line[200];
            snprintf(line, sizeof(line), "pkg stream: the installer went back to %.1f MB, let go already "
                     "(raise stream_mb in receiver.conf)", (double)off / 1048576.0);
            lan_log(line, "", 0);
            return -1;
        }
        if (mono_us() - t0 > (uint64_t)STREAM_WAIT_S * 1000000ull) {
            pthread_mutex_unlock(&pks.lock);
            char line[200];
            snprintf(line, sizeof(line), "pkg stream: %.1f MB never came in %d s", (double)off / 1048576.0,
                     STREAM_WAIT_S);
            lan_log(line, "", 0);
            return -1;
        }
        if (!waited) pks.waits++;
        waited = 1;
        pks.wanted = off;
        pthread_cond_broadcast(&pks.cond);               /* a held piece holding it may now come in */
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 1;
        pthread_cond_timedwait(&pks.cond, &pks.lock, &until);
    }
}

/* ---- the web server the installer reads from (127.0.0.1 only) ---- */
static int pks_send_all(int sock, const void *buf, size_t len) {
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

/* one request's head (up to the blank line) into buf: its length, -1 when closed */
static int pks_read_head(int sock, char *buf, size_t size) {
    size_t at = 0;
    while (at + 1 < size) {
        ssize_t n = recv(sock, buf + at, 1, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        at++;
        buf[at] = '\0';
        if (at >= 4 && !memcmp(buf + at - 4, "\r\n\r\n", 4)) return (int)at;
        if (at >= 2 && !memcmp(buf + at - 2, "\n\n", 2)) return (int)at;
    }
    return -1;
}

static void *pks_client(void *arg) {
    int sock = (int)(intptr_t)arg;
    char head[4096];
    uint8_t *buf = malloc(1u << 20);
    pthread_mutex_lock(&pks.lock);
    pks.clients++;
    pthread_mutex_unlock(&pks.lock);
    while (buf && pks_read_head(sock, head, sizeof(head)) > 0) {
        char method[8] = "", target[300] = "";
        if (sscanf(head, "%7s %299s", method, target) != 2) break;
        int is_head = !strcmp(method, "HEAD");
        if (!is_head && strcmp(method, "GET")) break;
        /* "/<id>.pkg" (anything after the id's ".pkg" is ignored) */
        char id[48] = "";
        const char *slash = strrchr(target, '/');
        if (!slash || sscanf(slash + 1, "%47[0-9a-f]", id) != 1 || strncmp(slash + 1 + strlen(id), ".pkg", 4)) {
            pks_send_all(sock, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", 45);
            continue;
        }
        pthread_mutex_lock(&pks.lock);
        uint64_t size = pks.open && !strcmp(id, pks.id) ? pks.size : 0;
        int number = ++pks.requests;
        pthread_mutex_unlock(&pks.lock);
        if (!size) {
            pks_send_all(sock, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", 45);
            continue;
        }
        uint64_t from = 0, to = size - 1;
        int ranged = 0;
        const char *range = strcasestr(head, "\nRange:");
        if (range) {
            unsigned long long a = 0, b = 0;
            const char *eq = strchr(range, '=');
            if (eq && sscanf(eq + 1, "%llu-%llu", &a, &b) == 2) { from = a; to = b; ranged = 1; }
            else if (eq && sscanf(eq + 1, "%llu-", &a) == 1) { from = a; ranged = 1; }
            else if (eq && sscanf(eq + 1, "-%llu", &b) == 1 && b > 0) { from = b >= size ? 0 : size - b; ranged = 1; }
            if (to >= size) to = size - 1;
            if (from > to) {
                char bad[160];
                int n = snprintf(bad, sizeof(bad), "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\n"
                                 "Content-Length: 0\r\n\r\n", (unsigned long long)size);
                pks_send_all(sock, bad, (size_t)n);
                continue;
            }
        }
        if (number <= STREAM_LOG_REQUESTS) {
            char line[300];
            snprintf(line, sizeof(line), "pkg stream: installer %s #%d bytes %llu-%llu (%.1f MB)%s", method, number,
                     (unsigned long long)from, (unsigned long long)to, (double)(to - from + 1) / 1048576.0,
                     ranged ? "" : " (whole pkg)");
            lan_log(line, "", 0);
        }
        char reply[400];
        int n = ranged
            ? snprintf(reply, sizeof(reply), "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                       "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\nContent-Length: %llu\r\n\r\n",
                       (unsigned long long)from, (unsigned long long)to, (unsigned long long)size,
                       (unsigned long long)(to - from + 1))
            : snprintf(reply, sizeof(reply), "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                       "Accept-Ranges: bytes\r\nContent-Length: %llu\r\n\r\n", (unsigned long long)size);
        if (pks_send_all(sock, reply, (size_t)n) < 0) break;
        if (is_head) continue;
        uint64_t began = mono_us();
        pthread_mutex_lock(&pks.lock);
        if (pks.open_reqs == 0 && pks.last_done_us) pks.idle_us += began - pks.last_done_us;
        pks.open_reqs++;
        pthread_mutex_unlock(&pks.lock);
        int ok = 1;
        for (uint64_t at = from; at <= to && ok;) {
            size_t want = (size_t)(to - at + 1 < (1u << 20) ? to - at + 1 : (1u << 20));
            ssize_t got = pks_get(at, buf, want, id);
            if (got <= 0) { ok = 0; break; }
            if (pks_send_all(sock, buf, (size_t)got) < 0) { ok = 0; break; }
            at += (uint64_t)got;
        }
        uint64_t ended = mono_us();
        pthread_mutex_lock(&pks.lock);
        pks.serve_us += ended - began;
        if (--pks.open_reqs == 0) pks.last_done_us = ended;
        pthread_mutex_unlock(&pks.lock);
        if (!ok) break;           /* a short answer: the installer sees the connection end */
    }
    pthread_mutex_lock(&pks.lock);
    pks.clients--;
    pthread_mutex_unlock(&pks.lock);
    free(buf);
    close(sock);
    return NULL;
}

static void *pks_server(void *arg) {
    int listener = (int)(intptr_t)arg;
    while (1) {
        int sock = accept(listener, NULL, NULL);
        if (sock < 0) {
            if (errno == EINTR) continue;
            sleep(1);
            continue;
        }
        int big = 4 << 20;
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
        pthread_t t;
        if (pthread_create(&t, NULL, pks_client, (void *)(intptr_t)sock) == 0) pthread_detach(t);
        else close(sock);
    }
    return NULL;
}

static int stream_port = STREAM_PORT;

static void pkgs_start(int port) {
    stream_port = port;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return;
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);     /* the PS5's own installer only */
    addr.sin_port = htons((uint16_t)port);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sock, 16) < 0) {
        close(sock);
        lan_log("pkg stream: port taken, no streamed installs", "", 0);
        return;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, pks_server, (void *)(intptr_t)sock) == 0) pthread_detach(t);
}

/* ---- the service port's ops ---- */
static int32_t pks_open(const char *arg) {
    char id[48] = "", name[200] = "";
    unsigned long long size = 0;
    if (sscanf(arg, "%47[0-9a-f]\t%llu\t%199[^\n]", id, &size, name) != 3 || strlen(id) < 8 || size < 0x1000)
        return EINVAL;
    pthread_mutex_lock(&pks.lock);
    if (pks.open && strcmp(pks.id, id) && (pks.installing || pks.clients)) {
        pthread_mutex_unlock(&pks.lock);
        return EBUSY;
    }
    if (pks.open && !strcmp(pks.id, id)) {           /* the same pkg again (a resent start): as it is */
        pthread_mutex_unlock(&pks.lock);
        return 0;
    }
    pks_free_all();
    snprintf(pks.id, sizeof(pks.id), "%s", id);
    snprintf(pks.name, sizeof(pks.name), "%s", name);
    pks.size = size;
    pks.received = pks.served = pks.read_hi = pks.gone_below = 0;
    pks.serve_us = pks.data_wait_us = pks.last_done_us = pks.idle_us = 0;
    pks.open_reqs = 0;
    pks.wanted = UINT64_MAX;
    pks.requests = pks.waits = 0;
    pks.install_rc = 0;
    pks.installing = 0;
    pks.opened_us = mono_us();
    pks.open = 1;
    pthread_cond_broadcast(&pks.cond);
    pthread_mutex_unlock(&pks.lock);
    char line[400];
    snprintf(line, sizeof(line), "pkg stream: %s (%.1f MB) as %s, room %d MB", name, (double)size / 1048576.0, id,
             live_get(&stream_mb));
    lan_log(line, "", 0);
    return 0;
}

static int slip_install_uri(const char *uri, const char *name, int *rc);    /* slipstream.c */

static int32_t pks_install(const char *id) {
    char uri[120], name[200];
    pthread_mutex_lock(&pks.lock);
    if (!pks.open || strcmp(pks.id, id)) {
        pthread_mutex_unlock(&pks.lock);
        return ENOENT;
    }
    pks.installing = 1;
    snprintf(name, sizeof(name), "%s", pks.name);
    pthread_mutex_unlock(&pks.lock);
    snprintf(uri, sizeof(uri), "http://127.0.0.1:%d/%s.pkg", stream_port, id);
    int rc = 0;
    int32_t error = slip_install_uri(uri, name, &rc);
    pthread_mutex_lock(&pks.lock);
    pks.install_rc = rc;
    if (error) pks.installing = 0;
    pthread_mutex_unlock(&pks.lock);
    char line[400];
    if (error == ENOSYS) snprintf(line, sizeof(line), "pkg stream: no installer in this receiver (Slipstream off or "
                                  "it failed to load this boot)");
    else snprintf(line, sizeof(line), "pkg stream: asked Sony's installer for %s: answered 0x%08x%s", uri,
                  (unsigned)rc, rc ? " (homebrew pkgs need a pkg-signing helper)" : "");
    lan_log(line, "", 0);
    return error ? error : (rc ? EIO : 0);
}

/* count = MB the installer has read, ms = MB received; error = the install answer's errno-ish */
static int32_t pks_stat(const char *id, uint32_t *read_mb, uint32_t *got_mb) {
    pthread_mutex_lock(&pks.lock);
    int32_t error = !pks.open || strcmp(pks.id, id) ? ENOENT : pks.install_rc ? EIO : 0;
    *read_mb = (uint32_t)(pks.read_hi >> 20);
    *got_mb = (uint32_t)(pks.received >> 20);
    pthread_mutex_unlock(&pks.lock);
    return error;
}

static int32_t pks_close(const char *id) {
    pthread_mutex_lock(&pks.lock);
    if (!pks.open || strcmp(pks.id, id)) {
        pthread_mutex_unlock(&pks.lock);
        return ENOENT;
    }
    char line[600];
    double took = (double)(mono_us() - pks.opened_us) / 1e6;
    snprintf(line, sizeof(line), "pkg stream: %s done: installer read %.1f of %.1f MB (%.0f MB/s over %.0f s), "
             "%d requests, waited for pieces %d times; answering took %.0f s in all (%.0f s of it waiting for "
             "pieces), no request open for %.0f s (the installer's own pauses)", pks.name,
             (double)pks.read_hi / 1048576.0, (double)pks.size / 1048576.0,
             took > 0 ? (double)pks.served / 1048576.0 / took : 0.0, took, pks.requests, pks.waits,
             (double)pks.serve_us / 1e6, (double)pks.data_wait_us / 1e6, (double)pks.idle_us / 1e6);
    pks.open = 0;
    pks.installing = 0;
    pks_free_all();
    pthread_cond_broadcast(&pks.cond);
    pthread_mutex_unlock(&pks.lock);
    lan_log(line, "", 0);
    return 0;
}

/* for the receiver's status answer: "" or "; pkg stream: ..." */
__attribute__((unused)) static void pkgs_status(char *out, size_t size) {
    pthread_mutex_lock(&pks.lock);
    if (!pks.open) snprintf(out, size, "%s", "");
    else snprintf(out, size, "; pkg stream: %.0f of %.0f MB read by the installer, %.0f MB here", (double)pks.read_hi / 1048576.0,
                  (double)pks.size / 1048576.0, (double)pks.cached / 1048576.0);
    pthread_mutex_unlock(&pks.lock);
}

#ifdef MUX_SVC_TEST
/* tests: MUX_STREAM_FAKE_OUT stands in for Sony's installer: it reads the
 * pkg from the web server in 3 MB ranges (header first, twice) into that file */
static void *pks_fake_installer(void *arg) {
    char *uri = arg;
    const char *out_path = getenv("MUX_STREAM_FAKE_OUT");
    int port = 0;
    char id[48] = "";
    sscanf(uri, "http://127.0.0.1:%d/%47[0-9a-f]", &port, id);
    uint64_t size = 0;
    pthread_mutex_lock(&pks.lock);
    size = pks.size;
    pthread_mutex_unlock(&pks.lock);
    FILE *out = fopen(out_path, "wb");
    uint8_t *buf = malloc(3u << 20);
    int ok = out && buf;
    for (int pass = 0; ok && pass < 2; pass++) {          /* the header twice, as installers check it */
        uint64_t at = 0, end = size < (1u << 20) ? size : (1u << 20);
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons((uint16_t)port);
        if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) { ok = 0; close(s); break; }
        char req[200];
        int n = snprintf(req, sizeof(req), "GET /%s.pkg HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-%llu\r\n\r\n", id,
                         (unsigned long long)(end - 1));
        pks_send_all(s, req, (size_t)n);
        char head[1024];
        if (pks_read_head(s, head, sizeof(head)) <= 0 || !strstr(head, "206")) ok = 0;
        while (ok && at < end) { ssize_t r = recv(s, buf, (size_t)(end - at), 0); if (r <= 0) ok = 0; else at += (uint64_t)r; }
        close(s);
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((uint16_t)port);
    if (ok && connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) ok = 0;
    for (uint64_t at = 0; ok && at < size;) {           /* keep-alive: one connection, many ranges */
        uint64_t end = at + (3u << 20) > size ? size : at + (3u << 20);
        char req[200];
        int n = snprintf(req, sizeof(req), "GET /%s.pkg HTTP/1.1\r\nRange: bytes=%llu-%llu\r\n\r\n", id,
                         (unsigned long long)at, (unsigned long long)(end - 1));
        pks_send_all(s, req, (size_t)n);
        char head[1024];
        if (pks_read_head(s, head, sizeof(head)) <= 0 || !strstr(head, "206")) { ok = 0; break; }
        uint64_t got = 0;
        while (ok && got < end - at) {
            ssize_t r = recv(s, buf, (size_t)(end - at - got), 0);
            if (r <= 0) { ok = 0; break; }
            if (fwrite(buf, 1, (size_t)r, out) != (size_t)r) ok = 0;
            got += (uint64_t)r;
        }
        at = end;
    }
    close(s);
    if (out) fclose(out);
    free(buf);
    lan_log(ok ? "pkg stream: fake installer read the whole pkg" : "pkg stream: fake installer failed", "", 0);
    free(uri);
    return NULL;
}
#endif

/* ---- receiver 83: a pkg copied to the drive first, then installed from that file ----
 * Sender 6.26 "Copy it to the drive first, then install": the pkg goes over the
 * links as an ordinary file (the drive's full write speed), then
 * "linst\t0\t<path>" asks Sony's installer to install that file, the same call
 * Slipstream makes for its own pkg (the way ps5upload installs an uploaded pkg).
 * "lprog\t0\t<path>" gives the size of a file under /user/app, /user/patch or
 * /user/addcont, so the sender can watch the installed copy grow. */
static int pkl_installing_path(const char *path) {
    static const char *roots[] = {"/user/app/", "/user/patch/", "/user/addcont/", "/mnt/ext1/user/app/",
                                  "/mnt/ext1/user/patch/", "/mnt/ext1/user/addcont/"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); i++)
        if (!strncmp(path, roots[i], strlen(roots[i]))) return 1;
    return 0;
}

/* *rc the installer's answer, *asked_at this clock (s) when it was asked; error ENOENT / EINVAL (not a pkg) /
 * ENOSYS (no installer) */
static int32_t pkl_install(const char *path, uint32_t *rc_out, uint32_t *asked_at) {
    /* build uri first: when nullfs mounts /mnt/ext1/... onto /user/data/..., the /data/... path
     * (which is itself a nullfs of /user/data) doesn't see submounts placed on /user/data/...,
     * so stat(/data/...) returns ENOENT. Use /user/data/... for stat and fopen. */
    char uri[700], name[200];
    snprintf(uri, sizeof(uri), "%s%s", strncmp(path, "/data/", 6) ? "" : "/user", path);
    const char *check_path = uri[0] ? uri : path;    /* /user/data/... when available, else path as-is */
    struct stat st;
    if (stat(check_path, &st) < 0 || !S_ISREG(st.st_mode)) {
        /* fall back to original path in case nullfs isn't active */
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) return ENOENT;
        check_path = path;
    }
    *asked_at = (uint32_t)time(NULL);
    unsigned char magic[4] = {0};
    FILE *f = fopen(check_path, "rb");
    if (!f) return errno ? errno : EIO;
    size_t got = fread(magic, 1, 4, f);
    fclose(f);
    if (got != 4 || magic[0] != 0x7f || (memcmp(magic + 1, "CNT", 3) && memcmp(magic + 1, "FIH", 3))) {
        char mline[320];
        snprintf(mline, sizeof(mline), "pkg install: %s bad magic %02x %02x %02x %02x (got %zu)",
                 check_path, magic[0], magic[1], magic[2], magic[3], got);
        lan_log(mline, "", 0);
        return EINVAL;
    }
    const char *base = strrchr(path, '/');
    snprintf(name, sizeof(name), "%s", base ? base + 1 : path);
    char *dot = strrchr(name, '.');
    if (dot) *dot = '\0';
    int rc = 0;
    int32_t error = slip_install_uri(uri, name, &rc);
    *rc_out = (uint32_t)rc;
    char line[900];
    if (error == ENOSYS) snprintf(line, sizeof(line), "pkg install: no installer in this receiver (Slipstream off, or "
                                  "Sony's installer failed to load this boot)");
    else snprintf(line, sizeof(line), "pkg install: asked Sony's installer for %s (%.0f MB, on the drive): answered "
                  "0x%08x%s", uri, (double)st.st_size / 1048576.0, (unsigned)rc, rc ? " (refused)" : "");
    lan_log(line, "", 0);
    return error;
}

/* receiver 84: "llink\t0\t<pkg on the M.2>\t<link on the internal drive>": Sony's installer refuses a pkg at
 * /mnt/ext1/... (0x80b2150f, 2026-10-31) and takes one under /user/data; a link there lets it read the M.2's
 * copy (the M.2 writes one file ~3x faster than the internal drive). Only inside the install folders. */
#define PKL_M2_DIR "/mnt/ext1/prospero-sender/install/"
#define PKL_INTERNAL_DIR "/data/prospero-sender/install/"
static const char *pkl_test_root;      /* tests: both may be anywhere under it */
/* Receiver App 0.20 (src/playgo_fill.c): a link in /data doesn't hold on the PS5 (0.19), so the app puts a
 * stand-in there instead: the pkg's size, its first and last 64 MB. Weak: the payload receiver links.
 * 0.23: PS5-native FIH pkgs (\x7FFIH) have CRC validation. A sparse stand-in has wrong CRC. Instead,
 * nullfs-mount the M.2 directory onto the /data path so Sony reads real data from the M.2 — no stand-in
 * needed, CRC correct. The mount goes through the install helper (helper 4). */
int playgo_stand_in(const char *m2, const char *path) __attribute__((weak));
int playgo_helper_mount(const char *target, const char *path) __attribute__((weak));
int playgo_helper_unmount(const char *path) __attribute__((weak));
static int pkl_is_fih(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint8_t m[4] = {0};
    int fih = read(fd, m, 4) == 4 && m[0] == 0x7f && m[1] == 'F' && m[2] == 'I' && m[3] == 'H';
    close(fd);
    return fih;
}
static int32_t pkl_link(const char *spec) {
    char target[600] = "", link[600] = "";
    if (sscanf(spec, "%599[^\t]\t%599[^\n]", target, link) != 2) return EINVAL;
    if (strstr(target, "..") || strstr(link, "..")) return EPERM;
    int ok = !strncmp(target, PKL_M2_DIR, strlen(PKL_M2_DIR)) && !strncmp(link, PKL_INTERNAL_DIR, strlen(PKL_INTERNAL_DIR));
    if (pkl_test_root && !strncmp(target, pkl_test_root, strlen(pkl_test_root)) &&
        !strncmp(link, pkl_test_root, strlen(pkl_test_root))) ok = 1;
    if (!ok) return EPERM;
    struct stat st;
    if (stat(target, &st) < 0 || !S_ISREG(st.st_mode)) return ENOENT;
    char dir[600];
    snprintf(dir, sizeof(dir), "%s", link);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        mkdir_p(dir);
    }
    /* try to unmount any stale nullfs mount from a previous run */
    if (playgo_helper_unmount) {
        char user_dir[600];
        if (!strncmp(link, "/data/", 6))
            snprintf(user_dir, sizeof(user_dir), "/user%s", dir);
        else
            snprintf(user_dir, sizeof(user_dir), "%s", dir);
        playgo_helper_unmount(user_dir);     /* ignore errors: may not be mounted */
    }
    /* 0.23 fix: PS5-native FIH pkgs — nullfs mount the M.2 install directory onto /user/data/...
     * (not /data/..., because /data is itself a nullfs mount of /user/data — a mount placed on
     * /data/... is invisible when Sony opens /user/data/...). The mount makes Sony read real data
     * from the M.2, so CRC validation passes. Also write a .m2 note (like stand-ins do) so
     * playgo_fill.c's pf_move() knows the real /mnt/ext1 path and can do an instant rename()
     * without EXDEV. Fall back to stand-in if mount isn't available. */
    int fih = pkl_is_fih(target);
    int32_t error;
    const char *method;
    if (fih && playgo_helper_mount) {
        /* mount the M.2 install directory onto /user/data/... (not /data/...) */
        char target_dir[600], user_link_dir[600];
        snprintf(target_dir, sizeof(target_dir), "%s", target);
        char *ts = strrchr(target_dir, '/');
        if (ts && ts != target_dir) *ts = '\0';
        /* /data/prospero-sender/install -> /user/data/prospero-sender/install */
        if (!strncmp(link, "/data/", 6))
            snprintf(user_link_dir, sizeof(user_link_dir), "/user%.*s",
                     (int)(strrchr(link, '/') - link), link);
        else {
            snprintf(user_link_dir, sizeof(user_link_dir), "%s", link);
            char *ls = strrchr(user_link_dir, '/');
            if (ls && ls != user_link_dir) *ls = '\0';
        }
        error = playgo_helper_mount(target_dir, user_link_dir);
        method = "nullfs mount";
        if (error) {
            /* mount failed — fall back to stand-in */
            char failmsg[800];
            snprintf(failmsg, sizeof(failmsg), "pkg install: nullfs mount %s -> %s failed (%s), falling back to stand-in",
                     target_dir, user_link_dir, strerror(error));
            lan_log(failmsg, "", 0);
            goto stand_in;
        }
        /* write an .m2 note on the M.2 (target side), not under the mount point (link side).
         * Writing to /data/.../game.pkg.m2 lands on the underlying /user/data dir hidden behind
         * the nullfs mount — invisible through the mount. Writing to /mnt/ext1/.../game.pkg.m2
         * is visible through the nullfs mount as /user/data/.../game.pkg.m2. */
        {
            char m2_note[700];
            snprintf(m2_note, sizeof(m2_note), "%s.m2", target);
            FILE *nf = fopen(m2_note, "w");
            if (nf) { fprintf(nf, "%s\n", target); fclose(nf); }
        }
    } else {
stand_in:
        unlink(link);
        if (playgo_stand_in) error = playgo_stand_in(target, link);
        else error = rx_symlink(target, link) < 0 ? (errno ? errno : EIO) : 0;
        method = playgo_stand_in ? "a stand-in" : "linked";
    }
    char line[1400];
    snprintf(line, sizeof(line), "pkg install: %s %s -> %s (%.0f MB)%s%s", method, link,
             target, (double)st.st_size / 1048576.0, error ? ": " : "", error ? strerror(error) : "");
    lan_log(line, "", 0);
    return error;
}

/* an installed file's size (MB) and when it last changed (this clock, s): Sony's installer makes app.pkg
 * full size at once and fills it in, then writes app.json and app.xml beside it at the end (2026-10-31) */
static int32_t pkl_size(const char *path, uint32_t *mb, uint32_t *mtime) {
    struct stat st;
    if (stat(path, &st) < 0) return errno ? errno : ENOENT;
    *mb = (uint32_t)(st.st_size >> 20);
    *mtime = (uint32_t)st.st_mtime;
    return 0;
}

#ifdef MUX_SVC_TEST
/* tests: MUX_LOCAL_FAKE_OUT stands in for Sony's installer installing a file
 * on the drive: copies it there in 4 MB steps, 20 ms apart */
static void *pkl_fake_installer(void *arg) {
    char *path = arg;
    FILE *in = fopen(path, "rb"), *out = fopen(getenv("MUX_LOCAL_FAKE_OUT"), "wb");
    static uint8_t buf[4u << 20];
    size_t n;
    while (in && out && (n = fread(buf, 1, sizeof(buf), in)) > 0) {
        fwrite(buf, 1, n, out);
        fflush(out);
        usleep(20000);
    }
    if (in) fclose(in);
    if (out) fclose(out);
    char json[700];                                   /* written last, as Sony's installer does */
    snprintf(json, sizeof(json), "%s", getenv("MUX_LOCAL_FAKE_OUT"));
    char *slash = strrchr(json, '/');
    if (slash) {
        snprintf(slash + 1, sizeof(json) - (size_t)(slash + 1 - json), "app.json");
        FILE *j = fopen(json, "w");
        if (j) { fputs("{}\n", j); fclose(j); }
    }
    free(path);
    return NULL;
}
#endif
