/* ---- Receiver 77: the FTP server (TCP 2122) --------------------------------
 * Replaces prospero_ftpd.elf (no source; the sender sent it before the
 * receiver): one payload instead of two, on the same port, so the sender's
 * FTP code and any FTP client (FileZilla etc.) work unchanged.
 *
 * On the console's own networking only (its Ethernet port, Wi-Fi): the USB
 * lanes' TCP is the receiver's own. Any user name and password. Paths are
 * the console's, from "/". Each control connection has its own thread, so
 * several transfers at once each get their own; data connections are
 * passive (PASV/EPSV) or active (PORT).
 *
 * Speed (the old server: ~45 MB/s): 8 MB socket buffers, 4 MB reads and
 * writes, and a new large file on a /mnt drive made from the spare pool
 * when the client said its size first (ALLO).
 *
 * Commands: USER PASS SYST FEAT OPTS TYPE MODE STRU NOOP QUIT PWD XPWD CWD
 * XCWD CDUP PASV EPSV PORT LIST NLST MLSD MLST SIZE MDTM REST ALLO RETR
 * STOR APPE DELE MKD XMKD RMD XRMD RNFR RNTO SITE CHMOD. Others: 502
 * (prospero_ftpd's SELF too, which the sender then stops asking). */

#include <ctype.h>
#include <dirent.h>
#include <strings.h>

#define FTP_BUF         (4u << 20)
#define FTP_SOCKBUF     (8 << 20)
#define FTP_DATA_WAIT_S 30

typedef struct {
    int ctrl, pasv, data_port_set;
    struct sockaddr_in port_addr;          /* PORT's address */
    char cwd[1024], rename_from[1024];
    uint64_t rest, allo;
    uint8_t *buf;
} ftp_t;

static volatile int ftp_sessions;

static void ftp_reply(ftp_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ftp_reply(ftp_t *s, const char *fmt, ...) {
    char line[1400];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, args);
    va_end(args);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 3) n = (int)sizeof(line) - 3;
    line[n++] = '\r';
    line[n++] = '\n';
    send(s->ctrl, line, (size_t)n, MSG_NOSIGNAL);
}

/* arg made absolute against the session's folder, "." and ".." resolved */
static void ftp_path(const ftp_t *s, const char *arg, char *out, size_t size) {
    char joined[2200];
    if (!arg || !*arg) snprintf(joined, sizeof(joined), "%s", s->cwd);
    else if (arg[0] == '/') snprintf(joined, sizeof(joined), "%s", arg);
    else snprintf(joined, sizeof(joined), "%s/%s", s->cwd, arg);
    char *parts[256];
    int count = 0;
    for (char *save = NULL, *p = strtok_r(joined, "/", &save); p && count < 256; p = strtok_r(NULL, "/", &save)) {
        if (!strcmp(p, ".")) continue;
        if (!strcmp(p, "..")) {
            if (count) count--;
            continue;
        }
        parts[count++] = p;
    }
    size_t at = 0;
    out[0] = '\0';
    for (int i = 0; i < count && at < size - 1; i++) at += (size_t)snprintf(out + at, size - at, "/%s", parts[i]);
    if (!count) snprintf(out, size, "/");
}

static void ftp_bufs(int fd) {
    int big = FTP_SOCKBUF;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof(big));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof(big));
}

/* The data connection the last PASV/EPSV/PORT set up; -1 if none */
static int ftp_data_open(ftp_t *s) {
    int fd = -1;
    if (s->pasv >= 0) {
        struct pollfd p = {s->pasv, POLLIN, 0};
        if (poll(&p, 1, FTP_DATA_WAIT_S * 1000) == 1) fd = accept(s->pasv, NULL, NULL);
        close(s->pasv);
        s->pasv = -1;
    } else if (s->data_port_set) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            ftp_bufs(fd);
            if (connect(fd, (struct sockaddr *)&s->port_addr, sizeof(s->port_addr)) < 0) {
                close(fd);
                fd = -1;
            }
        }
        s->data_port_set = 0;
    }
    if (fd >= 0) ftp_bufs(fd);
    return fd;
}

static int ftp_pasv(ftp_t *s, int extended) {
    if (s->pasv >= 0) close(s->pasv);
    s->pasv = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in local;
    socklen_t len = sizeof(local);
    if (s->pasv < 0 || getsockname(s->ctrl, (struct sockaddr *)&local, &len) < 0) return -1;
    ftp_bufs(s->pasv);     /* set before listen: accepted sockets inherit the window */
    local.sin_port = 0;
    len = sizeof(local);
    if (bind(s->pasv, (struct sockaddr *)&local, sizeof(local)) < 0 || listen(s->pasv, 1) < 0 ||
        getsockname(s->pasv, (struct sockaddr *)&local, &len) < 0) {
        close(s->pasv);
        s->pasv = -1;
        return -1;
    }
    unsigned ip = ntohl(local.sin_addr.s_addr), port = ntohs(local.sin_port);
    if (extended) ftp_reply(s, "229 Entering Extended Passive Mode (|||%u|)", port);
    else ftp_reply(s, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255,
                   ip & 255, port >> 8, port & 255);
    return 0;
}

static int ftp_send_all(int fd, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* LIST (ls -l lines), NLST (names) or MLSD (facts) of a folder, or one file */
static void ftp_list(ftp_t *s, const char *arg, int kind) {
    char path[1100];
    while (arg && arg[0] == '-') {           /* "LIST -la": options, ignored */
        const char *sp = strchr(arg, ' ');
        arg = sp ? sp + 1 : "";
    }
    ftp_path(s, arg, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) < 0) {
        ftp_reply(s, "550 %s: %s", path, strerror(errno));
        return;
    }
    ftp_reply(s, "150 Here comes the listing");
    int fd = ftp_data_open(s);
    if (fd < 0) {
        ftp_reply(s, "425 No data connection");
        return;
    }
    DIR *d = S_ISDIR(st.st_mode) ? opendir(path) : NULL;
    const char *single = S_ISDIR(st.st_mode) ? NULL : (strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    char line[1400];
    size_t used = 0;
    time_t now = time(NULL);
    for (;;) {
        const char *name = single;
        struct dirent *e = NULL;
        char full[1400];
        if (!single) {
            if (!d || !(e = readdir(d))) break;
            name = e->d_name;
            if (kind != 2 && (!strcmp(name, ".") || !strcmp(name, ".."))) continue;
            snprintf(full, sizeof(full), "%s/%s", strcmp(path, "/") ? path : "", name);
        } else {
            snprintf(full, sizeof(full), "%s", path);
        }
        struct stat es;
        if (lstat(full, &es) < 0) {
            if (single) break;
            continue;
        }
        int n;
        if (kind == 1) {
            n = snprintf(line, sizeof(line), "%s\r\n", name);
        } else if (kind == 2) {
            struct tm tm;
            gmtime_r(&es.st_mtime, &tm);
            n = snprintf(line, sizeof(line), "type=%s;size=%llu;modify=%04d%02d%02d%02d%02d%02d;UNIX.mode=0%o; %s\r\n",
                         !strcmp(name, ".") ? "cdir" : !strcmp(name, "..") ? "pdir" : S_ISDIR(es.st_mode) ? "dir" : "file",
                         (unsigned long long)es.st_size, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                         tm.tm_min, tm.tm_sec, (unsigned)(es.st_mode & 07777), name);
        } else {
            char when[32], mode[11] = "----------";
            struct tm tm;
            localtime_r(&es.st_mtime, &tm);
            strftime(when, sizeof(when), now - es.st_mtime < 180 * 86400 ? "%b %e %H:%M" : "%b %e  %Y", &tm);
            mode[0] = S_ISDIR(es.st_mode) ? 'd' : S_ISLNK(es.st_mode) ? 'l' : '-';
            for (int i = 0; i < 9; i++)
                if (es.st_mode & (0400 >> i)) mode[1 + i] = "rwxrwxrwx"[i];
            n = snprintf(line, sizeof(line), "%s 1 ps5 ps5 %llu %s %s\r\n", mode, (unsigned long long)es.st_size, when, name);
        }
        if (n > 0 && n < (int)sizeof(line)) {
            if (used + (size_t)n > FTP_BUF) {
                if (ftp_send_all(fd, s->buf, used) < 0) break;
                used = 0;
            }
            memcpy(s->buf + used, line, (size_t)n);
            used += (size_t)n;
        }
        if (single) break;
    }
    if (d) closedir(d);
    int ok = ftp_send_all(fd, s->buf, used) == 0;
    close(fd);
    if (ok) ftp_reply(s, "226 Listing sent");
    else ftp_reply(s, "426 Listing cut off");
}

static void ftp_retr(ftp_t *s, const char *arg) {
    char path[1100];
    ftp_path(s, arg, path, sizeof(path));
    int file = open(path, O_RDONLY);
    struct stat st;
    if (file < 0 || fstat(file, &st) < 0 || S_ISDIR(st.st_mode)) {
        ftp_reply(s, "550 %s: %s", path, file < 0 ? strerror(errno) : "a folder");
        if (file >= 0) close(file);
        s->rest = 0;
        return;
    }
    off_t at = (off_t)s->rest;
    s->rest = 0;
    ftp_reply(s, "150 Sending %s (%llu bytes)", path, (unsigned long long)st.st_size);
    int fd = ftp_data_open(s);
    if (fd < 0) {
        close(file);
        ftp_reply(s, "425 No data connection");
        return;
    }
    int ok = 1;
    for (;;) {
        ssize_t n = pread(file, s->buf, FTP_BUF, at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = n == 0;
            break;
        }
        if (ftp_send_all(fd, s->buf, (size_t)n) < 0) {
            ok = 0;
            break;
        }
        at += n;
    }
    close(file);
    close(fd);
    if (ok) ftp_reply(s, "226 Sent");
    else ftp_reply(s, "426 Transfer cut off");
}

static void ftp_stor(ftp_t *s, const char *arg, int append) {
    char path[1100];
    ftp_path(s, arg, path, sizeof(path));
    uint64_t at = s->rest, size_hint = s->allo;
    s->rest = s->allo = 0;
    int file = -1, from_spare = 0;
    /* a new large file on a /mnt drive: recycled blocks if the client said
     * how big it is (ALLO); spare_take renames a spare to path */
    if (!append && !at && size_hint >= SPARE_MIN && access(path, F_OK) < 0 && spare_take(path, size_hint)) {
        file = open(path, O_WRONLY);
        from_spare = file >= 0;
    }
    if (file < 0) file = open(path, O_WRONLY | O_CREAT | (append ? O_APPEND : at ? 0 : O_TRUNC), 0777);
    if (file < 0) {
        ftp_reply(s, "553 %s: %s", path, strerror(errno));
        return;
    }
    ftp_reply(s, "150 Ready for %s", path);
    int fd = ftp_data_open(s);
    if (fd < 0) {
        close(file);
        ftp_reply(s, "425 No data connection");
        return;
    }
    uint64_t total = 0, t0 = mono_us();
    int ok = 1;
    size_t have = 0;
    for (;;) {
        ssize_t n = recv(fd, s->buf + have, FTP_BUF - have, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n > 0) have += (size_t)n;
        if ((n <= 0 && have) || have == FTP_BUF) {
            const uint8_t *p = s->buf;
            size_t left = have;
            while (left) {
                ssize_t w = append ? write(file, p, left) : pwrite(file, p, left, (off_t)(at + total));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    ok = 0;
                    break;
                }
                p += w;
                left -= (size_t)w;
                total += (uint64_t)w;
            }
            have = 0;
            if (!ok) break;
        }
        if (n < 0) ok = 0;
        if (n <= 0) break;
    }
    if (ok && !append && (from_spare || at + total < size_hint)) ok = ftruncate(file, (off_t)(at + total)) == 0;   /* a spare may be bigger */
    else if (ok && !append && !at && size_hint >= SPARE_MIN && at + total != size_hint) ok = ftruncate(file, (off_t)total) == 0;
    close(file);
    close(fd);
    if (total >= (64u << 20)) {
        char line[1300];
        double s_taken = (double)(mono_us() - t0) / 1e6;
        snprintf(line, sizeof(line), "FTP: %s %s: %.0f MB at %.0f MB/s", ok ? "stored" : "cut off", path,
                 (double)total / 1048576.0, s_taken > 0 ? (double)total / 1048576.0 / s_taken : 0.0);
        lan_log(line, "", 0);
    }
    if (ok) ftp_reply(s, "226 Stored");
    else ftp_reply(s, "451 Transfer cut off");
}

static int ftp_cmd(ftp_t *s, char *line) {
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = '\0';
    else arg = "";
    for (char *c = line; *c; c++) *c = (char)toupper((unsigned char)*c);
    char path[1100];
    struct stat st;
    if (!strcmp(line, "USER")) ftp_reply(s, "331 Any password will do");
    else if (!strcmp(line, "PASS")) ftp_reply(s, "230 Logged in");
    else if (!strcmp(line, "SYST")) ftp_reply(s, "215 UNIX Type: L8");
    else if (!strcmp(line, "FEAT")) ftp_reply(s, "211-Features:\r\n MLSD\r\n MLST type*;size*;modify*;\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n EPSV\r\n UTF8\r\n211 End");
    else if (!strcmp(line, "OPTS")) ftp_reply(s, "200 OK");
    else if (!strcmp(line, "TYPE") || !strcmp(line, "MODE") || !strcmp(line, "STRU")) ftp_reply(s, "200 OK");
    else if (!strcmp(line, "NOOP")) ftp_reply(s, "200 OK");
    else if (!strcmp(line, "QUIT")) {
        ftp_reply(s, "221 Bye");
        return -1;
    } else if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) ftp_reply(s, "257 \"%s\"", s->cwd);
    else if (!strcmp(line, "CWD") || !strcmp(line, "XCWD") || !strcmp(line, "CDUP")) {
        ftp_path(s, !strcmp(line, "CDUP") ? ".." : arg, path, sizeof(path));
        if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            snprintf(s->cwd, sizeof(s->cwd), "%s", path);
            ftp_reply(s, "250 Now in %s", s->cwd);
        } else {
            ftp_reply(s, "550 %s: not a folder", path);
        }
    } else if (!strcmp(line, "PASV") || !strcmp(line, "EPSV")) {
        if (ftp_pasv(s, line[0] == 'E') < 0) ftp_reply(s, "425 Can't open a data port");
    } else if (!strcmp(line, "PORT")) {
        unsigned h[6];
        if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &h[0], &h[1], &h[2], &h[3], &h[4], &h[5]) == 6) {
            memset(&s->port_addr, 0, sizeof(s->port_addr));
            s->port_addr.sin_family = AF_INET;
            s->port_addr.sin_addr.s_addr = htonl(h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3]);
            s->port_addr.sin_port = htons((uint16_t)(h[4] << 8 | h[5]));
            s->data_port_set = 1;
            if (s->pasv >= 0) close(s->pasv);
            s->pasv = -1;
            ftp_reply(s, "200 PORT OK");
        } else {
            ftp_reply(s, "501 Bad PORT");
        }
    } else if (!strcmp(line, "LIST")) ftp_list(s, arg, 0);
    else if (!strcmp(line, "NLST")) ftp_list(s, arg, 1);
    else if (!strcmp(line, "MLSD")) ftp_list(s, arg, 2);
    else if (!strcmp(line, "MLST")) {
        ftp_path(s, arg, path, sizeof(path));
        if (stat(path, &st) < 0) ftp_reply(s, "550 %s: %s", path, strerror(errno));
        else ftp_reply(s, "250-Listing %s\r\n type=%s;size=%llu; %s\r\n250 End", path, S_ISDIR(st.st_mode) ? "dir" : "file",
                       (unsigned long long)st.st_size, path);
    } else if (!strcmp(line, "SIZE")) {
        ftp_path(s, arg, path, sizeof(path));
        if (stat(path, &st) < 0 || S_ISDIR(st.st_mode)) ftp_reply(s, "550 %s: no such file", path);
        else ftp_reply(s, "213 %llu", (unsigned long long)st.st_size);
    } else if (!strcmp(line, "MDTM")) {
        ftp_path(s, arg, path, sizeof(path));
        struct tm tm;
        if (stat(path, &st) < 0) ftp_reply(s, "550 %s: %s", path, strerror(errno));
        else {
            gmtime_r(&st.st_mtime, &tm);
            ftp_reply(s, "213 %04d%02d%02d%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                      tm.tm_min, tm.tm_sec);
        }
    } else if (!strcmp(line, "REST")) {
        s->rest = strtoull(arg, NULL, 10);
        ftp_reply(s, "350 Restarting at %llu", (unsigned long long)s->rest);
    } else if (!strcmp(line, "ALLO")) {
        s->allo = strtoull(arg, NULL, 10);
        ftp_reply(s, "200 OK");
    } else if (!strcmp(line, "RETR")) ftp_retr(s, arg);
    else if (!strcmp(line, "STOR")) ftp_stor(s, arg, 0);
    else if (!strcmp(line, "APPE")) ftp_stor(s, arg, 1);
    else if (!strcmp(line, "DELE")) {
        ftp_path(s, arg, path, sizeof(path));
        if (unlink(path) == 0) ftp_reply(s, "250 Deleted");
        else ftp_reply(s, "550 %s: %s", path, strerror(errno));
    } else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
        ftp_path(s, arg, path, sizeof(path));
        if (mkdir(path, 0777) == 0) ftp_reply(s, "257 \"%s\" made", path);
        else ftp_reply(s, "550 %s: %s", path, strerror(errno));
    } else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
        ftp_path(s, arg, path, sizeof(path));
        if (rmdir(path) == 0) ftp_reply(s, "250 Removed");
        else ftp_reply(s, "550 %s: %s", path, strerror(errno));
    } else if (!strcmp(line, "RNFR")) {
        ftp_path(s, arg, s->rename_from, sizeof(s->rename_from));
        if (lstat(s->rename_from, &st) == 0) ftp_reply(s, "350 Ready for RNTO");
        else {
            ftp_reply(s, "550 %s: %s", s->rename_from, strerror(errno));
            s->rename_from[0] = '\0';
        }
    } else if (!strcmp(line, "RNTO")) {
        ftp_path(s, arg, path, sizeof(path));
        if (!s->rename_from[0]) ftp_reply(s, "503 RNFR first");
        else if (rename(s->rename_from, path) == 0) ftp_reply(s, "250 Renamed");
        else ftp_reply(s, "550 %s: %s", path, strerror(errno));
        s->rename_from[0] = '\0';
    } else if (!strcmp(line, "SITE")) {
        unsigned mode;
        char name[1100];
        if (!strncasecmp(arg, "CHMOD ", 6) && sscanf(arg + 6, "%o %1099[^\r\n]", &mode, name) == 2) {
            ftp_path(s, name, path, sizeof(path));
            if (chmod(path, (mode_t)mode) == 0) ftp_reply(s, "200 Mode set");
            else ftp_reply(s, "550 %s: %s", path, strerror(errno));
        } else {
            ftp_reply(s, "502 Only SITE CHMOD");
        }
    } else ftp_reply(s, "502 %s isn't supported", line);
    return 0;
}

static void *ftp_session(void *arg) {
    ftp_t s = {0};
    s.ctrl = (int)(intptr_t)arg;
    s.pasv = -1;
    snprintf(s.cwd, sizeof(s.cwd), "/");
    s.buf = malloc(FTP_BUF);
    __atomic_add_fetch(&ftp_sessions, 1, __ATOMIC_RELAXED);
    if (s.buf) {
        int one = 1;
        setsockopt(s.ctrl, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ftp_reply(&s, "220 Prospero receiver %d FTP", RECEIVER_VERSION);
        char line[2200];
        size_t have = 0;
        for (;;) {
            ssize_t n = recv(s.ctrl, line + have, sizeof(line) - 1 - have, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            have += (size_t)n;
            line[have] = '\0';
            char *nl;
            int quit = 0;
            while (!quit && (nl = strchr(line, '\n'))) {
                char *end = nl;
                if (end > line && end[-1] == '\r') end--;
                *end = '\0';
                quit = ftp_cmd(&s, line) < 0;
                have -= (size_t)(nl + 1 - line);
                memmove(line, nl + 1, have + 1);
            }
            if (quit) break;
            if (have >= sizeof(line) - 1) have = 0;     /* a line too long: dropped */
        }
    }
    if (s.pasv >= 0) close(s.pasv);
    close(s.ctrl);
    free(s.buf);
    __atomic_sub_fetch(&ftp_sessions, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void *ftp_listener(void *arg) {
    int sock = (int)(intptr_t)arg;
    while (1) {
        int client = accept(sock, NULL, NULL);
        if (client < 0) {
            if (errno != EINTR) usleep(100000);
            continue;
        }
        pthread_t tid;
        if (pthread_create(&tid, NULL, ftp_session, (void *)(intptr_t)client) == 0) pthread_detach(tid);
        else close(client);
    }
    return NULL;
}

/* port 0: off. A port that's taken (prospero_ftpd.elf from an older sender
 * running already) is only logged: that server keeps serving. */
__attribute__((unused)) static void ftp_start(int port) {
    if (port <= 0) return;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return;
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);
    char line[200];
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(sock, 16) < 0) {
        snprintf(line, sizeof(line), "FTP: port %d is taken (another FTP server, e.g. prospero_ftpd.elf, serves it)", port);
        lan_log(line, "", errno);
        close(sock);
        return;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, ftp_listener, (void *)(intptr_t)sock) == 0) {
        pthread_detach(tid);
        snprintf(line, sizeof(line), "FTP: serving on port %d", port);
        lan_log(line, "", 0);
    } else {
        close(sock);
    }
}
