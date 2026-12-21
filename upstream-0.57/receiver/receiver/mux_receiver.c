/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The bonded LZ4 streamer's receiver: a PS5 payload listening on port 9030
 * for tools/pw_bonded.py (the sender's "Bonded LZ4 streamer"). Protocol in
 * pw_bonded.py's docstring. Every packet is answered with one byte: 1 when it
 * was carried out, 0 when it failed, so the sender stops instead of
 * reporting a game the console doesn't fully have.
 *
 * Build with the PS5 payload SDK (ps5-payload-dev/sdk), e.g.
 *     ${PS5_PAYLOAD_SDK}/bin/prospero-clang -O2 -o mux_receiver.elf mux_receiver.c -lpthread
 * and put mux_receiver.elf beside prospero-sender-sender.exe: the sender sends
 * it to the ELF loader when nothing answers on port 9030.
 *
 * The same packets also arrive over a USB host-to-host bridge cable
 * (Prolific PL27A1, or the USB 2.0 PL25A1) plugged into the PS5: see
 * usb_link.c. The cable is a byte stream, so a frame whose length is a
 * multiple of USB_PAD_UNIT is followed by one pad byte (a frame ending
 * exactly on a USB packet boundary would leave the read waiting for more).
 *
 * And over an AX88179 USB Ethernet adapter plugged into the PS5, at
 * 10.0.1.2: see ax_link.c. And over an RTL8157 5 GbE adapter, at 10.0.2.2:
 * see rtl_link.c (its chip bring-up, rtl8157/rtl8157_hw.c, comes from
 * Linux's r8152.c under GPL-2.0-only, so a receiver built with it is
 * distributed under the GPL v2 as a whole; `make RTL=0` leaves it out).
 *
 * OP_STATUS (a header with no path) is answered with 1, a u16 length and a
 * line of text: "receiver N; AX88179: ...; RTL8157: ...". OP_QUIT answers 1 and ends the
 * receiver, so a sender with a newer one can replace it. A receiver from
 * before RECEIVER_VERSION 2 knows neither and closes the connection.
 */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <poll.h>
#include "lane_park.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <stddef.h>
#include <time.h>
#include <sys/time.h>
#include <sys/resource.h>
#if defined(__FreeBSD__)
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#ifdef __FreeBSD__
#include <sys/param.h>
#include <sys/cpuset.h>
#endif

#define LISTEN_PORT 9030
#define SVC_PORT    9031   /* receiver 67: svc_port.c (delete, Get logs) */
#define FTP_PORT 2122      /* receiver 77: ftp_server.c (prospero_ftpd.elf's port) */
/* receiver 73: pieces up to 64 MB (the sender's piece_mb), one write each */
#define MAX_CHUNK_SIZE (64 * 1024 * 1024)
#define KEEP_BUFFER (12 * 1024 * 1024 + 65536)  /* 0.57: hold 12 MB pieces on 5G/10G lanes without map/unmap churn */
#define RCVBUF_SIZE    (8 * 1024 * 1024) 

#define OP_FILE_CHUNK 1
#define OP_MKDIR      2
#define OP_SYMLINK    3
#define OP_STATUS     4
#define OP_QUIT       5
/* receiver 61: many small whole files in one frame (pw_bonded's bundles):
 * after the header's path (the first file's), comp_size bytes, LZ4 like a
 * chunk's when is_compressed, raw_size of entries each
 * [u16 path_len][u32 size][path][data]. One answer for the lot. */
#define OP_BUNDLE     6
#define OP_READAT     7     /* receiver 87: a piece of a PS5 file back to the PC, over any link (path, file_offset, raw_size) */
#define OP_LAST       OP_READAT
#define RECEIVER_VERSION 91   /* pw_bonded.RECEIVER_VERSION */
#define USB_PAD_UNIT  512   /* a multiple of every USB bulk packet size */
/* Pieces for paths under this are unpacked and answered but not written:
 * the speed test measures a link without the console's storage (receiver 23) */
#define SINK_PREFIX   "/dev/null/"


/* Receiver 46: each lane is included three times (the end of this file),
 * its names renamed per copy: usb_link_start_1..3, ax_link_start_1..3, ... */
void usb_link_start_1(void), usb_link_start_2(void), usb_link_start_3(void), usb_link_start_4(void);   /* usb_link.c */
void ax_link_start_1(void), ax_link_start_2(void), ax_link_start_3(void), ax_link_start_4(void);      /* ax_link.c */
const char *ax_link_status_1(void), *ax_link_status_2(void), *ax_link_status_3(void), *ax_link_status_4(void);
void rl_link_start_1(void), rl_link_start_2(void), rl_link_start_3(void), rl_link_start_4(void);      /* rtl_link.c */
void ncm_link_start_1(void), ncm_link_start_2(void), ncm_link_start_3(void), ncm_link_start_4(void);   /* ncm_link.c */
const char *ncm_link_status_1(void), *ncm_link_status_2(void), *ncm_link_status_3(void), *ncm_link_status_4(void);
static void lb_status(char *out, size_t size);
struct conn;
static void svc_serve_lane(struct conn *c);                                         /* svc_port.c; receiver 90 */                                    /* lb_relay.c */
static void svc_start(int port);                                                  /* svc_port.c */
static void slip_start(void);                                                     /* slipstream.c (receiver 77) */
static void slip_status(char *out, size_t size);
static void ftp_start(int port);                                                  /* ftp_server.c (receiver 77) */
/* receiver 81: a pkg streamed into Sony's installer (pkg_stream.c) */
static int pkgs_put(const char *path, uint64_t off, const uint8_t *data, size_t len, uint64_t total);
static void pkgs_start(int port);
static void pkgs_status(char *out, size_t size);
#define STREAM_PREFIX  "/@stream/"
/* receiver 0.34: direct-to-app.pkg streaming via bonded USB lanes (playgo_fill.c) */
#define DSTREAM_PREFIX "/@dstream/"
int playgo_stream_write(const void *data, size_t len, uint64_t offset) __attribute__((weak));
int playgo_stream_write_path(const char *path, const void *data, size_t len, uint64_t offset) __attribute__((weak));   /* stream buffer v1 */
int playgo_flip_install_loc(const char *pkg_path, const char *target) __attribute__((weak));   /* iloc1 */
#define STREAM_PORT    9035          /* receiver 81: the installer reads http://127.0.0.1:9035/<id>.pkg */
static int stream_mb = 2048;         /* receiver.conf stream_mb (256-6144): MB of RAM for the pkg's pieces */
static void ghost_clear(void);                                                    /* ghost_guard.c (receiver 78) */
/* Receiver App 0.19: in a game title symlink() and readlink() are stubs that jump to address 0 (as link()
 * is, 0.13; the M.2 install's link crashed 0.18). The app's install helper payload (src/playgo_fill.c)
 * makes and reads links for it. Weak: a payload receiver has the real calls. */
int playgo_helper_symlink(const char *target, const char *path) __attribute__((weak));        /* 0 or an errno */
long playgo_helper_readlink(const char *path, char *out, size_t size) __attribute__((weak));  /* its length, or -errno */
static int rx_symlink(const char *target, const char *path) {
    if (!playgo_helper_symlink) return symlink(target, path);
    int error = playgo_helper_symlink(target, path);
    if (error) errno = error;
    return error ? -1 : 0;
}
static ssize_t rx_readlink(const char *path, char *out, size_t size) {
    if (!playgo_helper_readlink) return readlink(path, out, size);
    long n = playgo_helper_readlink(path, out, size);
    if (n < 0) errno = (int)-n;
    return n < 0 ? -1 : (ssize_t)n;
}
static void ghost_watch(int sock);
static void ghost_set_sock(int sock);
static void ghost_accept_failed(int error);
const char *rl_link_status_1(void), *rl_link_status_2(void), *rl_link_status_3(void), *rl_link_status_4(void);

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;           // 0x5053354D ("PS5M")
    uint8_t  opcode;          
    uint8_t  is_compressed;   // 1 = LZ4 compressed
    uint64_t file_offset;     
    uint64_t total_file_size; 
    uint32_t comp_size;       
    uint32_t raw_size;        
    uint16_t path_len;        
    uint16_t link_target_len; 
} packet_hdr_t;
#pragma pack(pop)

int lz4_decompress_block(const uint8_t *src, int src_len, uint8_t *dst, int dst_cap) {
    const uint8_t *ip = src;
    const uint8_t * const iend = src + src_len;
    uint8_t *op = dst;
    uint8_t * const oend = dst + dst_cap;

    while (ip < iend) {
        unsigned token = *ip++;
        unsigned lit_len = token >> 4;
        if (lit_len == 15) {
            unsigned s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                lit_len += s;
            } while (s == 255);
        }
        if (op + lit_len > oend || ip + lit_len > iend) return -1;
        memcpy(op, ip, lit_len);
        ip += lit_len;
        op += lit_len;

        if (ip >= iend) break;

        if (ip + 2 > iend) return -1;
        unsigned offset = ip[0] | (ip[1] << 8);
        ip += 2;
        if (offset == 0) return -1;

        uint8_t *match = op - offset;
        if (match < dst) return -1;

        unsigned match_len = token & 0x0F;
        if (match_len == 15) {
            unsigned s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                match_len += s;
            } while (s == 255);
        }
        match_len += 4;

        if (op + match_len > oend) return -1;
        if (offset < match_len) {
            while (match_len--) *op++ = *match++;
        } else {
            memcpy(op, match, match_len);
            op += match_len;
        }
    }
    return (int)(op - dst);
}

static int recv_all(int sock, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t remaining = len;
    while (remaining > 0) {
        ssize_t n = recv(sock, p, remaining, 0);
        if (n <= 0) return -1;
        p += n;
        remaining -= n;
    }
    return 0;
}

static void mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

/* The PS5's own Ethernet port, cabled straight to the PC (10.0.0.1): it
 * gets LAN_IP, as netprobe.elf gave it, so no payload is needed after a PS5
 * restart. Only when no interface has LAN_IP yet, and only a wired port
 * with no IPv4 address (never lo or wlan, never a port in use), checked
 * again every 30 s. Notes go to the AX88179 lane's log, which Get logs
 * fetches. */
#define LAN_IP   "10.0.0.2"
#define LAN_MASK "255.255.255.0"
/* receiver 58: the same port also answers on a link-local address, so a PC
 * port Windows left on 169.254.x.x (no 10.0.0.1 typed in) reaches the PS5
 * too, as the AX88179 (169.254.77.2) and RTL8157 (169.254.77.3) lanes do */
#define LAN_LL      "169.254.77.4"
#define LAN_LL_MASK "255.255.0.0"
#define LAN_LOG  "/data/prospero-sender/ax-link.log"

/* Every log line also goes to the PC, as it is written, to the sender's
 * live-log listener (TCP 9300, pw_quick.LiveLog): a console that powers
 * off and needs a factory reset afterwards (2026-10-22) loses its own
 * copy. The PC is the address the sender last connected from; nothing
 * waits for it, and lines are dropped while it isn't listening. */
#define LIVE_PORT 9300
static volatile in_addr_t live_peer;       /* network order; 0: none yet */
static int live_fd = -1;
static in_addr_t live_fd_peer;
static pthread_mutex_t live_lock = PTHREAD_MUTEX_INITIALIZER;

static void live_line(const char *text, size_t len) {
    pthread_mutex_lock(&live_lock);
    if (live_fd >= 0 && send(live_fd, text, len, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno != EAGAIN) {
        close(live_fd);
        live_fd = -1;
    }
    pthread_mutex_unlock(&live_lock);
}

static void lan_log(const char *line, const char *name, int err);
static void *wd_thread(void *arg);
static uint64_t mono_us(void);

/* (Re)connects to the PC: from the stats thread, every 5 s, never from a
 * thread that logs in a hurry. */
static void live_connect(void) {
    in_addr_t peer = live_peer;
    pthread_mutex_lock(&live_lock);
    int have = live_fd >= 0 && live_fd_peer == peer;
    pthread_mutex_unlock(&live_lock);
    if (!peer || have) return;
    /* receiver 43: a PC that doesn't answer is tried again after 30 s, not 5 */
    static uint64_t retry_at;
    if (mono_us() < retry_at) return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct timeval tv = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(LIVE_PORT);
    to.sin_addr.s_addr = peer;
    /* receiver 43: connect() waits at most 1 s. A blocking connect to a PC
     * that doesn't answer took 75 s (ETIMEDOUT), and the stats thread
     * (the 5-second lines, the temperatures) waited with it (2026-10-25) */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&to, sizeof(to));
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd pfd = {fd, POLLOUT, 0};
        int soerr = ETIMEDOUT;
        socklen_t sl = sizeof(soerr);
        if (poll(&pfd, 1, 1000) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0) rc = 0;
        else errno = soerr ? soerr : ETIMEDOUT;
    }
    if (rc == 0) fcntl(fd, F_SETFL, flags);
    if (rc < 0) {
        int err = errno;
        close(fd);
        retry_at = mono_us() + 30000000ull;
        static in_addr_t told;
        if (told != peer) {
            told = peer;
            char line[96];
            struct in_addr a = {peer};
            snprintf(line, sizeof(line), "live log: the PC at %s:%d doesn't answer (sender closed, or its firewall)",
                     inet_ntoa(a), LIVE_PORT);
            lan_log(line, "", err);
        }
        return;
    }
    static const char hello[] = "mux_receiver live log app=mux-receiver\n";
    send(fd, hello, sizeof(hello) - 1, MSG_NOSIGNAL);
    pthread_mutex_lock(&live_lock);
    if (live_fd >= 0) close(live_fd);
    live_fd = fd;
    live_fd_peer = peer;
    pthread_mutex_unlock(&live_lock);
}

static void lan_log(const char *line, const char *name, int err) {
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&now));
    char text[600];
    int n = snprintf(text, sizeof(text), "%s LAN port: %s %s", stamp, line, name);
    if (err && n >= 0 && n < (int)sizeof(text)) n += snprintf(text + n, sizeof(text) - n, " (errno %d)", err);
    if (n < 0) n = 0;
    if (n > (int)sizeof(text) - 2) n = (int)sizeof(text) - 2;
    text[n++] = '\n';
    text[n] = '\0';
    live_line(text, (size_t)n);
#ifdef __FreeBSD__
    FILE *f = fopen(LAN_LOG, "a");
#else
    FILE *f = fopen(getenv("MUX_LAN_LOG") ? getenv("MUX_LAN_LOG") : LAN_LOG, "a");   /* tests */
#endif
    if (!f) return;
    fputs(text, f);
    /* on disk before going on: a console that powers off mid-send
     * (2026-10-22) lost every line of its last minutes */
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

#if defined(SIOCAIFADDR) && !defined(MUX_NO_ADAPTER)
static int lan_has(struct ifaddrs *all, const char *name, in_addr_t want) {
    for (struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (name && strcmp(i->ifa_name, name)) continue;
        if (!want || ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == want) return 1;
    }
    return 0;
}

static int lan_add(const char *name, const char *ip, const char *netmask) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct ifaliasreq req;
    memset(&req, 0, sizeof(req));
    strncpy(req.ifra_name, name, IFNAMSIZ - 1);
    struct sockaddr_in *addr = (struct sockaddr_in *)&req.ifra_addr;
    struct sockaddr_in *mask = (struct sockaddr_in *)&req.ifra_mask;
    addr->sin_family = mask->sin_family = AF_INET;
    addr->sin_len = mask->sin_len = sizeof(struct sockaddr_in);
    inet_aton(ip, &addr->sin_addr);
    inet_aton(netmask, &mask->sin_addr);
    int rc = ioctl(s, SIOCAIFADDR, &req);
    int err = errno;
    close(s);
    errno = err;
    return rc;
}

/* receiver 58: the port with LAN_IP also gets LAN_LL (an alias), once */
static void lan_link_local(struct ifaddrs *all, in_addr_t want) {
    static int failed_logged;
    in_addr_t ll = inet_addr(LAN_LL);
    if (lan_has(all, NULL, ll)) return;
    for (struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr != want) continue;
        if (!strncmp(i->ifa_name, "lo", 2) || !strncmp(i->ifa_name, "wlan", 4)) return;
        if (lan_add(i->ifa_name, LAN_LL, LAN_LL_MASK) == 0) lan_log(LAN_LL " (link-local) given to", i->ifa_name, 0);
        else if (!failed_logged++) lan_log("could not give " LAN_LL " to", i->ifa_name, errno);
        return;
    }
}

/* 1 when LAN_IP is on some interface (now or after this call) */
static int lan_address(int *failed_logged) {
    struct ifaddrs *all = NULL;
    if (getifaddrs(&all) != 0) return 0;
    in_addr_t want = inet_addr(LAN_IP);
    int done = lan_has(all, NULL, want);
    if (done) lan_link_local(all, want);
    for (struct ifaddrs *i = all; i && !done; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK) continue;
        if (!strncmp(i->ifa_name, "lo", 2) || !strncmp(i->ifa_name, "wlan", 4) || lan_has(all, i->ifa_name, 0)) continue;
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) break;
        struct ifreq ifr;
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, i->ifa_name, IFNAMSIZ - 1);
        if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
            ifr.ifr_flags |= IFF_UP;
            ioctl(s, SIOCSIFFLAGS, &ifr);
        }
        struct ifaliasreq req;
        memset(&req, 0, sizeof(req));
        strncpy(req.ifra_name, i->ifa_name, IFNAMSIZ - 1);
        struct sockaddr_in *addr = (struct sockaddr_in *)&req.ifra_addr;
        struct sockaddr_in *mask = (struct sockaddr_in *)&req.ifra_mask;
        addr->sin_family = mask->sin_family = AF_INET;
        addr->sin_len = mask->sin_len = sizeof(struct sockaddr_in);
        inet_aton(LAN_IP, &addr->sin_addr);
        inet_aton(LAN_MASK, &mask->sin_addr);
        if (ioctl(s, SIOCAIFADDR, &req) == 0) {
            lan_log(LAN_IP " given to", i->ifa_name, 0);
            done = 1;
            if (lan_add(i->ifa_name, LAN_LL, LAN_LL_MASK) == 0)
                lan_log(LAN_LL " (link-local) given to", i->ifa_name, 0);
        } else if (!(*failed_logged)++) {
            lan_log("could not give " LAN_IP " to", i->ifa_name, errno);
        }
        close(s);
        break;   /* the first idle wired port only, as netprobe */
    }
    freeifaddrs(all);
    return done;
}

static void *lan_thread(void *arg) {
    (void)arg;
    int failed_logged = 0;
    while (1) {
        lan_address(&failed_logged);
        sleep(30);
    }
    return NULL;
}

static void lan_port_start(void) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, lan_thread, NULL) == 0) pthread_detach(tid);
}
#else
static void lan_port_start(void) {
    (void)lan_log;
}
#endif

/* Where the receiver's time goes, all connections together, logged every
 * 5 s while data comes in: the links together reach less than their sum,
 * and this says whether the PS5's CPU, the unpacking or the storage holds
 * them back. */
static uint64_t st_bytes_m2;   /* receiver 73: of st_bytes, what went to the M.2 (/mnt/ext1) */
static uint64_t st_bytes, st_pieces, st_write_us, st_lz4_us, st_opens, st_open_us, st_sink_bytes;
volatile uint64_t receiver_data_chunks;   /* 0.57: bumped on every file/bundle chunk for Payload ELF SMU auto-boost */
static uint64_t st_shared, st_turn_us;   /* receiver 68: pieces that found their file open already; waits for a turn on one */
static int st_active;

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t cpu_us(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return (uint64_t)(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000u +
           (uint64_t)(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
}

static int cpus_allowed;
static uint64_t cpu_mask;           /* the CPUs the receiver may use (the first 64) */
static __attribute__((unused)) size_t cpu_mask_size;        /* the mask size the kernel takes */
static int ax_cpu = -1;             /* the CPU the AX88179 lane's reader has to itself */

/* Pins the calling thread to mask; nothing when the masks are unknown.
 * v4.54's pairs: the stock port and the AX lane slow each other down
 * (169 of 197 MB/s) while every other pair adds up, so the AX reader gets
 * a CPU of its own and everything else the rest. */
#ifdef RECEIVER_DEBUG_CODES
extern void payload_debug_code(const char *msg);
#endif

static void pin_thread(uint64_t mask) {
#if defined(__FreeBSD__) && defined(CPU_LEVEL_WHICH) && !defined(RECEIVER_KEEP_CPUS)
    if (!mask || !cpu_mask_size) return;
    uint64_t words[16] = {mask};
    cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, cpu_mask_size, (cpuset_t *)words);
#else
    (void)mask;
#endif
}

static uint64_t ax_cpu_mask(void) { return ax_cpu >= 0 ? 1ull << ax_cpu : 0; }
static uint64_t start_set_mask;     /* receiver 48: the CPU set it started in (the ELF loader's), before any move */
static uint64_t start_which_mask;
static uint64_t other_cpus_mask(void) { return ax_cpu >= 0 ? cpu_mask & ~(1ull << ax_cpu) : 0; }

/* The receiver may run on every core its set allows (a payload can start
 * pinned to fewer); the counts go to the log either way. */
static void widen_cpus(void) {
#if defined(__FreeBSD__) && defined(CPU_LEVEL_WHICH)
    /* The PS5's kernel takes another mask size than the SDK's cpuset_t
     * (v4.49: ERANGE), so the sizes are tried in turn. */
    uint64_t now[16], set[16], root[16];
    size_t size = 0;
    for (size_t try = 8; try <= sizeof(now); try *= 2) {
        memset(now, 0, sizeof(now));
        if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, try, (cpuset_t *)now) == 0) {
            size = try;
            break;
        }
    }
    if (!size) {
        lan_log("receiver: CPU affinity unknown", "", errno);
        return;
    }
    memset(set, 0, sizeof(set));
    memset(root, 0, sizeof(root));
    cpuset_getaffinity(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, size, (cpuset_t *)set);
    cpuset_getaffinity(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, size, (cpuset_t *)root);
    start_set_mask = set[0];
    start_which_mask = now[0];
    int was = 0, in_set = 0, in_root = 0;
    for (size_t w = 0; w < size / 8; w++) {
        was += __builtin_popcountll(now[w]);
        in_set += __builtin_popcountll(set[w]);
        in_root += __builtin_popcountll(root[w]);
    }
    uint64_t was_mask = now[0];
    const char *how = "kept";
    int err = 0;
    /* Receiver 38: a payload starts in the ELF loader's CPU set (5 of the 16
     * threads, mask 0xea00 on FW 12.02), and a mask outside its set is
     * refused, so the receiver first moves into the machine's root set
     * (cpuset_setid; root runs it). Then it runs on the CPUs
     * /data/prospero-sender/receiver.conf names (cpus=0x..., or cpus=keep for
     * the old way), by default all but CPUs 0 and 1. */
    char conf_cpus[32] = "";
    {
        FILE *f = fopen("/data/prospero-sender/receiver.conf", "r");
        char conf_line[128];
        while (f && fgets(conf_line, sizeof(conf_line), f)) {
            char *key = conf_line;
            while (*key == ' ' || *key == '\t') key++;
            if (!strncmp(key, "cpus", 4)) {
                char *v = strchr(key, '=');
                if (v) {
                    v++;
                    while (*v == ' ') v++;
                    snprintf(conf_cpus, sizeof(conf_cpus), "%s", v);
                    conf_cpus[strcspn(conf_cpus, " \t\r\n")] = '\0';
                }
            }
        }
        if (f) fclose(f);
    }
    /* Receiver 40: off unless asked for (cpus=root, or a mask): receiver 39,
     * with the move on by default and the CPU survey below, powered the
     * PS5 off twice (2026-10-25) */
#if defined(RECEIVER_PAYLOAD) && !defined(RECEIVER_KEEP_CPUS)
    /* 0.56: default standalone payload to 0x1fff (the same 13 cores PPSA99999 uses) so it
     * isn't stuck on elfldr's 5-core set; receiver.conf "cpus = keep" restores the 5-core set. */
    int keep = !strcmp(conf_cpus, "keep");
    uint64_t want = !conf_cpus[0] ? 0x1fffULL
                  : !strcmp(conf_cpus, "root") ? root[0]
                  : keep ? 0 : strtoull(conf_cpus, NULL, 16);
#else
    int keep = !conf_cpus[0] || !strcmp(conf_cpus, "keep");
    uint64_t want = !strcmp(conf_cpus, "root") ? root[0] : keep ? 0 : strtoull(conf_cpus, NULL, 16);
#endif
    if (!keep && in_root > in_set) {
        cpusetid_t set_id = -1, root_id = -1;
        char line[200];
        cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &set_id);
        cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root_id);
        int moved = root_id >= 0 && cpuset_setid(CPU_WHICH_PID, -1, root_id) == 0;
        int move_err = moved ? 0 : errno;
        uint64_t wide[16];
        memset(wide, 0, sizeof(wide));
        wide[0] = want & root[0];
        int pinned = moved && wide[0] && cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, size,
                                                            (cpuset_t *)wide) == 0;
        snprintf(line, sizeof(line), "receiver: CPU set %d -> root set %d: %s; then mask 0x%llx:", (int)set_id,
                 (int)root_id, moved ? "moved" : "refused", (unsigned long long)wide[0]);
        lan_log(line, pinned ? "set" : moved ? "refused" : "not tried", moved ? (pinned ? 0 : errno) : move_err);
        if (pinned) {
            memcpy(set, root, sizeof(set));
            in_set = in_root;
            how = "moved to the root set";
        }
    }
    if (strcmp(how, "kept")) {
        /* done above */
    } else if (in_root > was && cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, size, (cpuset_t *)root) == 0) {
        how = "widened to the root set";
    } else if (in_set > was) {
        if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, size, (cpuset_t *)set) == 0) {
            how = "widened to its set";
        } else {
            how = "could not widen";
            err = errno;
        }
    }
    memset(now, 0, sizeof(now));
    cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, size, (cpuset_t *)now);
    for (size_t w = 0; w < size / 8; w++) cpus_allowed += __builtin_popcountll(now[w]);
    cpu_mask = now[0];
    cpu_mask_size = size;
    /* v4.55 gave the AX reader a CPU of its own: the stock port + AX pair
     * went from 169 to 182 MB/s, but the AX lane alone fell from 107 to 85
     * on 2 connections and all links together didn't gain, so it's off
     * (AX_OWN_CPU builds it back in). */
#ifdef AX_OWN_CPU
    if (__builtin_popcountll(cpu_mask) >= 3) ax_cpu = 63 - __builtin_clzll(cpu_mask);
#endif
    char line[200];
    snprintf(line, sizeof(line),
             "receiver: on %d CPUs, mask 0x%llx (was %d, 0x%llx; its set %d, 0x%llx; the machine %d, 0x%llx; %zu-byte masks):",
             cpus_allowed, (unsigned long long)now[0], was, (unsigned long long)was_mask, in_set,
             (unsigned long long)set[0], in_root, (unsigned long long)root[0], size);
    lan_log(line, how, err);
    if (ax_cpu >= 0) {
        snprintf(line, sizeof(line), "receiver: the AX88179 lane's reader gets CPU %d to itself; the rest share 0x%llx",
                 ax_cpu, (unsigned long long)other_cpus_mask());
        lan_log(line, "", 0);
    }
#endif
}

/* 0.57: live conditional CPU affinity for Payload ELF — 0xffff (16 CPUs) on Home Screen,
 * 0xea00 (5 OS CPUs only) while a game is running so games never stutter or crash. */
void receiver_set_game_friendly_cpus(int game_running) {
#if defined(__FreeBSD__) && defined(CPU_LEVEL_WHICH) && defined(RECEIVER_PAYLOAD) && !defined(RECEIVER_KEEP_CPUS)
    if (!cpu_mask_size) return;
    uint64_t m[16];
    memset(m, 0, sizeof(m));
    m[0] = game_running ? 0xea00ULL : 0xffffULL;
    if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, cpu_mask_size, (cpuset_t *)m) == 0) {
        cpu_mask = m[0];
        cpus_allowed = __builtin_popcountll(m[0]);
    }
#else
    (void)game_running;
#endif
}

/* The console's CPU and SoC temperatures (the SDK's hwinfo sample), in
 * whole degrees C; -1 when unknown. */
#if defined(__FreeBSD__)
int sceKernelGetCpuTemperature(int *);
int sceKernelGetSocSensorTemperature(int, int *);
static void temperatures(int *cpu, int *soc) {
    *cpu = *soc = -1;
    int t = 0;
    if (sceKernelGetCpuTemperature(&t) == 0) *cpu = t;
    if (sceKernelGetSocSensorTemperature(0, &t) == 0) *soc = t;
}
#else
static void temperatures(int *cpu, int *soc) { *cpu = *soc = -1; }
#endif

/* What the receiver holds and what the kernel has tied up, to see a leak
 * build over a short run: a long AX88179 send powers the console off
 * (2026-10-22) and nothing in the transfer looked wrong before it. -1:
 * unknown. */
static long sysctl_long(const char *name) {
#if defined(__FreeBSD__)
    u_int v32 = 0;
    u_long v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname(name, &v, &len, NULL, 0) == 0) return len == sizeof(v32) ? (long)(u_int)v : (long)v;
#else
    (void)name;
#endif
    return -1;
}

#if defined(__FreeBSD__)
int sceKernelAvailableFlexibleMemorySize(size_t *size);
size_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t align, off_t *phys, size_t *size);
#endif

/* "N MB", or "unavailable" when the console won't say */
static const char *mb(char *buf, size_t size, long long bytes) {
    if (bytes < 0) snprintf(buf, size, "unavailable");
    else snprintf(buf, size, "%lld MB", bytes >> 20);
    return buf;
}

/* The first of names the kernel answers, as a count (-1: none does). */
static long sysctl_first(const char *const *names, const char **which) {
    for (; *names; names++) {
        long v = sysctl_long(*names);
        if (v >= 0) {
            if (which) *which = *names;
            return v;
        }
    }
    return -1;
}

static void resources(char *out, size_t size) {
    long long rss = -1, peak = -1, flex = -1, direct = -1;
#if defined(__FreeBSD__)
    /* kinfo_proc is a different size on the PS5: read ki_rssize only when
     * the kernel's struct is at least as big as ours */
    static char kp_buf[4096];
    size_t len = sizeof(kp_buf);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    static int kp_logged;
    if (sysctl(mib, 4, kp_buf, &len, NULL, 0) == 0 && len >= sizeof(struct kinfo_proc))
        rss = (long long)((struct kinfo_proc *)kp_buf)->ki_rssize * getpagesize();
    else if (!kp_logged) {
        kp_logged = 1;
        int err = errno;
        char why[96];
        snprintf(why, sizeof(why), "memory: process info gives %zu bytes, ours is %zu;", len, sizeof(struct kinfo_proc));
        lan_log(why, "receiver size unknown", err);
    }
    size_t avail = 0;
    if (sceKernelAvailableFlexibleMemorySize(&avail) == 0) flex = (long long)avail;
    off_t phys = 0;
    size_t total = sceKernelGetDirectMemorySize(), largest = 0;
    if (total && sceKernelAvailableDirectMemorySize(0, (off_t)total, 0, &phys, &largest) == 0) direct = (long long)largest;
#endif
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) peak = (long long)ru.ru_maxrss * 1024;
    int fds = 0;
    for (int fd = 0; fd < 4096; fd++)
        if (fcntl(fd, F_GETFD) != -1) fds++;
    long page = getpagesize();
    static const char *const wired_names[] = {"vm.stats.vm.v_wire_count", "vm.v_wire_count", NULL};
    static const char *const free_names[] = {"vm.stats.vm.v_free_count", "vm.v_free_count", NULL};
    static const char *const mbuf_names[] = {"kern.ipc.nmbclusters", NULL};
    long wired = sysctl_first(wired_names, NULL), free_pages = sysctl_first(free_names, NULL);
    long sockets = sysctl_long("kern.ipc.numopensockets"), clusters = sysctl_first(mbuf_names, NULL);
    char a[24], b[24], c[24], d[24], e[24], f[24], g[24];
    snprintf(g, sizeof(g), sockets < 0 ? "unavailable" : "%ld", sockets);
    snprintf(out, size, "memory: receiver %s (peak %s), %d open files; kernel wired %s, free %s; %s sockets; "
             "flexible memory free %s, direct memory largest free %s; mbuf cluster limit %s",
             mb(a, sizeof(a), rss), mb(b, sizeof(b), peak), fds,
             mb(c, sizeof(c), wired < 0 ? -1 : (long long)wired * page),
             mb(d, sizeof(d), free_pages < 0 ? -1 : (long long)free_pages * page), g,
             mb(e, sizeof(e), flex), mb(f, sizeof(f), direct),
             clusters < 0 ? "unavailable" : (snprintf(a, sizeof(a), "%ld", clusters), a));
}

/* receiver 70: what the receiver's threads (mostly writers: 8 a connection)
 * wait on in the kernel now, from its own kern.proc.pid.<pid> with threads:
 * their wait message
 * (wmesg) or the lock they block on, counted. "wdrain" / "flswai" / "bwait"
 * would be the buffer cache's write throttle, a vnode lock name the file's
 * lock, "biord"/"biowr" the disk itself. Fields up to ki_comm only: the
 * PS5's kinfo_proc is 1096 bytes (the SDK's 1088), walked by ki_structsize. */
static int writer_waits(char *out, size_t size) {
    int len = 0;
#ifdef __FreeBSD__
    /* receiver 71: the PS5 answers kern.proc.pid with "no such process" for
     * payloads (receiver 70 logged nothing on 2026-10-29), so after the
     * first refusal kern.proc.all (every thread of every process) is read
     * and only this process's threads are counted. A refusal of both is
     * logged once. */
    static int use_all = 0, said = 0;
    pid_t me = getpid();
    char *buf = NULL;
    size_t n = 0;
    for (int tries = 0; tries < 2 && !buf; tries++) {
        /* receiver 72: kern.proc.all is a 3-name sysctl (71 passed 4: ENOTDIR) */
        int mib[4] = {CTL_KERN, KERN_PROC, use_all ? KERN_PROC_ALL : KERN_PROC_PID | KERN_PROC_INC_THREAD,
                      use_all ? 0 : me};
        unsigned names = use_all ? 3 : 4;
        n = 0;
        if (sysctl(mib, names, NULL, &n, NULL, 0) == 0 && n) {
            n += n / 4 + 65536;
            buf = malloc(n);
            if (buf && sysctl(mib, names, buf, &n, NULL, 0) == 0) break;
            free(buf);
            buf = NULL;
        }
        if (!said || !use_all) {
            char line[160];
            snprintf(line, sizeof(line), "threads: kern.proc.%s refused (errno %d)%s", use_all ? "all" : "pid",
                     errno, use_all ? "; no thread counts this run" : "; trying kern.proc.all");
            lan_log(line, "", 0);
            said = use_all;
        }
        if (use_all) return 0;
        use_all = 1;
    }
    if (!buf) return 0;
    struct { char name[24]; int count; } seen[16];
    int kinds = 0, writers = 0, running = 0;
    for (size_t at = 0; at + sizeof(int) <= n;) {
        struct kinfo_proc *k = (struct kinfo_proc *)(buf + at);
        int one = k->ki_structsize;
        if (one <= 0 || at + (size_t)one > n || (size_t)one < offsetof(struct kinfo_proc, ki_comm)) break;
        at += (size_t)one;
        if (k->ki_pid != me) continue;
        writers++;
        char what[24];
        if (k->ki_kiflag & KI_LOCKBLOCK)
            snprintf(what, sizeof(what), "lock %.*s", (int)strnlen(k->ki_lockname, sizeof(k->ki_lockname)), k->ki_lockname);
        else if (k->ki_wmesg[0])
            snprintf(what, sizeof(what), "%.*s", (int)strnlen(k->ki_wmesg, sizeof(k->ki_wmesg)), k->ki_wmesg);
        else {
            running++;
            continue;
        }
        int i = 0;
        while (i < kinds && strcmp(seen[i].name, what)) i++;
        if (i == kinds && kinds < 16) {
            snprintf(seen[kinds].name, sizeof(seen[kinds].name), "%s", what);
            seen[kinds++].count = 0;
        }
        if (i < kinds) seen[i].count++;
    }
    free(buf);
    if (!writers) return 0;
    len = snprintf(out, size, "threads now: %d running", running);
    for (int i = 0; i < kinds && len > 0 && (size_t)len < size; i++)
        len += snprintf(out + len, size - len, ", %d %s", seen[i].count, seen[i].name);
    if (len > 0 && (size_t)len < size)
        len += snprintf(out + len, size - len, " (of %d; uwait/ucond = idle or waiting in the receiver itself)", writers);
#else
    (void)out;
    (void)size;
#endif
    return len;
}

static void *stats_thread(void *arg) {
    (void)arg;
    uint64_t last_t = mono_us(), last_cpu = cpu_us(), last_bytes = 0, last_pieces = 0, last_w = 0, last_z = 0;
    uint64_t last_o = 0, last_ou = 0, last_sunk = 0, last_tu = 0, last_sh = 0, last_m2 = 0;
    unsigned idle = 0;
    while (1) {
        sleep(5);
        live_connect();
        int cpu_c, soc_c;
        temperatures(&cpu_c, &soc_c);
        uint64_t t = mono_us(), cpu = cpu_us();
        uint64_t bytes = __atomic_load_n(&st_bytes, __ATOMIC_RELAXED) + __atomic_load_n(&st_sink_bytes, __ATOMIC_RELAXED);
        uint64_t sunk = __atomic_load_n(&st_sink_bytes, __ATOMIC_RELAXED);
        uint64_t pieces = __atomic_load_n(&st_pieces, __ATOMIC_RELAXED);
        uint64_t w = __atomic_load_n(&st_write_us, __ATOMIC_RELAXED);
        uint64_t z = __atomic_load_n(&st_lz4_us, __ATOMIC_RELAXED);
        uint64_t o = __atomic_load_n(&st_opens, __ATOMIC_RELAXED);
        uint64_t ou = __atomic_load_n(&st_open_us, __ATOMIC_RELAXED);
        uint64_t tu = __atomic_load_n(&st_turn_us, __ATOMIC_RELAXED);
        uint64_t sh = __atomic_load_n(&st_shared, __ATOMIC_RELAXED);
        double secs = (double)(t - last_t) / 1e6;
        if (bytes != last_bytes && secs > 0) {
            char line[480];
            /* receiver 68: "of them into a file open already" (shared, no open)
             * and "waiting turns" (writers queued on a file, part of writing) */
            snprintf(line, sizeof(line),
                     "%.1f MB/s written in %llu pieces (%llu of them into a file open already), %llu new files (%.1f ms each to open); "
                     "CPU %.2f cores (of %d); writing %.2f (waiting turns %.2f), unpacking %.2f "
                     "(connection-seconds per second); %d connections; CPU %d C, SoC %d C",
                     (double)(bytes - last_bytes) / 1048576.0 / secs, (unsigned long long)(pieces - last_pieces),
                     (unsigned long long)(sh - last_sh),
                     (unsigned long long)(o - last_o), o > last_o ? (double)(ou - last_ou) / 1000.0 / (double)(o - last_o) : 0.0,
                     (double)(cpu - last_cpu) / 1e6 / secs, cpus_allowed,
                     (double)(w - last_w) / 1e6 / secs, (double)(tu - last_tu) / 1e6 / secs, (double)(z - last_z) / 1e6 / secs,
                     __atomic_load_n(&st_active, __ATOMIC_RELAXED), cpu_c, soc_c);
            lan_log(line, "", 0);
            /* receiver 73: each drive's share */
            uint64_t m2 = __atomic_load_n(&st_bytes_m2, __ATOMIC_RELAXED);
            double m2_rate = (double)(m2 - last_m2) / 1048576.0 / secs;
            double all_rate = (double)(bytes - last_bytes - (sunk - last_sunk)) / 1048576.0 / secs;
            snprintf(line, sizeof(line), "drives: M.2 %.1f MB/s, internal %.1f MB/s", m2_rate,
                     all_rate > m2_rate ? all_rate - m2_rate : 0.0);
            lan_log(line, "", 0);
            if (sunk != last_sunk) {
                snprintf(line, sizeof(line), "%.1f MB/s of that taken in without writing (the speed test's link test)",
                         (double)(sunk - last_sunk) / 1048576.0 / secs);
                lan_log(line, "", 0);
            }
            char more[200];
            resources(more, sizeof(more));
            lan_log(more, "", 0);
            char waits[600];
            if (writer_waits(waits, sizeof(waits)) > 0) lan_log(waits, "", 0);
            idle = 0;
        } else if (++idle % 12 == 1) {
            /* between sends too, once a minute: what a game or the
             * console does to them shows here as well */
            char line[96];
            snprintf(line, sizeof(line), "temperatures: CPU %d C, SoC %d C", cpu_c, soc_c);
            lan_log(line, "", 0);
            char more[200];
            resources(more, sizeof(more));
            lan_log(more, "", 0);
        }
        last_t = t;
        last_cpu = cpu;
        last_bytes = bytes;
        last_m2 = __atomic_load_n(&st_bytes_m2, __ATOMIC_RELAXED);
        last_pieces = pieces;
        last_w = w;
        last_o = o;
        last_ou = ou;
        last_tu = tu;
        last_sh = sh;
        last_z = z;
        last_sunk = sunk;
    }
    return NULL;
}

/* Receiver 47: the CPU survey, once, one CPU at a time (the user's plan,
 * 2026-10-26). Receiver 39's survey asked about every process every 20 s
 * and the PS5 powered off twice with it on; this one looks once, at the
 * CPUs the receiver isn't on (the machine's root set less its own set:
 * 11 of the 16 with the ELF loader's 0xea00), and writes each step to
 * /data/prospero-sender/cpu-survey.log and syncs it before the next, so a
 * crash shows which CPU and which step it was in. For each CPU:
 *   1. which processes may run there (their CPU masks), by name;
 *   2. a test thread run there for 2 s (a payload is likely refused a CPU
 *      outside its set: that's recorded, not forced).
 * It waits SURVEY_WAIT s first (survey_wait= in receiver.conf), time to
 * start a game or an emulator; survey=once is cleared from receiver.conf
 * when it starts, so it runs one time. */
#define SURVEY_LOG "/data/prospero-sender/cpu-survey.log"
#define SURVEY_CONF "/data/prospero-sender/receiver.conf"
#define SURVEY_MAX 768
static int survey_fd = -1;
static int survey_wait_s = 60;

static void survey_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void survey_say(const char *fmt, ...) {
    char text[1024];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int n = snprintf(text, sizeof(text), "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list args;
    va_start(args, fmt);
    n += vsnprintf(text + n, sizeof(text) - (size_t)n - 2, fmt, args);
    va_end(args);
    if (n > (int)sizeof(text) - 2) n = (int)sizeof(text) - 2;
    text[n++] = '\n';
    if (survey_fd >= 0) {
        if (write(survey_fd, text, (size_t)n) < 0) { /* nothing to do */ }
        fsync(survey_fd);         /* on the drive before the next step */
    }
}

static void *cpu_survey_thread(void *arg) {
    (void)arg;
    survey_fd = open(SURVEY_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (survey_fd < 0) {
        lan_log("receiver: CPU survey: can't open " SURVEY_LOG, "", errno);
        return NULL;
    }
    survey_say("receiver %d: CPU survey, once, one CPU at a time; starting in %d s (start a game or an "
               "emulator now)", RECEIVER_VERSION, survey_wait_s);
    sleep((unsigned)survey_wait_s);
#if defined(__FreeBSD__) && defined(CPU_LEVEL_WHICH)
    size_t size = cpu_mask_size ? cpu_mask_size : 16;
    uint64_t own[16] = {0}, set[16] = {0}, root[16] = {0}, thread_was[16] = {0};
    cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, size, (cpuset_t *)own);
    cpuset_getaffinity(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, size, (cpuset_t *)set);
    cpuset_getaffinity(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, size, (cpuset_t *)root);
    cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, size, (cpuset_t *)thread_was);
    /* receiver 48: the CPUs outside the set the receiver STARTED in (the ELF
     * loader's), not its set now: with cpus=root it has moved to the root set
     * already, and 47 then found nothing to survey (2026-10-26 05:19) */
    uint64_t started = start_set_mask ? start_set_mask : set[0];
    /* receiver 49: every CPU, the started-in ones last (48 showed a game on
     * all 11 outside them; these 5 complete its mask) */
    uint64_t others = root[0];
    survey_say("the receiver: mask 0x%llx (%d CPUs), its CPU set 0x%llx, started in 0x%llx (mask 0x%llx); the "
               "machine 0x%llx (%d CPUs); to survey: 0x%llx (%d CPUs)", (unsigned long long)own[0],
               __builtin_popcountll(own[0]), (unsigned long long)set[0], (unsigned long long)started,
               (unsigned long long)start_which_mask, (unsigned long long)root[0], __builtin_popcountll(root[0]),
               (unsigned long long)others, __builtin_popcountll(others));

    /* the process list, once */
    survey_say("step 0: listing the processes (one kern.proc sysctl)");
    static struct { int pid, ppid; char comm[COMMLEN + 1]; } procs[SURVEY_MAX];
    int nprocs = 0;
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC};
    size_t len = 0;
    char *p = NULL;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) == 0) {
        len += len / 4 + 4096;
        p = malloc(len);
        if (p && sysctl(mib, 3, p, &len, NULL, 0) != 0) len = 0;
    } else {
        len = 0;
    }
    for (size_t at = 0; p && at + sizeof(int) <= len && nprocs < SURVEY_MAX;) {
        struct kinfo_proc *k = (struct kinfo_proc *)(p + at);
        int ksize = k->ki_structsize;
        if (ksize <= 0 || at + (size_t)ksize > len) break;
        at += (size_t)ksize;
        if ((size_t)ksize < offsetof(struct kinfo_proc, ki_comm) + COMMLEN) continue;
        procs[nprocs].pid = k->ki_pid;
        procs[nprocs].ppid = k->ki_ppid;
        snprintf(procs[nprocs].comm, sizeof(procs[nprocs].comm), "%.*s", (int)strnlen(k->ki_comm, COMMLEN),
                 k->ki_comm);
        nprocs++;
    }
    free(p);
    survey_say("step 0 done: %d processes%s", nprocs, nprocs ? "" : " (the list failed)");

    for (int pass = 0; pass < 2; pass++)
    for (int cpu = 0; cpu < 64; cpu++) {
        if (!(others & (1ull << cpu))) continue;
        if (!!(started & (1ull << cpu)) != pass) continue;     /* outside the started-in set first */
        /* 1: who may run on this CPU */
        survey_say("CPU %d, step 1: which processes may run here", cpu);
        char names[900] = "";
        size_t used = 0;
        int allowed = 0, asked = 0;
        for (int i = 0; i < nprocs; i++) {
            uint64_t which[16] = {0};
            if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, procs[i].pid, size, (cpuset_t *)which) != 0)
                continue;       /* gone, or not ours to ask */
            asked++;
            if (!(which[0] & (1ull << cpu))) continue;
            allowed++;
            if (used < sizeof(names) - 40)
                used += (size_t)snprintf(names + used, sizeof(names) - used, "%s%s[%d]", used ? ", " : "",
                                         procs[i].comm, procs[i].pid);
        }
        survey_say("CPU %d, step 1 done: %d of %d processes may run here: %s", cpu, allowed, asked,
                   allowed ? names : "none");
        /* 2: a test thread there */
        survey_say("CPU %d, step 2: running a test thread here for 2 s", cpu);
        uint64_t one[16] = {0};
        one[cpu / 64] = 1ull << (cpu % 64);
        if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, size, (cpuset_t *)one) != 0) {
            survey_say("CPU %d, step 2 done: refused (errno %d): the PS5 doesn't let a payload pin a thread to "
                       "one CPU (its whole mask still includes it)", cpu, errno);
        } else {
            struct timeval t0, t1;
            gettimeofday(&t0, NULL);
            volatile uint64_t spin = 0;
            do {
                for (int k = 0; k < 100000; k++) spin += (uint64_t)k * 2654435761u;
                gettimeofday(&t1, NULL);
            } while ((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_usec - t0.tv_usec) < 2000000);
            survey_say("CPU %d, step 2 done: ran 2 s here", cpu);
            cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, size, (cpuset_t *)thread_was);
        }
        survey_say("CPU %d: finished", cpu);
        sleep(2);
    }
    survey_say("CPU survey finished");
#else
    survey_say("CPU survey: not in this build (the PS5's CPU sets only)");
#endif
    close(survey_fd);
    survey_fd = -1;
    return NULL;
}

/* survey=1 or survey=once in receiver.conf (survey_wait=N: seconds before
 * it starts). "once" is taken out of the file as the survey starts. */
static int survey_wanted(void) {
    FILE *f = fopen(SURVEY_CONF, "r");
    char line[128], kept[2048] = "";
    size_t kept_len = 0;
    int on = 0, once = 0;
    while (f && fgets(line, sizeof(line), f)) {
        char *v = strchr(line, '=');
        if (!strncmp(line, "survey_wait", 11) && v) {
            int wait = atoi(v + 1);
            if (wait >= 0 && wait <= 600) survey_wait_s = wait;
        } else if (!strncmp(line, "survey", 6) && v) {
            v++;
            while (*v == ' ') v++;
            if (!strncmp(v, "once", 4)) { on = once = 1; continue; }
            if (atoi(v) == 1) on = 1;
        }
        size_t n = strlen(line);
        if (kept_len + n < sizeof(kept)) {
            memcpy(kept + kept_len, line, n);
            kept_len += n;
        }
    }
    if (f) fclose(f);
    if (once) {
        FILE *w = fopen(SURVEY_CONF, "w");
        if (w) {
            fwrite(kept, 1, kept_len, w);
            fclose(w);
        }
    }
    return on;
}

static void stats_start(void) {
    widen_cpus();
    pthread_t tid;
    if (pthread_create(&tid, NULL, stats_thread, NULL) == 0) pthread_detach(tid);
    if (pthread_create(&tid, NULL, wd_thread, NULL) == 0) pthread_detach(tid);
    /* receiver 47: only with survey=1 (or survey=once) in receiver.conf; once, one CPU at a time */
    if (!survey_wanted()) return;
    if (pthread_create(&tid, NULL, cpu_survey_thread, NULL) == 0) {
        pthread_detach(tid);
        lan_log("receiver: CPU survey, once, one CPU at a time, going to " SURVEY_LOG, "", 0);
    } else {
        lan_log("receiver: CPU survey thread not started", "", errno);
    }
}

/* Each writer keeps the last file it wrote open. A whole small file (one
 * piece) gets a descriptor of the writer's own, as before.
 *
 * receiver 68: a piece of a bigger file uses one descriptor shared by every
 * writer on that file (shared_file_t, counted: the last writer to move on
 * closes it, so no descriptor is closed under another writer's pwrite()).
 * 2026-10-29: with four links (20-27 connections, 4 writers each) a dozen
 * writers opened the same 8 GB file at once, each open waiting 3-5 s on the
 * file's lock behind the others' writes; 1000 MB/s fell to 50-100. Now the
 * file is opened (and sized) once, and at most FILE_WRITERS writers write
 * into it at a time: the rest wait their turn here, not in the kernel. */
#define FILE_WRITERS 1   /* receiver 72 (was 4): one writer in a file at a time. 2026-10-30 PS5 run
                           on the RTL8157 alone: 543 MB/s with ~3 writers on separate files, 220-290
                           with 20-30 queued in one file (each write ~15x slower). Sender 6.03 sends
                           a large file on one connection, front to back. */
/* the frame pump's (see "The frame pump" below) */
#define PUMP_WRITERS 4
/* receiver 59: the USB bridge cable is one connection, so it had 4 writers
 * where a 4-connection Ethernet lane has 16; at about 45 MB/s a writer on
 * the M.2 that capped the cable near 180 MB/s with the PS5 waiting on it
 * 85% of the time (2026-10-26). It gets 8 now (pw_bonded.USB_THREADS 16). */
#define PUMP_WRITERS_USB 8
#define PUMP_WRITERS_MAX 8
#define PUMP_QUEUE   8            /* frames read ahead of the writers, at most */
typedef struct shared_file {
    char path[1024];
    int fd;
    int refs;                 /* writers holding it */
    int writing;              /* writers in pwrite() on it now */
    int opening;              /* the first writer is still opening it */
    int error;                /* that open failed (errno) */
    uint64_t next_off;        /* receiver 70: where the last write ended (in_order_ms) */
    pthread_cond_t cond;
    struct shared_file *next;
} shared_file_t;
static pthread_mutex_t sf_lock = PTHREAD_MUTEX_INITIALIZER;
static shared_file_t *sf_head;
static int file_writers = FILE_WRITERS;    /* file_writers= in receiver.conf (1-16) */
/* receiver 69: settings taken mid-send (receiver_conf below) */
static int conn_writers = PUMP_WRITERS;     /* writers per connection (1-8) */
static int usb_writers = PUMP_WRITERS_USB;          /* writers on the USB cable's stream (1-8) */
static int pump_queue = PUMP_QUEUE;         /* frames read ahead of a connection's writers (1-32) */
/* receiver app 0.49: one limit on the frames every connection holds together (read ahead, and the one each
 * writer has in hand). Before, only pump_queue limited them, per connection: 8 read ahead plus one per writer,
 * about 11 MB each for a pkg stream. On 2026-11-28 three lanes with about 25 connections each held some 10 GB
 * that way while Sony set up a 220 GB install (11-14 s), the stream then had no 13 MB for its CRC values, and
 * the install failed three times. A connection that holds nothing always gets its one frame; frames under
 * 64 KB (status and the like) never wait. receiver.conf: pump_held_mb (64-8192; 1024). */
static int pump_held_mb = 1024;
static pthread_mutex_t pump_held_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pump_held_room = PTHREAD_COND_INITIALIZER;
static uint64_t pump_held_bytes, pump_held_peak, pump_held_waits;
/* receiver app 0.56: frames are used again. Every frame was a malloc() and a free(), and in the app a block of
 * 256 KB or more is direct memory mapped for it and unmapped after (app_memory.cpp: two system calls each way,
 * and every core of the process told to forget the mapping): one map and one unmap for each 8-12 MB piece, about
 * 100 of each a second at 1000 MB/s, some 21000 of each for a 210 GB pkg. Now a frame of 1 MB or more goes back
 * into a pool, at most pump_pool_mb of them in all (receiver.conf, 0-2048; 256 in the app; 0: no pool, as before), and the
 * next frame that fits takes it. What the pool holds is beside pump_held_mb, not in it, and is given back when
 * no frame has been asked for in PUMP_POOL_IDLE_MS (the send is over). */
#ifdef RECEIVER_APP_VIZ
static int pump_pool_mb = 256;
#else
static int pump_pool_mb = 0;            /* the payload receiver has some 600 MB in all: no pool unless receiver.conf asks */
#endif
static void pump_pool_trim(void);
#define PUMP_POOL_MIN (1u << 20)        /* smaller frames (bundles' ends, status) stay malloc()'s own */
#define PUMP_POOL_GRAIN (256u << 10)    /* a frame's block is whole grains, so pieces of one size share blocks */
#define PUMP_POOL_IDLE_MS 5000
static int share_fd = 1;                            /* 1: one descriptor per big file (68); 0: each writer its own (67) */
/* receiver 80: a connection's frames for an external drive (/mnt/..., the
 * M.2) get writers of their own, apart from those for the internal drive.
 * 2026-10-31 00:53: while a game's prefix files were being made on the
 * internal drive (opens ~50 ms each) the M.2 fell to 139 MB/s for a moment:
 * a connection's writers took frames in order, so M.2 pieces behind prefix
 * files waited for those opens. 0 = one set of writers for both (79). */
static int drive_writers = 1;
static int drive_writers_said;
static int write_kb = 0;                            /* each pwrite at most this many KB (0: the whole piece) */
static int presize = 1;                             /* 1: a big file is sized on open; 0: only cut when longer */
/* receiver 73: 1: a new big file's whole size is reserved on open
 * (posix_fallocate), so its writes don't find space as they go. 2026-10-30:
 * the M.2 took ~610 MB/s overwriting files and ~455 into new ones. */
static int prealloc = 0;
static int prealloc_said;
/* receiver 75: 1: a new big file's blocks are reserved on open with the
 * ffs_allocblocks ioctl Sony's PS4 installer uses (flatz's public write-up,
 * found by Muse). 2026-10-30 m2_bench on the PS5: 1 GB reserved in 27-29 ms,
 * then new files written at 980 MB/s against 767 without (= overwriting old
 * files, 991). posix_fallocate is ENOSYS here. Turns itself off if refused. */
static int reserve = 1;
static int reserve_said;
#define IOCTL_ALLOCBLOCKS 0xC02066A1ul
#define RESERVE_ALIGN (8ull << 20)
/* receiver 76: reserve is only tried on /mnt/<drive>/ files (the M.2, USB
 * drives), never /data: that's nullfs over the internal drive and refuses the
 * ioctl (EINVAL), which turned reserve off and receiver.conf back on, over and
 * over, in the first r75 send. A refusal now marks only that drive. */
#define RESERVE_DRIVES 8
static char reserve_refused[RESERVE_DRIVES][64];
static pthread_mutex_t reserve_lock = PTHREAD_MUTEX_INITIALIZER;

/* "/mnt/ext1/prospero-sender/x" -> "/mnt/ext1" in drive; 0 when not on /mnt/ */
static int reserve_drive(const char *path, char *drive, size_t size) {
    if (strncmp(path, "/mnt/", 5) != 0) return 0;
    const char *end = strchr(path + 5, '/');
    size_t n = end ? (size_t)(end - path) : strlen(path);
    if (n <= 5 || n >= size) return 0;
    memcpy(drive, path, n);
    drive[n] = '\0';
    return 1;
}

static int reserve_is_refused(const char *drive) {
    int found = 0;
    pthread_mutex_lock(&reserve_lock);
    for (int i = 0; i < RESERVE_DRIVES && !found; i++) found = strcmp(reserve_refused[i], drive) == 0;
    pthread_mutex_unlock(&reserve_lock);
    return found;
}

/* 1 when drive is newly marked */
static int reserve_refuse(const char *drive) {
    int added = 0;
    pthread_mutex_lock(&reserve_lock);
    int i = 0;
    while (i < RESERVE_DRIVES && reserve_refused[i][0] && strcmp(reserve_refused[i], drive) != 0) i++;
    if (i < RESERVE_DRIVES && !reserve_refused[i][0]) {
        snprintf(reserve_refused[i], sizeof(reserve_refused[i]), "%s", drive);
        added = 1;
    }
    pthread_mutex_unlock(&reserve_lock);
    return added;
}
static int rcvbuf_kb = RCVBUF_SIZE / 1024;          /* kernel sockets' receive buffer, new connections (64-16384) */
/* receiver 70 (2026-10-29: 8 MB pwrites into one big M.2 file took 5-10 s) */
static int direct_io = 1;                           /* 1: big files' pieces written with O_DIRECT (no buffer cache);
                                                       receiver 71: on unless receiver.conf says direct=0 (2026-10-29
                                                       PS5 run: one-file writes 22 -> 310-376 MB/s with it) */
static int in_order_ms = 50;                         /* a writer waits up to this long for the piece before its own */

static int live_get(const int *value) { return __atomic_load_n(value, __ATOMIC_RELAXED); }
static void pumps_wake(void);
#include "spare_pool.c"       /* receiver 74: recycled blocks */
static void files_wake(void);

typedef struct {
    char path[1024];
    int fd;                   /* a whole file's own descriptor, or -1 */
    shared_file_t *sf;        /* a shared one, or NULL */
} open_file_t;

static void sf_release(shared_file_t *sf) {
    pthread_mutex_lock(&sf_lock);
    if (--sf->refs > 0) {
        pthread_mutex_unlock(&sf_lock);
        return;
    }
    for (shared_file_t **at = &sf_head; *at; at = &(*at)->next) {
        if (*at == sf) {
            *at = sf->next;
            break;
        }
    }
    pthread_mutex_unlock(&sf_lock);
    if (sf->fd >= 0) close(sf->fd);
    pthread_cond_destroy(&sf->cond);
    free(sf);
}

static void cache_close(open_file_t *cache) {
    if (cache->fd >= 0) close(cache->fd);
    cache->fd = -1;
    if (cache->sf) sf_release(cache->sf);
    cache->sf = NULL;
    cache->path[0] = '\0';
}

/* Opens path for writing: a whole piece truncates; any other is opened
 * without O_CREAT first (receiver 60) and sized once. */
static int open_target(const char *path, uint64_t total_size, int whole) {
#ifdef RECEIVER_APP_VIZ
    viz_note_file(path, total_size);        /* Receiver App 0.4: the picture shows the files as they open */
#endif
    /* The sender makes every folder first, so the parents are only made
     * when the open says one is missing: a mkdir per path part for each of
     * thousands of small files cost the PS5 more than writing them. A piece
     * that is the whole file truncates on open: one call less. */
    int flags = O_CREAT | O_WRONLY | (whole ? O_TRUNC : 0);
#ifndef __FreeBSD__
    {   /* tests: MUX_OPEN_DELAY_MS makes each new file as slow to open as on the PS5's M.2 */
        const char *delay = getenv("MUX_OPEN_DELAY_MS");
        if (delay) usleep((useconds_t)atoi(delay) * 1000);
    }
#endif
    /* receiver 60: a piece of a file that is already there opens it without
     * O_CREAT. O_CREAT locks the file itself exclusively, so every writer
     * opening a multi-GB file the others were writing waited on their writes:
     * 0.1-2.6 s an open in the 2026-10-27 sends, every link slowed together. */
    int fd = whole ? -1 : open(path, O_WRONLY);
    /* receiver 74: a new large file on the M.2 is a spare's blocks, overwritten */
    if (fd < 0 && !whole && errno == ENOENT && spare_take(path, total_size)) fd = open(path, O_WRONLY);
    if (fd < 0) fd = open(path, flags, 0777);
    if (fd < 0 && errno == ENOENT) {
        char dir_buf[1024];
        snprintf(dir_buf, sizeof(dir_buf), "%s", path);
        char *last_slash = strrchr(dir_buf, '/');
        if (last_slash && last_slash != dir_buf) {
            *last_slash = '\0';
            mkdir_p(dir_buf);
        }
        fd = open(path, flags, 0777);
    }
    if (fd < 0) return -1;
    /* The file's final size, so a shorter file sent over a longer one loses
     * the old tail (every connection sets the same size: nothing written is
     * cut). */
    /* receiver 60: only when the size is wrong (once a file, not once a
     * piece: ftruncate locks the file exclusively too) */
    struct stat st;
    /* receiver 75: a new (empty) big file's blocks reserved at once. Only an
     * empty one: a file already holding data (a resumed send, a spare) keeps it. */
    char drive[64];
    if (!whole && live_get(&reserve) && total_size > 0 && reserve_drive(path, drive, sizeof(drive)) &&
        !reserve_is_refused(drive) && fstat(fd, &st) == 0 && st.st_size == 0) {
        uint64_t p0 = mono_us();
#ifdef __FreeBSD__
        /* receiver 77: whole 8 MB, as m2_bench's files: the 2026-10-30 07:12 r76
         * send had EINVAL on the M.2 for 58.1 MB AlanWake2.exe (and 13-51 MB
         * files); the size is cut back to the file's own just below */
        uint64_t args[4] = {(total_size + RESERVE_ALIGN - 1) / RESERVE_ALIGN * RESERVE_ALIGN, 0, 0x80, 0};
        int r = ioctl(fd, IOCTL_ALLOCBLOCKS, args) == 0 ? 0 : errno;
#else
        int r = ENOTTY;                     /* tests on the PC: no such ioctl */
#endif
        int said = __atomic_exchange_n(&reserve_said, 1, __ATOMIC_RELAXED);
        if (r != 0 || !said) {
            char line[1200];
            snprintf(line, sizeof(line), "reserve: %s %.1f MB in %.1f ms: %s", path, (double)total_size / 1048576.0,
                     (double)(mono_us() - p0) / 1000.0, r ? strerror(r) : "blocks reserved (allocblocks)");
            lan_log(line, "", 0);
        }
        if (r != 0 && reserve_refuse(drive)) {      /* refused: off for this drive until the receiver restarts */
            char off[160];
            snprintf(off, sizeof(off), "reserve: allocblocks refused on %s, off there", drive);
            lan_log(off, "", 0);
        }
    }
    /* receiver 73: prealloc reserves a new (or shorter) big file's blocks */
    if (!whole && live_get(&prealloc) && total_size > 0 && fstat(fd, &st) == 0 && (uint64_t)st.st_size < total_size) {
        uint64_t p0 = mono_us();
        int r = posix_fallocate(fd, 0, (off_t)total_size);
        int said = __atomic_exchange_n(&prealloc_said, 1, __ATOMIC_RELAXED);
        if (r != 0 || !said) {
            char line[1200];
            snprintf(line, sizeof(line), "prealloc: %s %.1f MB in %.1f ms: %s", path, (double)total_size / 1048576.0,
                     (double)(mono_us() - p0) / 1000.0, r ? strerror(r) : "reserved");
            lan_log(line, "", 0);
        }
        if (r == EINVAL || r == EOPNOTSUPP || r == ENODEV || r == ENOSYS) {   /* 74: ENOSYS on the PS5 */
            __atomic_store_n(&prealloc, 0, __ATOMIC_RELAXED);    /* this filesystem can't: off, said once */
            lan_log("prealloc: not supported here, off", "", 0);
        }
    }
    /* receiver 69: presize = 0 only cuts a longer old file, and lets the
     * writes grow it */
    if (!whole && (fstat(fd, &st) != 0 || (live_get(&presize) ? (uint64_t)st.st_size != total_size
                                                              : (uint64_t)st.st_size > total_size)) &&
        ftruncate(fd, (off_t)total_size) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

static int get_target_fd(open_file_t *cache, const char *path, uint64_t total_size, int whole) {
    if ((cache->fd >= 0 || cache->sf) && strcmp(cache->path, path) == 0) {
        if (cache->sf) __atomic_fetch_add(&st_shared, 1, __ATOMIC_RELAXED);
        return cache->sf ? cache->sf->fd : cache->fd;
    }
    uint64_t t0 = mono_us();
    cache_close(cache);
    if (whole || !live_get(&share_fd)) {
        /* receiver 69: share_fd = 0 gives a piece of a big file the writer's
         * own descriptor, as receiver 67 did (no turns) */
        int fd = open_target(path, total_size, whole);
        if (fd < 0) return -1;
        cache->fd = fd;
    } else {
        pthread_mutex_lock(&sf_lock);
        shared_file_t *sf = sf_head;
        while (sf && strcmp(sf->path, path) != 0) sf = sf->next;
        int first = 0;
        if (sf) {
            sf->refs++;
            while (sf->opening) pthread_cond_wait(&sf->cond, &sf_lock);
        } else {
            sf = calloc(1, sizeof(*sf));
            if (!sf) {
                pthread_mutex_unlock(&sf_lock);
                return -1;
            }
            snprintf(sf->path, sizeof(sf->path), "%s", path);
            sf->fd = -1;
            sf->refs = 1;
            sf->opening = 1;
            pthread_cond_init(&sf->cond, NULL);
            sf->next = sf_head;
            sf_head = sf;
            first = 1;
        }
        pthread_mutex_unlock(&sf_lock);
        if (first) {
            int fd = open_target(path, total_size, 0);
            pthread_mutex_lock(&sf_lock);
            sf->fd = fd;
            sf->error = fd < 0 ? errno : 0;
            sf->opening = 0;
            pthread_cond_broadcast(&sf->cond);
            pthread_mutex_unlock(&sf_lock);
        } else {
            __atomic_fetch_add(&st_shared, 1, __ATOMIC_RELAXED);
        }
        if (sf->fd < 0) {
            /* a failed open isn't kept: the next piece tries again */
            pthread_mutex_lock(&sf_lock);
            for (shared_file_t **at = &sf_head; *at; at = &(*at)->next) {
                if (*at == sf) {
                    *at = sf->next;
                    sf->next = NULL;
                    break;
                }
            }
            pthread_mutex_unlock(&sf_lock);
            sf_release(sf);
            return -1;
        }
        cache->sf = sf;
        if (!first) {
            snprintf(cache->path, sizeof(cache->path), "%s", path);
            return sf->fd;
        }
    }
    snprintf(cache->path, sizeof(cache->path), "%s", path);
    __atomic_fetch_add(&st_opens, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&st_open_us, mono_us() - t0, __ATOMIC_RELAXED);
    return cache->sf ? cache->sf->fd : cache->fd;
}

/* receiver 70: direct = 1 writes big files' pieces with O_DIRECT, so they
 * skip the buffer cache (FreeBSD's way for big streaming writes: dirty
 * buffers past the cache's limits make writers sleep). Set per write on the
 * descriptor in use, so it changes mid-send; a write the filesystem refuses
 * with EINVAL (O_DIRECT's alignment) goes again without it, said once. */
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
static int direct_refused;   /* the filesystem said EINVAL: off until direct is set to 0 and back to 1 */

static void direct_match(int fd, int big) {
    if (!O_DIRECT || fd < 0) return;
    int want = big && live_get(&direct_io) && !__atomic_load_n(&direct_refused, __ATOMIC_RELAXED);
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || !!(flags & O_DIRECT) == want) return;
    fcntl(fd, F_SETFL, want ? flags | O_DIRECT : flags & ~O_DIRECT);
}

/* a write O_DIRECT refused (EINVAL): remember refusal only when the write was
 * 64 KB aligned (an odd-sized tail write gets EINVAL legitimately and must not
 * disable O_DIRECT for the rest of the session). */
static ssize_t direct_retry(int fd, const char *path, const void *data, size_t len, off_t at, int remember) {
    if (!O_DIRECT || !live_get(&direct_io)) return errno = EINVAL, -1;
    if (remember && !__atomic_exchange_n(&direct_refused, 1, __ATOMIC_RELAXED))
        lan_log("receiver.conf: direct = 1 refused by the filesystem (EINVAL): writing without it", "", 0);
    if (remember) {
        int flags = fcntl(fd, F_GETFL);
        if (flags >= 0 && (flags & O_DIRECT)) fcntl(fd, F_SETFL, flags & ~O_DIRECT);
    }
    int own = open(path, O_WRONLY);
    if (own < 0) return -1;
    ssize_t w = pwrite(own, data, len, at);
    int e = errno;
    close(own);
    errno = e;
    return w;
}

/* receiver 68: a turn to write into a shared file (at most file_writers at
 * once); nothing for a whole file's own descriptor. */
static void file_turn(open_file_t *cache, uint64_t off) {
    shared_file_t *sf = cache->sf;
    if (!sf) return;
    uint64_t t0 = mono_us();
    pthread_mutex_lock(&sf_lock);
    while (sf->writing >= live_get(&file_writers)) pthread_cond_wait(&sf->cond, &sf_lock);
    /* receiver 70: in_order_ms, the file written front to back where it can
     * be: a piece past the last write's end waits (at most in_order_ms) for
     * the one before it. Bounded, so a piece that never comes (another
     * connection's, or already written) can't hold the file. */
    int order = live_get(&in_order_ms);
    if (order > 0 && off > sf->next_off) {
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += order / 1000;
        until.tv_nsec += (long)(order % 1000) * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000L;
        }
        while (off > sf->next_off || sf->writing >= live_get(&file_writers))
            if (pthread_cond_timedwait(&sf->cond, &sf_lock, &until) != 0) break;
        while (sf->writing >= live_get(&file_writers)) pthread_cond_wait(&sf->cond, &sf_lock);
    }
    sf->writing++;
    pthread_mutex_unlock(&sf_lock);
    __atomic_fetch_add(&st_turn_us, mono_us() - t0, __ATOMIC_RELAXED);
}

static void file_turn_done(open_file_t *cache, uint64_t end) {
    shared_file_t *sf = cache->sf;
    if (!sf) return;
    pthread_mutex_lock(&sf_lock);
    sf->writing--;
    if (end > sf->next_off) sf->next_off = end;
    pthread_cond_broadcast(&sf->cond);
    pthread_mutex_unlock(&sf_lock);
}

/* receiver 69: receiver.conf is read again every 2 s, and these settings
 * are taken mid-send (request, 2026-10-29: "include any other settings that
 * configuring on the fly could conceivably effect transfer speed"). On
 * 2026-10-29 receiver 68 spent most writer time waiting its turn on huge
 * files (400-483 MB/s, where receiver 67 wrote 583-659): these are the
 * knobs to find out why without another build. cpus and survey stay
 * start-only. MUX_RECEIVER_CONF names another file (tests on a PC);
 * MUX_FILE_WRITERS still sets file_writers there. */
static const struct { const char *key; int *value; int low, high; } live_keys[] = {
    {"file_writers", &file_writers, 1, 16},
    {"conn_writers", &conn_writers, 1, PUMP_WRITERS_MAX},
    {"usb_writers", &usb_writers, 1, PUMP_WRITERS_MAX},
    {"pump_queue", &pump_queue, 1, 32},
    {"pump_held_mb", &pump_held_mb, 64, 8192},
    {"pump_pool_mb", &pump_pool_mb, 0, 2048},   /* receiver app 0.56 */
    {"share_fd", &share_fd, 0, 1},
    {"write_kb", &write_kb, 0, 8192},
    {"presize", &presize, 0, 1},
    {"rcvbuf_kb", &rcvbuf_kb, 64, 16384},
    {"direct", &direct_io, 0, 1},
    {"in_order_ms", &in_order_ms, 0, 2000},
    {"prealloc", &prealloc, 0, 1},
    {"reserve", &reserve, 0, 1},
    {"spare_gb", &spare_gb, 0, 1000},     /* receiver 74 */
    {"recycle", &recycle, 0, 1},
    {"drive_writers", &drive_writers, 0, 1},   /* receiver 80 */
    {"stream_mb", &stream_mb, 256, 6144},      /* receiver 81: RAM for a pkg streamed into the installer */
};
static int live_defaults[sizeof(live_keys) / sizeof(live_keys[0])];
static int live_saved;


/* receiver.conf: key=value or key = value lines; a key left out goes back to
 * its default. live: log what changed and wake whoever waits on it. */
static void receiver_conf(int live) {
    size_t n = sizeof(live_keys) / sizeof(live_keys[0]);
    if (!live_saved) {
        for (size_t i = 0; i < n; i++) live_defaults[i] = *live_keys[i].value;
        live_saved = 1;
    }
    int want[sizeof(live_keys) / sizeof(live_keys[0])];
    for (size_t i = 0; i < n; i++) want[i] = live_defaults[i];
    const char *env = getenv("MUX_FILE_WRITERS");
    const char *path = getenv("MUX_RECEIVER_CONF");
    const char *profile = getenv("MUX_RECEIVER_PROFILE");
    /* receiver 82: the sender's profile for this send first (receiver-profile.conf,
     * sender 6.25 writes it at each send's start), then receiver.conf: a key set
     * there by hand wins over the profile */
    const char *paths[2] = {profile ? profile : "/data/prospero-sender/receiver-profile.conf",
                            path ? path : "/data/prospero-sender/receiver.conf"};
    char line[160];
    for (int p = 0; p < 2; p++) {
        FILE *f = fopen(paths[p], "r");
        while (f && fgets(line, sizeof(line), f)) {
            char *key = line;
            while (*key == ' ' || *key == '\t') key++;
            char *eq = strchr(key, '=');
            if (*key == '#' || !eq) continue;
            char *end = eq;
            while (end > key && (end[-1] == ' ' || end[-1] == '\t')) end--;
            *end = '\0';
            long v = strtol(eq + 1, NULL, 10);
            for (size_t i = 0; i < n; i++)
                if (!strcmp(key, live_keys[i].key) && v >= live_keys[i].low && v <= live_keys[i].high) want[i] = (int)v;
        }
        if (f) fclose(f);
    }
    if (env && atoi(env) >= 1 && atoi(env) <= 16) want[0] = atoi(env);
    int changed = 0;
    for (size_t i = 0; i < n; i++) {
        if (want[i] == *live_keys[i].value) continue;
        __atomic_store_n(live_keys[i].value, want[i], __ATOMIC_RELAXED);
        if (live_keys[i].value == &direct_io) __atomic_store_n(&direct_refused, 0, __ATOMIC_RELAXED);
        changed = 1;
        if (live) {
            char msg[120];
            snprintf(msg, sizeof(msg), "receiver.conf: %s = %d (taken now)", live_keys[i].key, want[i]);
            lan_log(msg, "", 0);
        }
    }
    if (changed && live) {
        files_wake();
        pumps_wake();
    }
}

/* the settings in force, for the start line and the 5-second line */
static int receiver_settings(char *out, size_t size) {
    int len = 0;
    for (size_t i = 0; i < sizeof(live_keys) / sizeof(live_keys[0]) && len >= 0 && (size_t)len < size; i++)
        len += snprintf(out + len, size - len, "%s%s %d", i ? ", " : "", live_keys[i].key, live_get(live_keys[i].value));
    return len;
}

static void *receiver_conf_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(2);
        receiver_conf(1);
        pump_pool_trim();           /* receiver app 0.56 */
    }
    return NULL;
}

static void files_wake(void) {
    pthread_mutex_lock(&sf_lock);
    for (shared_file_t *sf = sf_head; sf; sf = sf->next) pthread_cond_broadcast(&sf->cond);
    pthread_mutex_unlock(&sf_lock);
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* A connection the packets come in on: a TCP socket, the USB cable, or a
 * connection on the AX88179. */
typedef struct conn {
    int (*read_all)(struct conn *c, void *buf, size_t len);
    void (*ack)(struct conn *c, int ok);
    int sock;               /* TCP */
    int pad;                /* frames are padded to dodge USB packet boundaries */
    void *usb;              /* usb_link.c's or ax_link.c's state */
    void (*reply)(struct conn *c, const void *buf, size_t len);   /* NULL: OP_STATUS unanswered */
    int writer;             /* one of a pumped connection's writers: not counted as a connection */
    /* receiver 87: an answer of any size (a piece of a file), sent and acknowledged before it returns;
     * 0 sent, -1 not. NULL: reply() is all the link has (a socket's takes any size, a lane's 1 KB) */
    int (*reply_big)(struct conn *c, const void *buf, size_t len);
} conn_t;

static int tcp_read_all(conn_t *c, void *buf, size_t len) {
    return recv_all(c->sock, buf, len);
}

static void tcp_ack(conn_t *c, int ok) {
    uint8_t ack = ok ? 1 : 0;
    send(c->sock, &ack, 1, 0);
}

static void tcp_reply(conn_t *c, const void *buf, size_t len) {
    send(c->sock, buf, len, 0);
}

/* After a frame: skip its pad byte when its length is a multiple of USB_PAD_UNIT. */
static int end_frame(conn_t *c, size_t frame_len) {
    if (!c->pad || frame_len % USB_PAD_UNIT) return 0;
    uint8_t pad;
    return c->read_all(c, &pad, 1);
}

/* Runs packets from c until it closes or sends something wrong. */
/* Grows *buf to hold need bytes (whole MBs): a connection that only ever
 * gets 256 KB pieces holds 512 KB, not the 16 MB of the largest chunk. */
static int grow(uint8_t **buf, size_t *cap, size_t need) {
    if (need <= *cap) return 0;
    size_t size = (need + 0xFFFFF) & ~(size_t)0xFFFFF;
    /* receiver 70: 64 KB aligned (the filesystems' block), as O_DIRECT
     * writes want; nothing in the old buffer is kept (it's filled afresh) */
    void *p = NULL;
    if (posix_memalign(&p, 65536, size) != 0) p = NULL;
    if (p) free(*buf);
    if (!p) {
        printf("[MUX] out of memory for a %zu byte piece\n", need);
        return -1;
    }
    *buf = p;
    *cap = size;
    return 0;
}

static int has_dotdot(const char *path) {
    for (const char *p = path; (p = strstr(p, "..")) != NULL; p += 2)
        if ((p == path || p[-1] == '/') && (p[2] == '/' || p[2] == '\0')) return 1;
    return 0;
}

/* OP_STATUS's answer: 1, a u16 length, the line */
static size_t status_answer(uint8_t *out, size_t size) {
    /* copies 2 and 3 of a lane only when they have an adapter (receiver 46) */
    char extra[1024] = "";
    const char *more[] = {ax_link_status_2(), ax_link_status_3(), ax_link_status_4(),
                          rl_link_status_2(), rl_link_status_3(), rl_link_status_4(),
                          ncm_link_status_1(), ncm_link_status_2(), ncm_link_status_3(), ncm_link_status_4()};
    for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]); i++) {
        const char *m = more[i];
        size_t ml = strlen(m);
        if (strstr(m, "not plugged in") || strstr(m, "not built in") || (ml >= 9 && !strcmp(m + ml - 9, "unplugged")))
            continue;
        size_t at = strlen(extra);
        snprintf(extra + at, sizeof(extra) - at, "; %s", m);
    }
    char slip[160], stream[200], relay[64];
    slip_status(slip, sizeof(slip));
    lb_status(relay, sizeof(relay));        /* receiver 85 */
    pkgs_status(stream, sizeof(stream));    /* receiver 81: "; pkg stream: ..." while one is open */     /* receiver 77: "slipstream: engaged" -> the sender skips its drive check */
    /* receiver 78: "; pid N", so the sender can tell a second receiver answering on a lane */
    int n = snprintf((char *)out + 3, size - 3, "receiver %d; %s; %s%s; %s%s%s%s; pid %d", RECEIVER_VERSION,
                     ax_link_status_1(), rl_link_status_1(), extra, slip, stream, relay,
                     playgo_flip_install_loc ? "; iloc1" : "", (int)getpid());
    if (n < 0) n = 0;
    if (n > (int)size - 4) n = (int)size - 4;
    out[0] = 1;
    out[1] = (uint8_t)(n & 0xff);
    out[2] = (uint8_t)(n >> 8);
    return (size_t)n + 3;
}

static int getenv_flag_serial(void) {
#ifdef __FreeBSD__
    return 0;
#else
    const char *v = getenv("MUX_SERIAL");
    return v && *v == '1';
#endif
}

void serve_pumped(conn_t *c);

/* ---- The watchdog (receiver 41) -------------------------------------
 * 2026-10-25: RTL8157 connections stopped answering one by one mid-send
 * (the same 16 MB batch read twice and never answered, the bridge carrying
 * on). Each pumped connection's writers say what they're doing here; a
 * thread logs any writer stuck in a call for 5 s, and any connection with
 * frames read but unanswered for 5 s: which file, where, which call. */
enum { WD_IDLE, WD_UNPACK, WD_OPEN, WD_WRITE, WD_ANSWER, WD_TURN, WD_STREAM };
static const char *const wd_names[] = {"idle", "unpacking", "opening", "writing", "answering",
                                       "waiting its turn to write",   /* receiver 68 */
                                       "waiting for the installer to read on"};   /* receiver 81 */
typedef struct {
    volatile int state;
    volatile uint64_t since_us;
    char path[160];
    uint64_t off;
    uint32_t len;
    int logged;
} wd_slot_t;
static __thread wd_slot_t *wd_me;
static __thread const char *pump_label;     /* the lane a pumped stream comes in on */

static void wd_set(int state, const char *path, uint64_t off, uint32_t len) {
    wd_slot_t *w = wd_me;
    if (!w) return;
    if (path && state != WD_IDLE) {
        size_t n = strlen(path);
        snprintf(w->path, sizeof(w->path), "%s", n >= sizeof(w->path) ? path + n - (sizeof(w->path) - 1) : path);
        w->off = off;
        w->len = len;
    }
    w->since_us = mono_us();
    w->logged = 0;
    __atomic_store_n(&w->state, state, __ATOMIC_RELEASE);
}

void serve(conn_t *c) {
    uint8_t *comp_buf = NULL, *raw_buf = NULL;
    size_t comp_cap = 0, raw_cap = 0;
    char path_buf[1024];
    char link_buf[1024];
    open_file_t cache = {{0}, -1, NULL};
    if (!c->writer) __atomic_fetch_add(&st_active, 1, __ATOMIC_RELAXED);

    while (1) {
        packet_hdr_t hdr;
        if (c->read_all(c, &hdr, sizeof(hdr)) < 0) break;
        if (hdr.magic != 0x5053354D) break;

        if (hdr.path_len >= sizeof(path_buf)) break;
        if (c->read_all(c, path_buf, hdr.path_len) < 0) break;
        path_buf[hdr.path_len] = '\0';
        size_t frame_len = sizeof(hdr) + hdr.path_len;
        /* only the sender's own absolute paths: no ".." to climb out */
        if (hdr.opcode != OP_STATUS && hdr.opcode != OP_QUIT && (path_buf[0] != '/' || has_dotdot(path_buf))) break;

        int sink = !strncmp(path_buf, SINK_PREFIX, sizeof(SINK_PREFIX) - 1);
        int streamed = !strncmp(path_buf, STREAM_PREFIX, sizeof(STREAM_PREFIX) - 1);   /* receiver 81 */
        int dstreamed = !strncmp(path_buf, DSTREAM_PREFIX, sizeof(DSTREAM_PREFIX) - 1); /* receiver 0.34 */
        if (hdr.opcode == OP_MKDIR && (sink || streamed || dstreamed)) {
            if (end_frame(c, frame_len) < 0) break;
            c->ack(c, 1);
            continue;
        }
        if (hdr.opcode == OP_MKDIR) {
            if (end_frame(c, frame_len) < 0) break;
            mkdir_p(path_buf);
            c->ack(c, is_dir(path_buf));
            continue;
        }

        if (hdr.opcode == OP_STATUS || hdr.opcode == OP_QUIT) {
            if (end_frame(c, frame_len) < 0) break;
            if (hdr.opcode == OP_QUIT) {
                c->ack(c, 1);
                printf("[MUX] asked to quit: a newer receiver takes over\n");
                _exit(0);   /* every thread, the AX88179 lane's too */
            }
            if (!c->reply) {
                c->ack(c, 0);
                continue;
            }
            uint8_t out[1200];
            c->reply(c, out, status_answer(out, sizeof(out)));
            continue;
        }

        if (hdr.opcode == OP_SYMLINK) {
            if (hdr.link_target_len >= sizeof(link_buf)) break;
            if (c->read_all(c, link_buf, hdr.link_target_len) < 0) break;
            link_buf[hdr.link_target_len] = '\0';
            if (end_frame(c, frame_len + hdr.link_target_len) < 0) break;
            char parent[1024];
            snprintf(parent, sizeof(parent), "%s", path_buf);
            char *slash = strrchr(parent, '/');
            if (slash && slash != parent) {
                *slash = '\0';
                mkdir_p(parent);
            }
            /* An old link goes; an empty folder too. A folder with files
             * stays, and the link fails: the sender says so. */
            struct stat st;
            if (lstat(path_buf, &st) == 0) {
                if (S_ISDIR(st.st_mode)) rmdir(path_buf);
                else unlink(path_buf);
            }
            c->ack(c, rx_symlink(link_buf, path_buf) == 0);
            continue;
        }

        if (hdr.opcode == OP_FILE_CHUNK || hdr.opcode == OP_BUNDLE) {
            __atomic_fetch_add(&receiver_data_chunks, 1, __ATOMIC_RELAXED);
            if (hdr.comp_size > MAX_CHUNK_SIZE + 65536 || hdr.raw_size > MAX_CHUNK_SIZE) break;
            if (grow(&comp_buf, &comp_cap, hdr.comp_size ? hdr.comp_size : 1) < 0) break;
            if (hdr.is_compressed && grow(&raw_buf, &raw_cap, hdr.raw_size ? hdr.raw_size : 1) < 0) break;
            if (c->read_all(c, comp_buf, hdr.comp_size) < 0) break;
            if (end_frame(c, frame_len + hdr.comp_size) < 0) break;

            uint8_t *write_ptr = comp_buf;
            size_t write_len = hdr.raw_size;

            wd_set(WD_UNPACK, path_buf, hdr.file_offset, hdr.raw_size);
            if (hdr.is_compressed) {
                uint64_t z0 = mono_us();
                int dec_len = lz4_decompress_block(comp_buf, hdr.comp_size, raw_buf, (int)hdr.raw_size);
                __atomic_fetch_add(&st_lz4_us, mono_us() - z0, __ATOMIC_RELAXED);
                if (dec_len < 0 || (uint32_t)dec_len != hdr.raw_size) break;
                write_ptr = raw_buf;
            } else if (hdr.comp_size != hdr.raw_size) {
                break;
            }

            if (sink) {
                __atomic_fetch_add(&st_sink_bytes, (uint64_t)write_len, __ATOMIC_RELAXED);
                c->ack(c, 1);
                continue;
            }
            if (streamed) {
                /* receiver 81: into RAM for the installer, never a drive (waits while its room is full) */
                if (hdr.opcode != OP_FILE_CHUNK) break;
                wd_set(WD_STREAM, path_buf, hdr.file_offset, hdr.raw_size);
                int ok = pkgs_put(path_buf, hdr.file_offset, write_ptr, write_len, hdr.total_file_size);
                __atomic_fetch_add(&st_pieces, 1, __ATOMIC_RELAXED);
                wd_set(WD_ANSWER, NULL, 0, 0);
                c->ack(c, ok);
                wd_set(WD_IDLE, NULL, 0, 0);
                continue;
            }
            if (dstreamed) {
                /* receiver 0.34: direct-to-app.pkg — pwrite into BFS container via bonded USB lanes.
                 * The sender streams /@dstream/<id>/at/<base> chunks over the bonded lanes.
                 * hdr.file_offset is the byte offset into app.pkg; write_ptr/write_len is the data.
                 * O_DIRECT: write_ptr is already 64KB-aligned from the lane's posix_memalign buffer,
                 * and the sender must send 64KB-aligned offsets + lengths (4-8 MB chunks). */
                if (hdr.opcode != OP_FILE_CHUNK) break;
                wd_set(WD_STREAM, path_buf, hdr.file_offset, hdr.raw_size);
                int ok = 0;
                if (playgo_stream_write)
                    ok = (playgo_stream_write_path ? playgo_stream_write_path(path_buf, write_ptr, write_len, hdr.file_offset)   /* stream buffer v1 */
                                                : playgo_stream_write(write_ptr, write_len, hdr.file_offset)) == 0;
                /* 0.43: a stream's bytes count as written too (the status line and the sender's graph showed
                 * nothing during an install: GTA VI's 205 GB weren't in "written" at all) */
                if (ok) {
                    __atomic_fetch_add(&st_bytes, (uint64_t)write_len, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&st_bytes_m2, (uint64_t)write_len, __ATOMIC_RELAXED);
                }
                __atomic_fetch_add(&st_pieces, 1, __ATOMIC_RELAXED);
                wd_set(WD_ANSWER, NULL, 0, 0);
                c->ack(c, ok);
                wd_set(WD_IDLE, NULL, 0, 0);
                continue;
            }
            if (hdr.opcode == OP_BUNDLE) {
                int ok = 1;
                size_t at = 0;
                char one[1024];
                while (ok && at < write_len) {
                    uint16_t plen;
                    uint32_t fsize;
                    if (write_len - at < 6) { ok = 0; break; }
                    memcpy(&plen, write_ptr + at, 2);
                    memcpy(&fsize, write_ptr + at + 2, 4);
                    at += 6;
                    if (!plen || plen >= sizeof(one) || write_len - at < (size_t)plen + fsize) { ok = 0; break; }
                    memcpy(one, write_ptr + at, plen);
                    one[plen] = '\0';
                    at += plen;
                    if (one[0] != '/' || has_dotdot(one)) { ok = 0; break; }
                    uint64_t w0 = mono_us();
                    wd_set(WD_OPEN, one, 0, fsize);
                    int fd = get_target_fd(&cache, one, fsize, 1);
                    size_t written = 0;
                    if (fd < 0) ok = 0;
                    else {
                        wd_set(WD_WRITE, NULL, 0, 0);
                        while (written < fsize) {
                            ssize_t w = pwrite(fd, write_ptr + at + written, fsize - written, (off_t)written);
                            if (w < 0 && errno == EINTR) continue;
                            if (w < 0 && errno == ENOSPC && spare_purge("the drive was full")) continue;
                            if (w <= 0) break;
                            written += (size_t)w;
                        }
                        if (written != fsize) ok = 0;
                    }
                    __atomic_fetch_add(&st_write_us, mono_us() - w0, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&st_bytes, (uint64_t)fsize, __ATOMIC_RELAXED);
                    if (!strncmp(one, "/mnt/ext1/", 10)) __atomic_fetch_add(&st_bytes_m2, (uint64_t)fsize, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&st_pieces, 1, __ATOMIC_RELAXED);
                    at += fsize;
                }
                wd_set(WD_ANSWER, NULL, 0, 0);
                c->ack(c, ok);
                wd_set(WD_IDLE, NULL, 0, 0);
                continue;
            }
            int ok = 0;
            uint64_t w0 = mono_us();
            wd_set(WD_OPEN, path_buf, hdr.file_offset, hdr.raw_size);
            int fd = get_target_fd(&cache, path_buf, hdr.total_file_size,
                                   hdr.file_offset == 0 && hdr.raw_size == hdr.total_file_size);
            if (fd >= 0) {
                wd_set(WD_TURN, NULL, 0, 0);
                file_turn(&cache, hdr.file_offset);
                direct_match(fd, hdr.raw_size != hdr.total_file_size);
                wd_set(WD_WRITE, NULL, 0, 0);
                size_t written = 0;
                size_t most = live_get(&write_kb) ? (size_t)live_get(&write_kb) << 10 : write_len;
                while (written < write_len) {
                    size_t part = write_len - written < most ? write_len - written : most;
                    ssize_t w = pwrite(fd, write_ptr + written, part,
                                       (off_t)(hdr.file_offset + written));
                    if (w < 0 && errno == EINVAL) {   /* receiver 70: O_DIRECT refused it */
                        int aligned = (part % 65536 == 0) && ((hdr.file_offset + written) % 65536 == 0);
                        w = direct_retry(fd, path_buf, write_ptr + written, part, (off_t)(hdr.file_offset + written), aligned);
                    }
                    if (w < 0 && errno == EINTR) continue;
                    if (w < 0 && errno == ENOSPC && spare_purge("the drive was full")) continue;   /* 74 */
                    if (w <= 0) break;
                    written += (size_t)w;
                }
                file_turn_done(&cache, hdr.file_offset + written);
                ok = written == write_len;
            }
            __atomic_fetch_add(&st_write_us, mono_us() - w0, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st_bytes, (uint64_t)write_len, __ATOMIC_RELAXED);
#ifdef RECEIVER_APP_VIZ
            if (ok) viz_note_written(path_buf, hdr.total_file_size, (uint64_t)write_len);   /* Receiver App 0.4: a firework when a large file is whole */
#endif
            if (!strncmp(path_buf, "/mnt/ext1/", 10)) __atomic_fetch_add(&st_bytes_m2, (uint64_t)write_len, __ATOMIC_RELAXED);
            __atomic_fetch_add(&st_pieces, 1, __ATOMIC_RELAXED);
            /* receiver 73: a piece over 8 MB doesn't keep its buffers */
            if (comp_cap > KEEP_BUFFER) { free(comp_buf); comp_buf = NULL; comp_cap = 0; }
            if (raw_cap > KEEP_BUFFER) { free(raw_buf); raw_buf = NULL; raw_cap = 0; }
            wd_set(WD_ANSWER, NULL, 0, 0);
            c->ack(c, ok);
            wd_set(WD_IDLE, NULL, 0, 0);
            continue;
        }
        break;   /* an opcode this receiver doesn't know */
    }

    if (!c->writer) __atomic_fetch_sub(&st_active, 1, __ATOMIC_RELAXED);
    cache_close(&cache);
    free(comp_buf);
    free(raw_buf);
}

/* ---- The frame pump: one ordered stream, several writers ----------------
 *
 * A stream like the USB cable's (one connection, answers in order) used to
 * run through one serve(): read a frame, write it to storage, answer, read
 * the next. The PS5's storage takes about 130 MB/s from one writer with
 * 1 MB writes and about 230 MB/s from four (disk_bench, 2026-10-24), so one
 * serve() capped the cable whatever its speed. Here one thread reads whole
 * frames off the stream and hands them to PUMP_WRITERS serve()s, each fed
 * one frame at a time; their answers go back on the stream in the frames'
 * order, as the sender expects. The sender keeps several frames on the way
 * (pw_usblink: one per thread on the usb route).
 */
/* PUMP_WRITERS, PUMP_WRITERS_USB, PUMP_QUEUE: defaults, defined with the file
 * settings above (receiver 69: conn_writers, usb_writers, pump_queue) */

typedef struct pump_frame {
    struct pump_frame *next;
    uint64_t seq;
    size_t len, at;               /* bytes in data; read so far by its serve() */
    int answered;
    size_t held;                  /* 0.49: what it counts for in pump_held_bytes */
    size_t block;                 /* 0.56: the whole block's bytes when it may go back into the pool (0: free() it) */
    uint8_t data[];
} pump_frame_t;

/* 0.56: the pool (see pump_pool_mb above) */
static pthread_mutex_t pump_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pump_frame_t *pump_pool_head;                       /* the frame put back last is taken first */
static uint64_t pump_pool_bytes, pump_pool_used_ms;         /* in the pool now; when a frame was last asked for */
static uint64_t pump_pool_taken, pump_pool_made;            /* for the log: frames from the pool, frames mapped afresh */

static uint64_t pump_pool_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* a block for a frame of need bytes (the frame's head and its data): one from the pool that is no more than a
 * quarter larger, else a new one. NULL: no memory. */
static pump_frame_t *pump_pool_get(size_t need) {
    if (need < PUMP_POOL_MIN || live_get(&pump_pool_mb) <= 0) {
        pump_frame_t *f = malloc(need);
        if (f) f->block = 0;
        return f;
    }
    size_t block = (need + PUMP_POOL_GRAIN - 1) / PUMP_POOL_GRAIN * PUMP_POOL_GRAIN;
    pump_frame_t *f = NULL;
    pthread_mutex_lock(&pump_pool_lock);
    pump_pool_used_ms = pump_pool_now_ms();
    for (pump_frame_t **at = &pump_pool_head; *at; at = &(*at)->next)
        if ((*at)->block >= block && (*at)->block <= block + block / 4) {
            f = *at;
            *at = f->next;
            pump_pool_bytes -= f->block;
            pump_pool_taken++;
            break;
        }
    if (!f) pump_pool_made++;
    pthread_mutex_unlock(&pump_pool_lock);
    if (f) return f;
    f = malloc(block);
    if (f) f->block = block;
    return f;
}

static void pump_pool_put(pump_frame_t *f) {
    if (f->block) {
        pthread_mutex_lock(&pump_pool_lock);
        if (pump_pool_bytes + f->block <= ((uint64_t)live_get(&pump_pool_mb) << 20)) {
            f->next = pump_pool_head;
            pump_pool_head = f;
            pump_pool_bytes += f->block;
            f = NULL;
        }
        pthread_mutex_unlock(&pump_pool_lock);
    }
    free(f);
}

/* called every 2 s (receiver_conf_thread): the pool is emptied when no frame has been asked for in
 * PUMP_POOL_IDLE_MS, or when it holds more than receiver.conf now allows */
static void pump_pool_trim(void) {
    pump_frame_t *gone = NULL;
    uint64_t taken = 0, made = 0;
    pthread_mutex_lock(&pump_pool_lock);
    uint64_t limit = (uint64_t)(live_get(&pump_pool_mb) > 0 ? live_get(&pump_pool_mb) : 0) << 20;
    int idle = pump_pool_head && pump_pool_now_ms() - pump_pool_used_ms > PUMP_POOL_IDLE_MS;
    while (pump_pool_head && (idle || pump_pool_bytes > limit)) {
        pump_frame_t *f = pump_pool_head;
        pump_pool_head = f->next;
        pump_pool_bytes -= f->block;
        f->next = gone;
        gone = f;
    }
    if (idle) {
        taken = pump_pool_taken, made = pump_pool_made;
        pump_pool_taken = pump_pool_made = 0;
    }
    pthread_mutex_unlock(&pump_pool_lock);
    while (gone) {
        pump_frame_t *next = gone->next;
        free(gone);
        gone = next;
    }
    if (taken + made >= 64) {
        char line[160];
        snprintf(line, sizeof(line), "frame pool: of %llu large frames %llu took a block used before, %llu a new one (pump_pool_mb %d)",
                 (unsigned long long)(taken + made), (unsigned long long)taken, (unsigned long long)made, live_get(&pump_pool_mb));
        lan_log(line, "", 0);
    }
}

/* 0.49: a frame of total bytes, once the limit has room for it (alone: this connection holds no other frame) */
static pump_frame_t *pump_frame_new(size_t total, int alone) {
    size_t held = total >= 65536 ? total : 0;
    if (held) {
        pthread_mutex_lock(&pump_held_lock);
        int waited = 0;
        while (!alone && pump_held_bytes + held > ((uint64_t)live_get(&pump_held_mb) << 20) && pump_held_bytes > 0) {
            if (!waited) waited = 1, pump_held_waits++;
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 200 * 1000000L;
            if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
            pthread_cond_timedwait(&pump_held_room, &pump_held_lock, &until);
        }
        pump_held_bytes += held;
        if (pump_held_bytes > pump_held_peak) pump_held_peak = pump_held_bytes;
        pthread_mutex_unlock(&pump_held_lock);
    }
    pump_frame_t *f = pump_pool_get(sizeof(*f) + total);    /* 0.56: was malloc() */
    if (f) {
        f->held = held;
    } else if (held) {
        pthread_mutex_lock(&pump_held_lock);
        pump_held_bytes -= held;
        pthread_cond_broadcast(&pump_held_room);
        pthread_mutex_unlock(&pump_held_lock);
    }
    return f;
}

static void pump_frame_free(pump_frame_t *f) {
    if (!f) return;
    if (f->held) {
        pthread_mutex_lock(&pump_held_lock);
        pump_held_bytes -= f->held;
        pthread_cond_broadcast(&pump_held_room);
        pthread_mutex_unlock(&pump_held_lock);
    }
    pump_pool_put(f);                                       /* 0.56: was free() */
}

/* 0.49, for the app's report: MB held in frames now, the most so far, how often a connection waited */
void receiver_pump_held(uint64_t *now_mb, uint64_t *peak_mb, uint64_t *waits) {
    pthread_mutex_lock(&pump_held_lock);
    *now_mb = pump_held_bytes >> 20;
    *peak_mb = pump_held_peak >> 20;
    *waits = pump_held_waits;
    pthread_mutex_unlock(&pump_held_lock);
}

/* receiver 80: frames wait in their drive's queue: 0 the internal drive,
 * 1 an external one (path under /mnt/). Each queue has its own writers. */
#define PUMP_DRIVES 2
typedef struct {
    pump_frame_t *head, *tail;
    unsigned queued;
    int started;                  /* its writers so far (started when frames wait and none is free) */
    int idle;                     /* of those, waiting for a frame */
} pump_queue_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t more[PUMP_DRIVES], room, answered;
    pump_queue_t q[PUMP_DRIVES];
    int closed;                   /* no more frames: the writers finish theirs and stop */
    uint64_t next_seq, next_ack;
    uint8_t *results;             /* [seq % window]: 0 waiting, 1 failed, 2 done */
    unsigned window;
    void (*out)(void *ctx, const uint8_t *acks, size_t n);
    void *out_ctx;
    /* for the 5-second line */
    uint64_t frames, bytes, busy_us, read_wait_us, skipped;
    /* the watchdog's: since when the oldest unanswered frame has waited */
    uint64_t pending_since, received;
    int logged;
    const char *label;
    int pad;                      /* the stream's frames carry USB_PAD_UNIT pad bytes (the USB cable's only) */
    int usb;                      /* receiver 69: the USB cable's stream (usb_writers), else conn_writers */
} pump_t;

typedef struct {
    pump_t *p;
    pump_frame_t *cur;
    int failed;
    int index;                    /* receiver 69: takes frames only while index < the pump's writers setting */
    int drive;                    /* receiver 80: the queue it takes frames from */
    wd_slot_t slot;
} pump_writer_t;

#define WD_PUMPS 64
static struct { pump_t *p; pump_writer_t *w; int n; } wd_pumps[WD_PUMPS];
static pthread_mutex_t wd_lock = PTHREAD_MUTEX_INITIALIZER;

static void wd_register(pump_t *p, pump_writer_t *w, int n) {
    pthread_mutex_lock(&wd_lock);
    for (int i = 0; i < WD_PUMPS; i++)
        if (!wd_pumps[i].p) {
            wd_pumps[i].p = p;
            wd_pumps[i].w = w;
            wd_pumps[i].n = n;
            break;
        }
    pthread_mutex_unlock(&wd_lock);
}

/* receiver 69: a writers or read-ahead setting changed: every pump's
 * waiting writers and reader look again */
static void pumps_wake(void) {
    pthread_mutex_lock(&wd_lock);
    for (int i = 0; i < WD_PUMPS; i++) {
        pump_t *p = wd_pumps[i].p;
        if (!p) continue;
        pthread_mutex_lock(&p->lock);
        for (int d = 0; d < PUMP_DRIVES; d++) pthread_cond_broadcast(&p->more[d]);
        pthread_cond_broadcast(&p->room);
        pthread_mutex_unlock(&p->lock);
    }
    pthread_mutex_unlock(&wd_lock);
}

static int pump_writers_now(const pump_t *p) {
    return live_get(p->usb ? &usb_writers : &conn_writers);
}

static void wd_unregister(pump_t *p) {
    pthread_mutex_lock(&wd_lock);
    for (int i = 0; i < WD_PUMPS; i++)
        if (wd_pumps[i].p == p) wd_pumps[i].p = NULL;
    pthread_mutex_unlock(&wd_lock);
}

#define WD_STUCK_US 5000000ull
static void *wd_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(1);
        uint64_t now = mono_us();
        pthread_mutex_lock(&wd_lock);
        for (int i = 0; i < WD_PUMPS; i++) {
            pump_t *p = wd_pumps[i].p;
            if (!p) continue;
            pump_writer_t *w = wd_pumps[i].w;
            char line[2600];   /* receiver 59: 8 writers on the USB lane */
            int n = 0;
            pthread_mutex_lock(&p->lock);
            /* receiver 57: the time read under the pump's lock, and a pending_since newer
             * than it ignored. A piece queued between an earlier read and the lock wrapped
             * now - pending_since round to ~1.8e13 s: a false "unanswered" alarm. */
            now = mono_us();
            uint64_t unanswered = p->next_seq - p->next_ack;
            int stuck = unanswered && p->pending_since && p->pending_since <= now &&
                        now - p->pending_since > WD_STUCK_US && !p->logged;
            if (stuck) {
                p->logged = 1;
                n = snprintf(line, sizeof(line), "watchdog: a %s connection has %llu frames read and unanswered for "
                             "%.1f s (answered %llu of %llu, %u+%u waiting for a writer; %llu MB read in all); writers:",
                             p->label ? p->label : "LAN", (unsigned long long)unanswered,
                             (now - p->pending_since) / 1e6, (unsigned long long)p->next_ack,
                             (unsigned long long)p->next_seq, p->q[0].queued, p->q[1].queued,
                             (unsigned long long)(p->received >> 20));
            }
            pthread_mutex_unlock(&p->lock);
            for (int k = 0; k < wd_pumps[i].n; k++) {
                wd_slot_t *s = &w[k].slot;
                int state = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
                uint64_t since = __atomic_load_n(&s->since_us, __ATOMIC_RELAXED);
                uint64_t age = since <= now ? now - since : 0;   /* receiver 57: a writer that started after `now` */
                if (!__atomic_load_n(&w[k].p, __ATOMIC_ACQUIRE)) continue;   /* receiver 80: never started */
                if (stuck && n > 0 && n < (int)sizeof(line))
                    n += state == WD_IDLE ? snprintf(line + n, sizeof(line) - n, " [%d idle]", k)
                                          : snprintf(line + n, sizeof(line) - n, " [%d %s %s @%llu+%u, %.1f s]", k,
                                                     wd_names[state], s->path, (unsigned long long)s->off, s->len,
                                                     age / 1e6);
                if (state != WD_IDLE && age > WD_STUCK_US && !s->logged) {
                    s->logged = 1;
                    char one[400];
                    snprintf(one, sizeof(one), "watchdog: a %s writer has been %s %s @%llu+%u for %.1f s",
                             p->label ? p->label : "LAN", wd_names[state], s->path, (unsigned long long)s->off,
                             s->len, age / 1e6);
                    lan_log(one, "", 0);
                }
            }
            if (stuck) lan_log(line, "", 0);
        }
        pthread_mutex_unlock(&wd_lock);
    }
    return NULL;
}

/* serve()'s read: the bytes of the writer's current frame, the next frame
 * once that one is done (only at a frame's start, which is where serve()
 * asks for a header) */
static int pump_read_all(conn_t *c, void *buf, size_t len) {
    pump_writer_t *w = c->usb;
    pump_t *p = w->p;
    if (!len) return 0;     /* an empty path (OP_STATUS, OP_QUIT): not the next frame's start */
    if (w->cur && w->cur->at == w->cur->len) {
        pump_frame_free(w->cur);
        w->cur = NULL;
    }
    if (!w->cur) {
        pump_queue_t *q = &p->q[w->drive];
        pthread_mutex_lock(&p->lock);
        /* receiver 69: a writer past the writers setting waits (frames left
         * at the stream's end are written by whoever is there) */
        while (!p->closed && (!q->head || w->index >= pump_writers_now(p)))
            pthread_cond_wait(&p->more[w->drive], &p->lock);
        if (!q->head) {
            pthread_mutex_unlock(&p->lock);
            return -1;
        }
        w->cur = q->head;
        q->head = w->cur->next;
        if (!q->head) q->tail = NULL;
        q->queued--;
        q->idle--;
        pthread_cond_signal(&p->room);
        pthread_mutex_unlock(&p->lock);
    }
    if (w->cur->len - w->cur->at < len) return -1;    /* serve() wants more than the frame has: a bad frame */
    memcpy(buf, w->cur->data + w->cur->at, len);
    w->cur->at += len;
    return 0;
}

/* serve()'s answer for the writer's current frame; the answers go out in order */
static void pump_ack(conn_t *c, int ok) {
    pump_writer_t *w = c->usb;
    pump_t *p = w->p;
    if (!w->cur) return;
    uint8_t out[256];
    size_t n = 0;
    pthread_mutex_lock(&p->lock);
    if (w->cur->answered) {
        pthread_mutex_unlock(&p->lock);
        return;
    }
    w->cur->answered = 1;
    p->q[w->drive].idle++;         /* receiver 80: free for its queue's next frame */
    p->results[w->cur->seq % p->window] = ok ? 2 : 1;
    while (p->next_ack < p->next_seq && p->results[p->next_ack % p->window]) {
        out[n++] = p->results[p->next_ack % p->window] == 2;
        p->results[p->next_ack % p->window] = 0;
        p->next_ack++;
        if (n == sizeof(out)) {
            p->out(p->out_ctx, out, n);
            n = 0;
        }
    }
    if (n) p->out(p->out_ctx, out, n);    /* under the lock: answers stay in order */
    if (n) {
        p->pending_since = p->next_ack < p->next_seq ? mono_us() : 0;
        p->logged = 0;
    }
    pthread_cond_broadcast(&p->answered);
    pthread_mutex_unlock(&p->lock);
}

static void *pump_writer_main(void *arg) {
    pump_writer_t *w = arg;
    wd_me = &w->slot;
    /* receiver 41: pad as the stream's. It was always 1 (the USB cable's
     * way), so on a TCP connection (receiver 37 on) a frame whose length is
     * a multiple of USB_PAD_UNIT took the next frame's first byte as its
     * pad: the answer went to the wrong frame and the right one was never
     * answered. The sender waited 15 s, reconnected, sent the same batch,
     * and met the same frame: the RTL8157's stalls of 2026-10-25. */
    conn_t c = {pump_read_all, pump_ack, -1, w->p->pad, w, NULL, 1};
    serve(&c);
    /* serve() stops at the end of the stream, or at a frame it can't use:
     * that frame is answered "failed", so the answers after it aren't held */
    if (w->cur) {
        if (!w->cur->answered) {
            w->failed = 1;
            pump_ack(&c, 0);
        }
        pump_frame_free(w->cur);
        w->cur = NULL;
    }
    return NULL;
}

/* Runs a stream through PUMP_WRITERS writers until read_all fails: whole
 * frames off the stream (header, path, link target, data, pad byte when
 * pad), answers out through out(). 0 at the stream's end, -1 at a frame
 * that doesn't parse (the stream is out of step: the caller reopens it). */
#include "read_fast.c"       /* receiver 88: O_DIRECT, 1 MB a read, eight at once */

/* ---- Receiver 87: OP_READAT, a piece of a file sent back -----------------
 * The answer: 1 or 0, a u32 (the bytes that follow; the errno when 0), the
 * file's size as a u64, then the bytes. Over the PS5's own sockets and the
 * Realtek lanes (rtl_link.c's rl_reply_big); other lanes answer ENOTSUP. */
#define READAT_MAX (16u << 20)
__attribute__((unused)) static void readat_answer(conn_t *c, const char *path, uint64_t off, uint32_t want) {
    __atomic_fetch_add(&receiver_data_chunks, 1, __ATOMIC_RELAXED);
    uint32_t got = 0;
    int err = 0;
    uint64_t size = 0;
    uint8_t *out = NULL;
    void *out_base = NULL;
    int fd = -1;
    if (!c->reply_big && c->sock < 0) err = ENOTSUP;
    else if (path[0] != '/' || has_dotdot(path) || want > READAT_MAX) err = EPERM;
    if (!err) {
        struct stat st;
        fd = read_open(path);               /* receiver 88: past the system's cache, 1 MB a read */
        if (fd < 0 || fstat(fd, &st) < 0) err = errno ? errno : EIO;
        else if (!S_ISREG(st.st_mode)) err = EISDIR;
        else {
            size = (uint64_t)st.st_size;
            uint64_t n = off < size ? size - off : 0;
            if (n > want) n = want;
            uint8_t *data = read_buffer((size_t)n, &out_base);
            if (!data) err = ENOMEM;
            else {
                out = data - 13;                /* the answer's 13 bytes go right before the file's */
                ssize_t r = read_fast(fd, data, off, (size_t)n);
                if (r < 0) err = errno ? errno : EIO;
                else got = (uint32_t)r;
            }
        }
    }
    if (fd >= 0) close(fd);
    uint8_t head[13];
    uint8_t *answer = out && !err ? out : head;
    uint32_t word = err ? (uint32_t)err : got;
    answer[0] = err ? 0 : 1;
    memcpy(answer + 1, &word, 4);
    memcpy(answer + 5, &size, 8);
    size_t len = err ? 13 : 13 + (size_t)got;
    if (c->reply_big) {
        c->reply_big(c, answer, len);
    } else if (c->sock >= 0) {
        for (size_t at = 0; at < len;) {
            ssize_t n = send(c->sock, answer + at, len - at, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            at += (size_t)n;
        }
    } else if (c->reply) {
        c->reply(c, head, 13);
    }
    free(out_base);
}

static int pump_run_status(int (*read_all)(void *ctx, void *buf, size_t len), void *in_ctx,
                           void (*out)(void *ctx, const uint8_t *acks, size_t n), void *out_ctx, int pad,
                           pump_t *stats, void (*status)(void *ctx, const uint8_t *answer, size_t n), int usb);

__attribute__((unused)) static int pump_run(int (*read_all)(void *ctx, void *buf, size_t len), void *in_ctx,
                    void (*out)(void *ctx, const uint8_t *acks, size_t n), void *out_ctx, int pad,
                    pump_t *stats) {
    return pump_run_status(read_all, in_ctx, out, out_ctx, pad, stats, NULL, 1);
}

/* status: when given, OP_STATUS is answered by the reader itself (once every
 * frame before it is answered, so the bytes stay in order) */
static int pump_run_status(int (*read_all)(void *ctx, void *buf, size_t len), void *in_ctx,
                           void (*out)(void *ctx, const uint8_t *acks, size_t n), void *out_ctx, int pad,
                           pump_t *stats, void (*status)(void *ctx, const uint8_t *answer, size_t n), int usb) {
    /* receiver 69: PUMP_WRITERS_MAX writers always; usb_writers or
     * conn_writers of them take frames, so the setting can change mid-send */
    int nwriters = PUMP_WRITERS_MAX;
    pump_t p;
    memset(&p, 0, sizeof(p));
    pthread_mutex_init(&p.lock, NULL);
    for (int d = 0; d < PUMP_DRIVES; d++) pthread_cond_init(&p.more[d], NULL);
    pthread_cond_init(&p.room, NULL);
    pthread_cond_init(&p.answered, NULL);
    p.window = 4096;
    p.results = calloc(p.window, 1);
    p.out = out;
    p.out_ctx = out_ctx;
    p.pad = pad;
    p.usb = usb;
    /* receiver 80: writers [0, MAX) take the internal drive's frames (all
     * frames when drive_writers = 0), [MAX, 2 MAX) an external drive's. The
     * internal set's first writer starts here; the rest start as frames
     * wait with no writer free, so a connection that never writes to a drive
     * has no threads for it. */
    pump_writer_t writers[PUMP_DRIVES * PUMP_WRITERS_MAX];
    pthread_t tids[PUMP_DRIVES * PUMP_WRITERS_MAX];
    int running[PUMP_DRIVES * PUMP_WRITERS_MAX];
    memset(writers, 0, sizeof(writers));
    memset(running, 0, sizeof(running));
    int started = 0, split_off = 0;
#define PUMP_START(d) do {                                                                  \
        int k_ = (d) * PUMP_WRITERS_MAX + p.q[d].started;                                   \
        writers[k_].p = &p;                                                                 \
        writers[k_].index = p.q[d].started;                                                 \
        writers[k_].drive = (d);                                                            \
        p.q[d].idle++;                                                                      \
        if (pthread_create(&tids[k_], NULL, pump_writer_main, &writers[k_]) == 0) {         \
            running[k_] = 1;                                                                \
            p.q[d].started++;                                                               \
            started++;                                                                      \
        } else {                                                                            \
            p.q[d].idle--;                                                                  \
            writers[k_].p = NULL;                                                           \
        }                                                                                   \
    } while (0)
    (void)nwriters;
    const char *ext = "/mnt/";
#ifndef __FreeBSD__
    if (getenv("MUX_EXTERNAL_DIR")) ext = getenv("MUX_EXTERNAL_DIR");   /* tests: this folder plays the M.2 */
#endif
    size_t ext_len = strlen(ext);
    if (p.results) {
        pthread_mutex_lock(&p.lock);
        PUMP_START(0);
        pthread_mutex_unlock(&p.lock);
    }
    int result = started ? 0 : -1;
    p.label = pump_label;
    if (started) wd_register(&p, writers, PUMP_DRIVES * PUMP_WRITERS_MAX);
    while (started) {
        packet_hdr_t hdr;
        uint64_t t0 = mono_us();
        if (read_all(in_ctx, &hdr, sizeof(hdr)) < 0) break;
        if (stats) __atomic_fetch_add(&stats->read_wait_us, mono_us() - t0, __ATOMIC_RELAXED);
        /* Not a frame's start (the stream was opened part way through a
         * frame, or bytes were lost): the bytes up to the next "PS5M" go
         * (receiver 33; it used to close and reopen the lane, which met the
         * same leftovers again). The frames lost get no answer: the sender
         * times out and reopens the cable, which resets it. */
        int lost = 0;
        while (hdr.magic != 0x5053354D || hdr.path_len >= 1024 || hdr.link_target_len >= 1024 ||
               hdr.comp_size > MAX_CHUNK_SIZE + 65536 || hdr.opcode < OP_FILE_CHUNK ||
               hdr.opcode > (status ? OP_LAST : OP_BUNDLE)) {      /* receiver 87: OP_READAT on connections only */
            memmove(&hdr, (uint8_t *)&hdr + 1, sizeof(hdr) - 1);
            if (read_all(in_ctx, (uint8_t *)&hdr + sizeof(hdr) - 1, 1) < 0) {
                lost = 1;
                break;
            }
            if (stats) __atomic_fetch_add(&stats->skipped, 1, __ATOMIC_RELAXED);
        }
        if (lost) break;
        size_t body = hdr.path_len;
        if (hdr.opcode == OP_SYMLINK) body += hdr.link_target_len;
        if (hdr.opcode == OP_FILE_CHUNK || hdr.opcode == OP_BUNDLE) body += hdr.comp_size;
        size_t len = sizeof(hdr) + body;
        size_t total = len + (pad && len % USB_PAD_UNIT == 0 ? 1 : 0);
        pthread_mutex_lock(&p.lock);
        int alone = p.next_seq == p.next_ack;           /* nothing of this connection's is unanswered */
        pthread_mutex_unlock(&p.lock);
        pump_frame_t *f = pump_frame_new(total, alone);
        if (!f) {
            printf("[MUX] out of memory for a %zu byte frame\n", total);
            result = -1;
            break;
        }
        memcpy(f->data, &hdr, sizeof(hdr));
        t0 = mono_us();
        if (read_all(in_ctx, f->data + sizeof(hdr), total - sizeof(hdr)) < 0) {
            pump_frame_free(f);
            break;
        }
        if (stats) {
            __atomic_fetch_add(&stats->read_wait_us, mono_us() - t0, __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats->frames, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats->bytes, (uint64_t)total, __ATOMIC_RELAXED);
        }
        f->len = total;
        f->at = 0;
        f->answered = 0;
        f->next = NULL;
        if (status && hdr.opcode == OP_STATUS) {
            uint8_t answer[1200];
            size_t n = status_answer(answer, sizeof(answer));
            pthread_mutex_lock(&p.lock);
            while (p.next_ack < p.next_seq && !p.closed) pthread_cond_wait(&p.answered, &p.lock);
            status(out_ctx, answer, n);
            pthread_mutex_unlock(&p.lock);
            pump_frame_free(f);
            continue;
        }
        if (status && hdr.opcode == OP_READAT) {
            /* receiver 87: answered here, as the status is (with status given, the contexts are the
             * connection: serve_pumped), once every frame before it has its answer */
            conn_t *rc = out_ctx;
            char rpath[1024];
            memcpy(rpath, f->data + sizeof(hdr), hdr.path_len);
            rpath[hdr.path_len] = '\0';
            pthread_mutex_lock(&p.lock);
            while (p.next_ack < p.next_seq && !p.closed) pthread_cond_wait(&p.answered, &p.lock);
            pthread_mutex_unlock(&p.lock);
            readat_answer(rc, rpath, hdr.file_offset, hdr.raw_size);
            pump_frame_free(f);
            continue;
        }
        /* receiver 80: an external drive's frame (path under /mnt/) to its own writers */
        int d = !split_off && live_get(&drive_writers) && hdr.path_len >= ext_len &&
                !memcmp(f->data + sizeof(hdr), ext, ext_len);
        pump_queue_t *q = &p.q[d];
        pthread_mutex_lock(&p.lock);
        /* not more than the answer window or pump_queue ahead (receiver 69: live) */
        while ((q->queued >= (unsigned)live_get(&pump_queue) || p.next_seq - p.next_ack >= p.window) && !p.closed)
            pthread_cond_wait(q->queued >= (unsigned)live_get(&pump_queue) ? &p.room : &p.answered, &p.lock);
        if (q->queued >= (unsigned)q->idle && q->started < pump_writers_now(&p)) {
            PUMP_START(d);
            if (!q->started) {       /* no thread for the external drive: everything to the internal set */
                split_off = 1;
                d = 0;
                q = &p.q[0];
            } else if (d && q->started == 1 && !__atomic_exchange_n(&drive_writers_said, 1, __ATOMIC_RELAXED)) {
                lan_log("drive writers: frames for an external drive (/mnt/...) have writers of their own on each "
                        "connection (drive_writers=0 in receiver.conf: one set for both)", "", 0);
            }
        }
        if (p.next_seq == p.next_ack) p.pending_since = mono_us();
        p.received += total;
        f->seq = p.next_seq++;
        if (q->tail) q->tail->next = f;
        else q->head = f;
        q->tail = f;
        q->queued++;
        pthread_cond_broadcast(&p.more[d]);   /* receiver 69: a signal could wake only a writer past the setting */
        pthread_mutex_unlock(&p.lock);
    }
    pthread_mutex_lock(&p.lock);
    p.closed = 1;
    for (int d = 0; d < PUMP_DRIVES; d++) pthread_cond_broadcast(&p.more[d]);
    pthread_mutex_unlock(&p.lock);
#undef PUMP_START
    for (int i = 0; i < PUMP_DRIVES * PUMP_WRITERS_MAX; i++)
        if (running[i]) pthread_join(tids[i], NULL);
    if (started) wd_unregister(&p);
    for (int i = 0; i < PUMP_DRIVES * PUMP_WRITERS_MAX; i++)
        if (running[i] && writers[i].failed) result = -1;
    for (int d = 0; d < PUMP_DRIVES; d++)
        while (p.q[d].head) {
            pump_frame_t *next = p.q[d].head->next;
            pump_frame_free(p.q[d].head);
            p.q[d].head = next;
        }
    free(p.results);
    return result;
}

/* A connection whose frames run through PUMP_WRITERS writers (receiver 37):
 * the sender keeps PIPELINE frames on each connection, and serve() took them
 * one at a time, so a connection opened one file at a time. On the M.2 a new
 * file costs 30-36 ms to open (2026-10-24), and a game's small files crawled
 * at 30-45 MB/s with the PS5's cores idle. Now a connection's frames are
 * opened and written side by side, the answers still in order. */
static int conn_pump_read(void *ctx, void *buf, size_t len) {
    conn_t *c = ctx;
    return c->read_all(c, buf, len);
}

static void conn_pump_out(void *ctx, const uint8_t *acks, size_t n) {
    conn_t *c = ctx;
    if (c->reply) {
        c->reply(c, acks, n);
        return;
    }
    for (size_t i = 0; i < n; i++) c->ack(c, acks[i]);
}

static void conn_pump_status(void *ctx, const uint8_t *answer, size_t n) {
    conn_t *c = ctx;
    if (c->reply) c->reply(c, answer, n);
    else c->ack(c, 0);
}

void serve_pumped(conn_t *c) {
    if (getenv_flag_serial()) {        /* MUX_SERIAL=1 (tests, comparisons): one frame at a time, as before */
        serve(c);
        return;
    }
    __atomic_fetch_add(&st_active, 1, __ATOMIC_RELAXED);
    pump_run_status(conn_pump_read, c, conn_pump_out, c, c->pad, NULL, conn_pump_status, 0);
    __atomic_fetch_sub(&st_active, 1, __ATOMIC_RELAXED);
}

static void *worker_thread(void *arg) {
    int client_sock = *(int *)arg;
    free(arg);

    int rcvbuf = live_get(&rcvbuf_kb) * 1024;   /* receiver 69: rcvbuf_kb, new connections */
    setsockopt(client_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    int nodelay = 1;
    setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    conn_t c = {tcp_read_all, tcp_ack, client_sock, 0, NULL, tcp_reply, 0};
    serve_pumped(&c);
    close(client_sock);
    return NULL;
}

#ifdef MUX_STDIN_TEST
/* For tests on a PC: the USB lane's padded stream on stdin, answers on
 * stdout, read in odd-sized pieces as a USB pipe might deliver them. */
static int stdin_read_all(conn_t *c, void *buf, size_t len) {
    (void)c;
    uint8_t *p = buf;
    while (len) {
        ssize_t n = read(0, p, len < 777 ? len : 777);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void stdout_ack(conn_t *c, int ok) {
    (void)c;
    uint8_t ack = ok ? 1 : 0;
    if (write(1, &ack, 1) != 1) return;
}

static int stdin_pump_read(void *ctx, void *buf, size_t len) {
    return stdin_read_all(ctx, buf, len);
}

static void stdout_pump_out(void *ctx, const uint8_t *acks, size_t n) {
    (void)ctx;
    if (write(1, acks, n) != (ssize_t)n) return;
}

int main(void) {
    receiver_conf(0);
    if (getenv("MUX_RECEIVER_CONF")) {     /* tests: settings changed mid-stream */
        pthread_t conf_tid;
        if (pthread_create(&conf_tid, NULL, receiver_conf_thread, NULL) == 0) pthread_detach(conf_tid);
    }
    /* the USB lane's way: whole frames to PUMP_WRITERS writers, answers in
     * order (MUX_STDIN_SERIAL: one serve(), the old way) */
    if (getenv("MUX_STDIN_SERIAL")) {
        conn_t c = {stdin_read_all, stdout_ack, -1, 1, NULL, NULL};
        serve(&c);
        return 0;
    }
    int rc_ = pump_run(stdin_pump_read, NULL, stdout_pump_out, NULL, 1, NULL) < 0 ? 1 : 0;
    if (getenv("MUX_PUMP_HELD_PRINT"))      /* tests/test_pump_held_49.py */
        fprintf(stderr, "pump held: now %llu bytes, peak %llu bytes, waits %llu, limit %d MB\n", (unsigned long long)pump_held_bytes,
                (unsigned long long)pump_held_peak, (unsigned long long)pump_held_waits, live_get(&pump_held_mb));
    if (getenv("MUX_PUMP_POOL_PRINT"))      /* tests/test_pump_pool_56.py */
        fprintf(stderr, "pump pool: %llu bytes in it, %llu frames took a block used before, %llu a new one, limit %d MB\n",
                (unsigned long long)pump_pool_bytes, (unsigned long long)pump_pool_taken, (unsigned long long)pump_pool_made,
                live_get(&pump_pool_mb));
    return rc_;
}
#else
int main(void) {
    printf("[MUX] Starting PS5 Bonded LZ4 Stream Receiver...\n");
    /* A sender that goes away mid-answer must not end the receiver. */
    signal(SIGPIPE, SIG_IGN);
    /* The port first: a second receiver started beside a running one
     * (v4.68: three at once after a factory reset) must start nothing,
     * or its AX88179 thread fights the first's for the adapter (EBUSY,
     * resets) and the lane's link never comes up. _exit, as a payload's
     * return from main may leave its threads running. */
    /* 0.56 harmony: if we launched while parked (e.g. ELF started while Receiver App is in front),
     * wait cleanly until unparked before binding port 9030. Retry briefly on EADDRINUSE during
     * an App <-> ELF handoff so the other instance finishes closing its listener. */
    while (lanes_parked()) usleep(200000);
#ifdef RECEIVER_DEBUG_CODES
    payload_debug_code("D4: binding port 9030");
#endif
    int server_sock = -1;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(LISTEN_PORT);
    int last_berr = 0;
    for (int attempt = 0; attempt < 15 && server_sock < 0; attempt++) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
#ifdef RECEIVER_DEBUG_CODES
            char db[96];
            snprintf(db, sizeof(db), "D5-ERR: socket() errno=%d", errno);
            payload_debug_code(db);
#endif
            _exit(1);
        }
        int opt = 1;    /* lets a replacement bind past the old one's closed connections */
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(s, 32) == 0) {
            server_sock = s;
            break;
        }
        last_berr = errno;
        close(s);
        if (last_berr != EADDRINUSE) break;
#ifdef RECEIVER_PAYLOAD
        if (attempt == 0 && !lanes_parked()) {
            /* 0.56 hot-swap: ask an already-running payload ELF on 127.0.0.1:9031 to exit cleanly */
            int qs = socket(AF_INET, SOCK_STREAM, 0);
            if (qs >= 0) {
                struct timeval tv = {1, 0};
                setsockopt(qs, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(qs, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                struct sockaddr_in qaddr = {0};
                qaddr.sin_family = AF_INET;
                qaddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                qaddr.sin_port = htons((uint16_t)(getenv("MUX_SVC_PORT") ? atoi(getenv("MUX_SVC_PORT")) : SVC_PORT));
                if (connect(qs, (struct sockaddr *)&qaddr, sizeof(qaddr)) == 0) {
                    uint8_t qpkt[5] = {0, 0, 0, 0, 99};
                    send(qs, qpkt, sizeof(qpkt), 0);
                    uint8_t ack = 0;
                    recv(qs, &ack, 1, 0);
                }
                close(qs);
            }
        }
#endif
        usleep(200000);
    }
    if (server_sock < 0) {
        /* Port taken: another receiver is actively running. */
#ifdef RECEIVER_DEBUG_CODES
        char db[96];
        snprintf(db, sizeof(db), "D5-ERR: bind 9030 errno=%d", last_berr);
        payload_debug_code(db);
#endif
        printf("[MUX] port %d is taken: is the receiver already running?\n", LISTEN_PORT);
        lan_log("second receiver not started: port 9030 is taken by the running one", "", 0);
        _exit(1);
    }
#ifdef RECEIVER_DEBUG_CODES
    payload_debug_code("D5: port 9030 bound OK");
#endif
    ghost_clear();          /* receiver 78: an earlier receiver that lost the port ends first (its adapters) */
    slip_start();           /* receiver 77: before any thread (its helper is a process of its own) */
    {
        char line[400];
        receiver_conf(0);
        int n = snprintf(line, sizeof(line), "receiver %d started (at most %d writers in one file at once; ",
                         RECEIVER_VERSION, file_writers);
        n += receiver_settings(line + n, sizeof(line) - n - 2);
        snprintf(line + n, sizeof(line) - n, ")");
        lan_log(line, "", 0);
        pthread_t conf_tid;     /* receiver 69: receiver.conf again every 2 s */
        if (pthread_create(&conf_tid, NULL, receiver_conf_thread, NULL) == 0) pthread_detach(conf_tid);
    }

    {
        /* receiver 78 (request, 2026-10-30: "use all 16 cores, but don't slow the
         * menus"): every CPU, at a lower priority than the PS5's own software,
         * so its menus run first and the transfer takes the rest. MUX_NICE
         * 0 keeps the normal priority. Threads started below inherit it. */
        int nice_to = getenv("MUX_NICE") ? atoi(getenv("MUX_NICE")) : 10;
        char line[160];
        if (nice_to) {
            errno = 0;
            int rc = setpriority(PRIO_PROCESS, 0, nice_to);
            int now = getpriority(PRIO_PROCESS, 0);
            snprintf(line, sizeof(line), "receiver: priority nice %d %s (now %d)", nice_to,
                     rc == 0 ? "taken" : strerror(errno), now);
            lan_log(line, "", 0);
        }
    }
    stats_start();          /* CPUs, and where the time goes (ax-link.log) */
#ifdef RECEIVER_DEBUG_CODES
    {
        char d6[128];
        snprintf(d6, sizeof(d6), "D6: cpus=%d mask=0x%llx", cpus_allowed, (unsigned long long)cpu_mask);
        payload_debug_code(d6);
    }
#endif
    pin_thread(other_cpus_mask());   /* this thread and those it starts: all but the AX reader's CPU */
    lan_port_start();       /* 10.0.0.2 on the PS5's own Ethernet port */
    /* receiver 46: up to three of each, the second and third taking an
     * adapter only once the ones before them have theirs */
    usb_link_start_1();     /* serves the USB cable too, when one is plugged in */
    usb_link_start_2();
    usb_link_start_3();
    usb_link_start_4();
    ax_link_start_1();      /* and AX88179 Ethernet adapters, at 10.0.1.2, 10.0.5.2, 10.0.6.2, 10.0.10.2 */
    ax_link_start_2();
    ax_link_start_3();
    ax_link_start_4();
    rl_link_start_1();      /* and RTL8156/8157/8159 adapters: receiver 67 puts each chip on its own */
    rl_link_start_2();      /* 10.0.2.2 RTL8156/B, 10.0.3.2 RTL8157, 10.0.4.2 RTL8159, 10.0.11.2 4th */
    rl_link_start_3();      /* chip: the next free one) */
    rl_link_start_4();
    ncm_link_start_1();     /* universal CDC-NCM/ECM fallback, at 10.0.7.2, 10.0.8.2, 10.0.9.2, 10.0.12.2 */
    ncm_link_start_2();
    ncm_link_start_3();
    ncm_link_start_4();
    ghost_watch(server_sock);   /* receiver 78: this one quits should it lose the port */
    svc_start(getenv("MUX_SVC_PORT") ? atoi(getenv("MUX_SVC_PORT")) : SVC_PORT);   /* receiver 67: delete and Get logs on the PS5 itself (74: MUX_SVC_PORT for tests) */
    ftp_start(getenv("MUX_FTP_PORT") ? atoi(getenv("MUX_FTP_PORT")) : FTP_PORT);    /* receiver 77: FTP, in place of prospero_ftpd.elf */
    pkgs_start(getenv("MUX_STREAM_PORT") ? atoi(getenv("MUX_STREAM_PORT")) : STREAM_PORT);   /* receiver 81: pkgs streamed into the installer */
#ifdef RECEIVER_DEBUG_CODES
    payload_debug_code("D7: READY listening 9030");
#endif

    while (1) {
#ifndef RECEIVER_PAYLOAD
        extern int g_receiver_cleanup_complete;
        if (__atomic_load_n(&g_receiver_cleanup_complete, __ATOMIC_ACQUIRE)) {
            if (server_sock >= 0) close(server_sock);
            return 0;
        }
#endif
        if (lanes_parked()) {
            if (server_sock >= 0) {
                ghost_set_sock(-1);
                close(server_sock);
                server_sock = -1;
            }
            usleep(100000);
            continue;
        }
        if (server_sock < 0) {
            int s = socket(AF_INET, SOCK_STREAM, 0);
            if (s >= 0) {
                int opt = 1;
                setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
                if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(s, 32) == 0) {
                    server_sock = s;
                    ghost_set_sock(s);
                } else {
                    close(s);
                    usleep(100000);
                    continue;
                }
            } else {
                usleep(100000);
                continue;
            }
        }
        struct pollfd pfd = { .fd = server_sock, .events = POLLIN };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int *client_sock = malloc(sizeof(int));
        *client_sock = accept(server_sock, (struct sockaddr *)&client_addr, &client_len);
        if (*client_sock < 0) {
            if (!lanes_parked()) ghost_accept_failed(errno);
            free(client_sock);
            continue;
        }
        if ((ntohl(client_addr.sin_addr.s_addr) >> 24) != 127) live_peer = client_addr.sin_addr.s_addr;

        pthread_t tid;
        if (pthread_create(&tid, NULL, worker_thread, client_sock) != 0) {
            close(*client_sock);
            free(client_sock);
            continue;
        }
        pthread_detach(tid);
    }
    return 0;
}
#endif

/* ---- The lanes: three copies of each (receiver 46) ----------------------
 *
 * Each lane file keeps all its state in file-scope names, one adapter per
 * lane. lane_names.h (made by lane_names.py from the compiler's list of
 * those names) turns each into name_N for the copy being included: copy N
 * has its own state, threads, log and addresses, and the code is the same. */

/* rtl8157_hw.c's log: each RTL lane copy's threads point this at its own file */
static __thread void (*rtk_log_sink)(const char *line);
void rtk_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rtk_logf(const char *fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    size_t len = strlen(text);
    while (len && text[len - 1] == '\n') text[--len] = '\0';
    if (rtk_log_sink) rtk_log_sink(text);
    else printf("[rtl] %s\n", text);
}

/* Which copy drives which adapter. A copy claims the device it opens (by
 * bus and address, which a USB reset keeps); copy N > 1 of a lane only
 * once copies 1..N-1 hold theirs, so one adapter is always copy 1 (the
 * addresses people already use). A released claim stays its copy's for
 * LANE_GRACE_US, so an adapter coming back from a reset returns to it. */
enum { LANE_KIND_RTL, LANE_KIND_AX, LANE_KIND_BRIDGE, LANE_KIND_NCM, LANE_KINDS };
#define LANE_COPIES 4
#define LANE_GRACE_US 15000000ull
static struct {
    uint32_t key;
    const void *owner;
    int kind, n, held;
    uint64_t since_us;
} lane_claims[24];
static pthread_mutex_t lane_claim_lock = PTHREAD_MUTEX_INITIALIZER;
static int lane_held[LANE_KINDS][LANE_COPIES + 1];

/* any_order (receiver 67): a copy taking its own chip's adapter doesn't wait for the copies before it */
static int lane_claim_order(uint32_t key, int kind, int n, const void *owner, int any_order) {
    pthread_mutex_lock(&lane_claim_lock);
    uint64_t now = mono_us();
    int ok = 1, slot = -1, free_slot = -1;
    for (int i = 0; i < (int)(sizeof(lane_claims) / sizeof(lane_claims[0])); i++) {
        if (!lane_claims[i].owner) {
            if (free_slot < 0) free_slot = i;
            continue;
        }
        if (lane_claims[i].key != key || lane_claims[i].kind != kind) continue;   /* receiver 50: kinds never collide */
        slot = i;
        if (lane_claims[i].owner != owner &&
            (lane_claims[i].held || now - lane_claims[i].since_us < LANE_GRACE_US))
            ok = 0;                               /* another copy's, or kept for it a while */
    }
    for (int m = 1; ok && !any_order && m < n; m++)
        if (!lane_held[kind][m]) ok = 0;          /* the copies before this one first */
    if (ok) {
        for (int i = 0; i < (int)(sizeof(lane_claims) / sizeof(lane_claims[0])); i++)
            if (lane_claims[i].owner == owner && i != slot) lane_claims[i].owner = NULL;   /* one device a copy */
        if (slot < 0) slot = free_slot;
        if (slot < 0) ok = 0;
    }
    if (ok) {
        lane_claims[slot].key = key;
        lane_claims[slot].owner = owner;
        lane_claims[slot].kind = kind;
        lane_claims[slot].n = n;
        lane_claims[slot].held = 1;
        lane_claims[slot].since_us = now;
        lane_held[kind][n] = 1;
    }
    pthread_mutex_unlock(&lane_claim_lock);
    return ok;
}

__attribute__((unused)) static int lane_claim(uint32_t key, int kind, int n, const void *owner) {
    return lane_claim_order(key, kind, n, owner, 0);
}

/* Receiver 67: an RTL adapter's copy (and so its address) follows its chip,
 * so the same dongle always has the same address and the sender can't mix
 * them up: the RTL8156 family copy 1 (10.0.2.x), the RTL8157 copy 2
 * (10.0.3.x), the RTL8159 copy 3 (10.0.4.x). home is the copy for the
 * device's product ID (0: unknown, an OEM ID). Its home copy takes it at
 * once. Anything else (a second adapter of one kind, an OEM one) is a guest:
 * after LANE_GUEST_WAIT_US unclaimed (its home copy had the time), the
 * lowest free copy takes it. */
#define LANE_GUEST_WAIT_US 1500000ull
static struct {
    uint32_t key;
    uint64_t first_us, last_us;
} lane_pending[24];

__attribute__((unused)) static int lane_claim_home(uint32_t key, int kind, int n, const void *owner, int home) {
    if (home == n) return lane_claim_order(key, kind, n, owner, 1);   /* its own copy: no waiting */
    /* a guest: seen unclaimed long enough? */
    pthread_mutex_lock(&lane_claim_lock);
    uint64_t now = mono_us();
    int at = -1, free_at = -1, oldest = 0;
    for (int i = 0; i < (int)(sizeof(lane_pending) / sizeof(lane_pending[0])); i++) {
        if (lane_pending[i].key == key && lane_pending[i].first_us) at = i;
        if (!lane_pending[i].first_us && free_at < 0) free_at = i;
        if (lane_pending[i].last_us < lane_pending[oldest].last_us) oldest = i;
    }
    if (at < 0) {
        at = free_at >= 0 ? free_at : oldest;
        lane_pending[at].key = key;
        lane_pending[at].first_us = now;
    } else if (now - lane_pending[at].last_us > 10000000ull) {
        lane_pending[at].first_us = now;      /* gone a while (or nobody looked): the wait starts again */
    }
    lane_pending[at].last_us = now;
    int waited = now - lane_pending[at].first_us >= LANE_GUEST_WAIT_US;
    pthread_mutex_unlock(&lane_claim_lock);
    if (!waited) return 0;
    int ok = lane_claim(key, kind, n, owner);   /* the lowest free copy: the copies before this one hold theirs */
    if (ok) {
        pthread_mutex_lock(&lane_claim_lock);
        lane_pending[at].first_us = lane_pending[at].last_us = 0;
        pthread_mutex_unlock(&lane_claim_lock);
    }
    return ok;
}

/* The RTL lane copy for a product ID (receiver 67) */
__attribute__((unused)) static int lane_rtl_home(unsigned vendor, unsigned product) {
    if (vendor != 0x0bda) return 0;
    if (product == 0x8156) return 1;     /* RTL8156A/B/BG: 2.5 GbE */
    if (product == 0x8157) return 2;     /* RTL8157: 5 GbE */
    if (product == 0x815a) return 3;     /* RTL8159: 10 GbE */
    return 0;
}

__attribute__((unused)) static void lane_release(uint32_t key, const void *owner) {
    pthread_mutex_lock(&lane_claim_lock);
    for (int i = 0; i < (int)(sizeof(lane_claims) / sizeof(lane_claims[0])); i++)
        if (lane_claims[i].owner == owner && lane_claims[i].key == key && lane_claims[i].held) {
            lane_claims[i].held = 0;
            lane_claims[i].since_us = mono_us();
            lane_held[lane_claims[i].kind][lane_claims[i].n] = 0;
        }
    pthread_mutex_unlock(&lane_claim_lock);
}

/* receiver 79+rtl8159 hardening: 1 when one of this receiver's lanes holds
 * the device (any kind), so a lane that finds a device busy (EBUSY) can tell
 * its sibling's adapter from one another program has open */
__attribute__((unused)) static int lane_key_claimed(uint32_t key) {
    int held = 0;
    pthread_mutex_lock(&lane_claim_lock);
    for (int i = 0; i < (int)(sizeof(lane_claims) / sizeof(lane_claims[0])); i++)
        if (lane_claims[i].owner && lane_claims[i].held && lane_claims[i].key == key) held = 1;
    pthread_mutex_unlock(&lane_claim_lock);
    return held;
}

#if defined(__FreeBSD__) && __has_include(<dev/usb/usb_ioctl.h>)
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
/* bus and address (a USB reset keeps them). Receiver 50: the address comes
 * from the ugen name (/dev/ugenBUS.ADDR). The PS5 reports udi_addr 0 for
 * every device (and "port 0 of hub 0"), so the old key was just the bus:
 * the bridge and a Realtek dongle on one bus, or the AX88179 and a Realtek
 * dongle on the other, came out the same, and whichever lane looked first
 * kept the other's adapter. */
__attribute__((unused)) static uint32_t lane_port_key(int fd, int bus, int addr) {
    if (addr <= 0 || addr > 0xff) {
        struct usb_device_info info;
        memset(&info, 0, sizeof(info));
        if (ioctl(fd, USB_GET_DEVICEINFO, &info) == 0 && info.udi_addr) addr = info.udi_addr;
    }
    return ((uint32_t)(bus & 0xff) << 16) | ((uint32_t)addr & 0xff);
}
#endif

#define LANE_CAT3(a, n) a##_##n
#define LANE_CAT2(a, n) LANE_CAT3(a, n)
#define LANE_RENAME(a) LANE_CAT2(a, LANE_N)
#ifndef LANE_NAMES_GEN       /* lane_names.py compiles copy 1 alone, unrenamed, to list the names */
#include "lane_names.h"
#endif

#define LANE_N 1
#include "usb_link.c"
#include "ax_link.c"
#include "rtl_link.c"
#include "ncm_link.c"
#undef LANE_N
#ifndef LANE_NAMES_GEN
#define LANE_N 2
#include "usb_link.c"
#include "ax_link.c"
#include "rtl_link.c"
#include "ncm_link.c"
#undef LANE_N
#define LANE_N 3
#include "usb_link.c"
#include "ax_link.c"
#include "rtl_link.c"
#include "ncm_link.c"
#undef LANE_N
#define LANE_N 4
#include "usb_link.c"
#include "ax_link.c"
#include "rtl_link.c"
#include "ncm_link.c"
#undef LANE_N
#endif

#include "slipstream.c"     /* receiver 77: the M.2's fast mode, once a boot */
#include "pkg_stream.c"     /* receiver 81: a pkg streamed into Sony's installer */
#include "ftp_server.c"     /* receiver 77: FTP on 2122 */
#include "ghost_guard.c"    /* receiver 78: never two receivers */
#include "svc_port.c"       /* receiver 67: fast delete and Get logs, TCP 9031 */
#include "prefix_spare.c"    /* receiver 80: a ready-made Wine prefix */
