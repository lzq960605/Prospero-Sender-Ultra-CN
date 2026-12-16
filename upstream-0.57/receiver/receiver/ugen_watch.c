/*
 * ugen_watch.c — continuous USB plug-event watcher for PS5 homebrew
 * (Prospero). Companion to ugen_recon.c.
 *
 * Why this exists: ugen_recon takes a one-shot snapshot of /dev. A device
 * that enumerates briefly, drops, and re-enumerates under a different
 * VID/PID (two-stage firmware load — common on USB bridge chips), or that
 * only enumerates for a few hundred ms before link training fails, is
 * invisible to a snapshot taken after the fact. This payload instead:
 *
 *   1. Takes a baseline inventory of ALL /dev entries (not just ugen* —
 *      a device claimed by a built-in Prospero driver may surface as
 *      cd*, da*, tty*, cua*, umodem* etc. instead of a ugen node).
 *   2. Polls /dev every POLL_MS for WATCH_SECONDS, logging every ADD and
 *      REMOVE with a millisecond timestamp relative to watcher start.
 *   3. On an ADD of a ugen* node: immediately probes it with
 *      USB_GET_DEVICE_DESC (the ioctl proven to work on retail Prospero),
 *      dumps the full config descriptors once, then re-probes the bare
 *      descriptor at +1s and +5s — a VID/PID that changes between the
 *      probes is the signature of two-stage enumeration.
 *   4. Emits a heartbeat every 5s so a silent log means "nothing
 *      happened", not "the watcher died".
 *
 * Intended use: start the watcher with the bridge UNPLUGGED, then plug
 * the bridge in and watch which layer it dies at:
 *   - No ADD at all, ever          -> host never saw the device:
 *                                      electrical / link-training /
 *                                      power layer, before enumeration.
 *   - ADD then REMOVE within ~1s   -> enumeration started, then dropped:
 *                                      training fallback, reset loop, or
 *                                      firmware-stage disconnect.
 *   - ADD, VID/PID changes at +1s  -> two-stage device; your sender must
 *     or +5s                         wait for stage 2, not grab stage 1.
 *   - ADD under a non-ugen name    -> a built-in driver claimed it; it
 *                                      exists, just not where you looked.
 *   - ADD stable, descriptor reads -> device IS detected; the problem is
 *     fine                           in your sender's scan, not the OS.
 *
 * Safety: strictly non-destructive, same as ugen_recon. Descriptor reads
 * only — never detaches drivers, never claims interfaces, never sets a
 * configuration. Mounted storage stays mounted.
 *
 * Build:  make -f Makefile.watch   (needs PS5_PAYLOAD_SDK set)
 * Run:    send ugen_watch.elf to the ELF loader (port 9021) with
 *         pc_listener.py running on the PC, bridge unplugged; then plug
 *         the bridge in. Log fallback: /data/ugen_watch.log.
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/time.h>

#include <netinet/in.h>
#include <arpa/inet.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

/* ---- config: edit to match your LAN ---------------------------------- */
#define PC_IP   "192.168.1.100"   /* PC running pc_listener.py */
#define PC_PORT 9030              /* exfil port (9021 is the ELF loader) */
#define LOG_PATH "/data/prospero-sender/ugen-watch.log"   /* Get logs fetches it */
/* ---------------------------------------------------------------------- */

#define WATCH_SECONDS 180         /* total watch window */
#define POLL_MS       100         /* /dev scan interval */
#define MAX_ENTRIES   1024
#define NAME_LEN      64
#define FULL_DESC_CAP 8192
#define MAX_PENDING   32

static int g_sock = -1;
static int g_logfd = -1;
static struct timespec g_t0;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)(ts.tv_sec - g_t0.tv_sec) * 1000L +
           (long)(ts.tv_nsec - g_t0.tv_nsec) / 1000000L;
}

static const char *errno_name(int e) {
    switch (e) {
    case 1:  return "EPERM";
    case 2:  return "ENOENT";
    case 6:  return "ENXIO";
    case 13: return "EACCES";
    case 25: return "ENOTTY";
    default: return "?";
    }
}

/* Log to socket (if connected) and always to the /data log file. */
static void emit(const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;

    if (g_sock >= 0) {
        int off = 0;
        while (off < n) {
            ssize_t w = send(g_sock, buf + off, (size_t)(n - off), 0);
            if (w <= 0) break;
            off += (int)w;
        }
    }
    if (g_logfd >= 0) {
        int off = 0;
        while (off < n) {
            ssize_t w = write(g_logfd, buf + off, (size_t)(n - off));
            if (w <= 0) break;
            off += (int)w;
        }
    }
}

static void hex_dump(const uint8_t *p, size_t len) {
    char line[80];
    size_t i, o = 0;
    for (i = 0; i < len; i++) {
        o += (size_t)snprintf(line + o, sizeof(line) - o, "%02x ", p[i]);
        if ((i + 1) % 16 == 0 || i + 1 == len) {
            line[o] = '\0';
            emit("    %s\n", line);
            o = 0;
        }
    }
}

static int name_is_ugen(const char *name) {
    return strncmp(name, "ugen", 4) == 0;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

/* Non-blocking connect with a 5s timeout; -1 on failure. */
static int connect_back(void) {
    struct sockaddr_in sa;
    int fd, flags, rc;
    fd_set wfds;
    struct timeval tv;
    socklen_t slen;
    int soerr;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(PC_PORT);
    sa.sin_addr.s_addr = inet_addr(PC_IP);

    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    rc = select(fd + 1, NULL, &wfds, NULL, &tv);
    if (rc <= 0) {
        close(fd);
        return -1;
    }
    slen = sizeof(soerr);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) < 0 || soerr != 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, flags); /* back to blocking for simple send() */
    return fd;
}

/* Probe one ugen node. full_dump=1 also dumps all config descriptors
 * (first sighting); full_dump=0 reads only the device descriptor
 * (scheduled re-probes — cheap, and enough to spot a VID/PID change). */
static void probe_node(const char *path, int full_dump) {
    int fd;
    struct usb_device_descriptor dd;

    fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        emit("  [t=%ld] probe %s: open failed errno=%d (%s)\n",
             now_ms(), path, errno, errno_name(errno));
        return;
    }

    memset(&dd, 0, sizeof(dd));
    if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0) {
        emit("  [t=%ld] probe %s: USB_GET_DEVICE_DESC failed errno=%d (%s)\n",
             now_ms(), path, errno, errno_name(errno));
        close(fd);
        return;
    }

    emit("  [t=%ld] probe %s: VID=0x%04x PID=0x%04x bcdUSB=0x%04x "
         "class=%02x/%02x/%02x ep0max=%u bNumConfigurations=%u%s\n",
         now_ms(), path,
         UGETW(dd.idVendor), UGETW(dd.idProduct), UGETW(dd.bcdUSB),
         dd.bDeviceClass, dd.bDeviceSubClass, dd.bDeviceProtocol,
         dd.bMaxPacketSize, dd.bNumConfigurations,
         full_dump ? "" : " (re-probe)");
    /* Reading the descriptor back:
     *   bcdUSB 0x0200        -> the DEVICE itself is USB 2.0 max; no port
     *                           or cable change will ever make it faster.
     *   bcdUSB >= 0x0300      -> device is SuperSpeed-capable.
     *   bulk endpoint wMaxPacketSize in the config dump: 512 = negotiated
     *   Hi-Speed, 1024 = negotiated SuperSpeed. That pair separates
     *   "device can't" from "link didn't train". */

    {
        /* The speed the link actually trained at: 2 = high (USB 2.0), 4 = super (USB 3). */
        struct usb_device_info di;
        static const char *speeds[] = {"low", "full", "high", "variable", "super", "super+"};
        memset(&di, 0, sizeof(di));
        if (ioctl(fd, USB_GET_DEVICEINFO, &di) == 0)
            emit("    speed: %s (%u), bus %u addr %u\n",
                 di.udi_speed < 6 ? speeds[di.udi_speed] : "?", di.udi_speed, di.udi_bus, di.udi_addr);
    }
    if (full_dump) {
        /* FreeBSD's ioctls: the current configuration's descriptors, with
         * each bulk endpoint's wMaxPacketSize (512 = USB 2.0, 1024 = USB 3). */
        static uint8_t blob[FULL_DESC_CAP];
        struct usb_gen_descriptor ugd;
        memset(&ugd, 0, sizeof(ugd));
        ugd.ugd_data = blob;
        ugd.ugd_maxlen = sizeof(blob);
        ugd.ugd_config_index = USB_UNCONFIG_INDEX;
        if (ioctl(fd, USB_GET_FULL_DESC, &ugd) != 0) {
            emit("    config: USB_GET_FULL_DESC errno=%d (%s)\n", errno, errno_name(errno));
        } else {
            size_t len = ugd.ugd_actlen ? ugd.ugd_actlen : sizeof(blob), at;
            for (at = 0; at + 2 <= len && blob[at] >= 2; at += blob[at]) {
                if (blob[at + 1] == UDESC_INTERFACE && at + 8 <= len)
                    emit("    interface %u alt %u: class %02x/%02x/%02x, %u endpoints\n", blob[at + 2],
                         blob[at + 3], blob[at + 5], blob[at + 6], blob[at + 7], blob[at + 4]);
                else if (blob[at + 1] == UDESC_ENDPOINT && at + 6 <= len)
                    emit("      ep%02x type %u maxpacket %u\n", blob[at + 2], blob[at + 3] & 3,
                         blob[at + 4] | (blob[at + 5] << 8));
            }
            emit("    config descriptors (%u bytes):\n", (unsigned)len);
            hex_dump(blob, len);
        }
    }

    close(fd);
}

/* ---- /dev snapshot diffing ------------------------------------------- */

typedef struct {
    int n;
    char names[MAX_ENTRIES][NAME_LEN];
} snapshot_t;

static int scan_dev(snapshot_t *snap) {
    DIR *d;
    struct dirent *de;

    snap->n = 0;
    d = opendir("/dev");
    if (!d) return -1;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (snap->n < MAX_ENTRIES) {
            snprintf(snap->names[snap->n], NAME_LEN, "%s", de->d_name);
            snap->n++;
        }
    }
    closedir(d);
    qsort(snap->names, (size_t)snap->n, NAME_LEN, cmp_str);
    return 0;
}

static int snap_contains(const snapshot_t *snap, const char *name) {
    int i;
    for (i = 0; i < snap->n; i++)
        if (strcmp(snap->names[i], name) == 0) return 1;
    return 0;
}

static int count_ugen(const snapshot_t *snap) {
    int i, c = 0;
    for (i = 0; i < snap->n; i++)
        if (name_is_ugen(snap->names[i])) c++;
    return c;
}

/* Scheduled descriptor re-probes for freshly added ugen nodes. */
typedef struct {
    char path[NAME_LEN + 8];
    long due_ms[2];               /* +1s and +5s after first sighting */
    int stage;                    /* next due index, 2 = done */
} pending_t;

static pending_t g_pending[MAX_PENDING];
static int g_npending = 0;

static void schedule_reprobes(const char *path) {
    pending_t *p;
    if (g_npending >= MAX_PENDING) return;
    p = &g_pending[g_npending++];
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->due_ms[0] = now_ms() + 1000;
    p->due_ms[1] = now_ms() + 5000;
    p->stage = 0;
}

int main(void) {
    static snapshot_t prev, cur;
    long deadline, last_heartbeat;

    clock_gettime(CLOCK_MONOTONIC, &g_t0);

    (void)connect_back; g_sock = -1;   /* log file only: Get logs fetches it */
    g_logfd = open(LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    emit("=== ugen_watch start (window %ds, poll %dms) ===\n",
         WATCH_SECONDS, POLL_MS);
    emit("exfil socket: %s\n", g_sock >= 0 ? "connected" : "not connected");
    emit("Start with the bridge UNPLUGGED, then plug it in during the "
         "window. Try each port/cable variant in separate runs.\n");

    if (scan_dev(&prev) != 0) {
        emit("/dev opendir failed errno=%d (%s)\n", errno, errno_name(errno));
        goto done;
    }
    emit("baseline: %d /dev entries, %d ugen nodes\n",
         prev.n, count_ugen(&prev));
    {
        int i;
        for (i = 0; i < prev.n; i++) {
            if (name_is_ugen(prev.names[i])) {
                char path[NAME_LEN + 8];
                snprintf(path, sizeof(path), "/dev/%s", prev.names[i]);
                probe_node(path, 0);
            }
        }
    }

    deadline = (long)WATCH_SECONDS * 1000L;
    last_heartbeat = 0;

    while (now_ms() < deadline) {
        int i, changed = 0;

        if (scan_dev(&cur) == 0) {
            /* additions */
            for (i = 0; i < cur.n; i++) {
                if (!snap_contains(&prev, cur.names[i])) {
                    changed = 1;
                    emit("[t=%ld] ADD /dev/%s%s\n", now_ms(), cur.names[i],
                         name_is_ugen(cur.names[i]) ? " (ugen)" : "");
                    if (name_is_ugen(cur.names[i])) {
                        char path[NAME_LEN + 8];
                        snprintf(path, sizeof(path), "/dev/%s", cur.names[i]);
                        probe_node(path, 1);
                        schedule_reprobes(path);
                    }
                }
            }
            /* removals */
            for (i = 0; i < prev.n; i++) {
                if (!snap_contains(&cur, prev.names[i])) {
                    changed = 1;
                    emit("[t=%ld] REMOVE /dev/%s\n", now_ms(), prev.names[i]);
                }
            }
            prev = cur;
        }

        /* due re-probes */
        {
            int i2;
            long t = now_ms();
            for (i2 = 0; i2 < g_npending; i2++) {
                pending_t *p = &g_pending[i2];
                while (p->stage < 2 && t >= p->due_ms[p->stage]) {
                    /* only probe if the node is still there */
                    const char *base = strrchr(p->path, '/');
                    base = base ? base + 1 : p->path;
                    if (snap_contains(&prev, base))
                        probe_node(p->path, 0);
                    else
                        emit("  [t=%ld] re-probe %s skipped: node gone\n",
                             t, p->path);
                    p->stage++;
                }
            }
        }

        if (!changed && now_ms() - last_heartbeat >= 5000) {
            last_heartbeat = now_ms();
            emit("[t=%ld] alive: %d /dev entries, %d ugen nodes\n",
                 last_heartbeat, prev.n, count_ugen(&prev));
        }

        usleep(POLL_MS * 1000);
    }

done:
    emit("=== ugen_watch done ===\n");
    if (g_logfd >= 0) close(g_logfd);
    if (g_sock >= 0) close(g_sock);
    return 0;
}
