/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The receiver's USB lane: the same packets as port 9030, over a USB
 * host-to-host bridge cable (Prolific PL27A1, USB 3.0; or PL25A1, USB 2.0)
 * between the PC and the PS5. Both ends are USB hosts; the cable's bridge
 * chip is a device to each and passes bulk data across.
 *
 * Included by mux_receiver.c (one file to build). Untested on a PS5: every
 * step logs to USB_LOG so a first run shows where it stops. The PS5 side
 * uses FreeBSD's ugen interface: /dev/ugenB.D for the device's control
 * requests and descriptors, /dev/usb/B.D.E for endpoint E's data. A payload
 * may not be allowed to open them; netprobe checks that first.
 *
 * Every two seconds a thread looks for the cable among /dev/ugen*. Once
 * found, it reads whole frames from the bulk IN endpoint and hands them to
 * the frame pump's writers (mux_receiver.c, receiver 31: one writer capped
 * the cable at what the PS5's storage takes from one writer, about 130 MB/s
 * with 1 MB pieces); their one-byte answers go back on the bulk OUT
 * endpoint in the frames' order, as the TCP lane's do. The reads are a
 * multiple of 1024 bytes, so a USB packet never overruns one; the sender
 * pads frames that end on a packet boundary (USB_PAD_UNIT), so a read never
 * waits for data that isn't coming.
 *
 * PL27A1 setup follows Linux's plusb driver: a vendor request 3 setting
 * the "QuickLink" feature bits (suspend enable, reset both directions,
 * peer enable). Its errors are logged, not fatal.
 */
#if defined(__FreeBSD__) && !defined(MUX_NO_USB) && __has_include(<dev/usb/usb_ioctl.h>)
#include <dirent.h>
#include <stdarg.h>
#include <time.h>
#include <poll.h>
#include "lane_park.h"      /* 0.44: the lanes let go of USB while the app is minimised */
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

/* Receiver 46: included up to three times (LANE_N 1..3, names renamed per
 * copy: lane_names.h): copy N serves the Nth bridge cable, logging to
 * usb-link.log, usb-link-2.log, usb-link-3.log. */
#ifndef LANE_N
#define LANE_N 1
#endif
#define USB_LOG (LANE_N == 1 ? "/data/prospero-sender/usb-link.log" : LANE_N == 2 ? \
                 "/data/prospero-sender/usb-link-2.log" : LANE_N == 3 ? \
                 "/data/prospero-sender/usb-link-3.log" : "/data/prospero-sender/usb-link-4.log")
#define PL_VENDOR 0x067B
#define PL_S_EN (1 << 7)
#define PL_RESET_OUT (1 << 4)
#define PL_RESET_IN (1 << 3)
#define PL_PEER_E (1 << 0)
#define USB_READ_SIZE (1024 * 1024)               /* a multiple of 1024 */
/* USB_FS (receiver 34): BR_RX_N bulk IN transfers always queued, as the
 * RTL8157 lane does; one plain read() at a time left the cable idle
 * between reads, 147 MB/s with 99% of the time in read() (2026-10-24) */
#define BR_RX_N    16
#define BR_RX_N_S  "16"
#define BR_RX_SIZE (128 * 1024)   /* v2: 128 KB (2 MB/cable vs 4 MB; halves kernel USB DMA contention) */
#define BR_TX_N    1      /* one at a time: answers stay in order, even when one is sent again */
#define BR_TX_SIZE 4096
#define BR_USB_ERR_CANCELLED 5
#define USB_BUF_SIZE (MAX_CHUNK_SIZE + 2 * 65536)  /* one whole frame and then some */

static FILE *usb_log_file;

static void usb_log(const char *format, ...) {
    if (!usb_log_file) usb_log_file = fopen(USB_LOG, "a");
    FILE *out = usb_log_file ? usb_log_file : stdout;
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&now));
    fprintf(out, "%s ", stamp);
    va_list args;
    va_start(args, format);
    vfprintf(out, format, args);
    va_end(args);
    fputc('\n', out);
    fflush(out);
}

typedef struct {
    int bus, addr, iface, in_ep, out_ep;
    int ctrl_fd, in_fd, out_fd;
    /* the stream read from the IN endpoint */
    uint8_t *buf;
    size_t have, used;
    size_t read_size;            /* what one read() asks for */
    unsigned zero_reads;         /* empty transfers in a row */
    int last_bus, last_addr;     /* where the cable was when it was last reset */
    /* USB_FS: the transfers on ctrl_fd (fs = 1), or the plain endpoint files */
    int fs;
    uint32_t rx_sz;              /* v2: active USB_FS RX buffer size (128 KB, steps down to 64 KB on ENOMEM) */
    uint8_t *rx_buf[BR_RX_N];
    int rx_busy[BR_RX_N], rx_done[BR_RX_N], rx_status[BR_RX_N];
    uint32_t rx_got[BR_RX_N];
    unsigned rx_next;            /* the transfer the stream reads from next */
    size_t rx_at;                /* how far into it */
    int clear_rx;                /* the next RX start clears the endpoint (after an error) */
    uint8_t tx_buf[BR_TX_N][BR_TX_SIZE];
    uint32_t tx_len[BR_TX_N];
    int tx_busy[BR_TX_N], clear_tx;
    /* answers waiting to go out: the writers add, the reader thread sends */
    pthread_mutex_t ack_lock;
    uint8_t ack_pending[65536];
    size_t ack_have;
    int wake[2];
    uint32_t port_key;           /* receiver 46: the USB port it's on (lane_claim) */
} usb_state_t;

static const char usb_claim_owner = 0;   /* its address names this copy in lane_claim() */

static struct usb_fs_endpoint br_ep[BR_RX_N + BR_TX_N];
static void *br_ptr[BR_RX_N + BR_TX_N][1];
static uint32_t br_len[BR_RX_N + BR_TX_N][1];

/* For the 5-second line (receiver 31) */
static uint64_t usb_st_reads, usb_st_read_bytes, usb_st_read_us, usb_st_acks, usb_st_ack_us;
static uint64_t usb_st_rx_err, usb_st_tx_err, usb_st_zero;
static int usb_st_fs;     /* the lane reads with USB_FS (1) or plain read() (0) */
static pump_t usb_pump_stats;
static volatile int usb_lane_up;
static int usb_verbose = 1;          /* 0 while the cable sits unused: its open steps aren't logged each time */

static int is_bridge(unsigned vendor, unsigned product) {
    return vendor == PL_VENDOR && (product == 0x27A1 || product == 0x25A1);
}

/* Bulk IN and OUT endpoint numbers from the current configuration. */
static int find_endpoints(usb_state_t *u) {
    uint8_t desc[1024];
    struct usb_gen_descriptor ugd;
    memset(&ugd, 0, sizeof(ugd));
    ugd.ugd_data = desc;
    ugd.ugd_maxlen = sizeof(desc);
    ugd.ugd_config_index = USB_UNCONFIG_INDEX;   /* FreeBSD's ugen: the current configuration */
    if (ioctl(u->ctrl_fd, USB_GET_FULL_DESC, &ugd) < 0) {
        usb_log("USB_GET_FULL_DESC failed: errno %d", errno);
        return -1;
    }
    size_t len = ugd.ugd_actlen ? ugd.ugd_actlen : sizeof(desc);
    /* The chip is composite (an HID interface beside the data one): the bulk
     * IN and OUT pair of one interface. */
    int iface = -1, in_ep = -1, out_ep = -1;
    u->in_ep = u->out_ep = u->iface = -1;
    for (size_t at = 0; at + 2 <= len && desc[at] >= 2; at += desc[at]) {
        if (desc[at + 1] == UDESC_INTERFACE && at + 3 <= len) {
            if (in_ep >= 0 && out_ep >= 0) break;
            iface = desc[at + 2];
            in_ep = out_ep = -1;
            continue;
        }
        if (desc[at + 1] != UDESC_ENDPOINT || at + 4 > len) continue;
        int address = desc[at + 2], attributes = desc[at + 3];
        if ((attributes & 3) != UE_BULK) continue;
        if ((address & UE_DIR_IN) && in_ep < 0) in_ep = address & UE_ADDR;
        if (!(address & UE_DIR_IN) && out_ep < 0) out_ep = address & UE_ADDR;
    }
    if (in_ep >= 0 && out_ep >= 0) {
        u->iface = iface;
        u->in_ep = in_ep;
        u->out_ep = out_ep;
    }
    if (usb_verbose || u->in_ep < 0 || u->out_ep < 0)
        usb_log("data interface %d: bulk IN %d, OUT %d", u->iface, u->in_ep, u->out_ep);
    return u->in_ep >= 0 && u->out_ep >= 0 ? 0 : -1;
}

static void quicklink_reset(usb_state_t *u) {
    struct usb_ctl_request req;
    memset(&req, 0, sizeof(req));
    req.ucr_request.bmRequestType = UT_READ_VENDOR_DEVICE;
    req.ucr_request.bRequest = 3;
    USETW(req.ucr_request.wValue, PL_S_EN | PL_RESET_OUT | PL_RESET_IN | PL_PEER_E);
    USETW(req.ucr_request.wIndex, 0);
    USETW(req.ucr_request.wLength, 0);
    if (ioctl(u->ctrl_fd, USB_DO_REQUEST, &req) < 0)
        usb_log("QuickLink reset request failed: errno %d (carrying on)", errno);
    else if (usb_verbose)
        usb_log("QuickLink reset request done");
}


/* ---- USB_FS on the bridge (receiver 34) ---------------------------------- */

static int br_rx_start(usb_state_t *u, unsigned slot) {
    struct usb_fs_endpoint *ep = &br_ep[slot];
    br_ptr[slot][0] = u->rx_buf[slot];
    br_len[slot][0] = u->rx_sz ? u->rx_sz : BR_RX_SIZE;
    ep->ppBuffer = br_ptr[slot];
    ep->pLength = br_len[slot];
    ep->nFrames = 1;
    ep->aFrames = 0;
    ep->flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK | (u->clear_rx ? USB_FS_FLAG_CLEAR_STALL : 0);
    u->clear_rx = 0;
    ep->timeout = 0;
    ep->status = 0;
    struct usb_fs_start start = {(uint8_t)slot};
    if (ioctl(u->ctrl_fd, USB_FS_START, &start) < 0) {
        usb_log("USB_FS_START of RX transfer %u failed: errno %d", slot, errno);
        return -1;
    }
    u->rx_busy[slot] = 1;
    u->rx_done[slot] = 0;
    return 0;
}

static int br_tx_start(usb_state_t *u, unsigned t) {
    unsigned i = BR_RX_N + t;
    struct usb_fs_endpoint *ep = &br_ep[i];
    br_ptr[i][0] = u->tx_buf[t];
    br_len[i][0] = u->tx_len[t];
    ep->ppBuffer = br_ptr[i];
    ep->pLength = br_len[i];
    ep->nFrames = 1;
    ep->aFrames = 0;
    ep->flags = USB_FS_FLAG_FORCE_SHORT | (u->clear_tx ? USB_FS_FLAG_CLEAR_STALL : 0);
    u->clear_tx = 0;
    ep->timeout = 5000;
    ep->status = 0;
    struct usb_fs_start start = {(uint8_t)i};
    if (ioctl(u->ctrl_fd, USB_FS_START, &start) < 0) {
        usb_log("USB_FS_START of an answer transfer failed: errno %d", errno);
        return -1;
    }
    u->tx_busy[t] = 1;
    return 0;
}

/* Every transfer that ended: -1 when the session is gone */
static int br_reap(usb_state_t *u) {
    for (;;) {
        struct usb_fs_complete done = {0};
        if (ioctl(u->ctrl_fd, USB_FS_COMPLETE, &done) < 0) return errno == EBUSY ? 0 : -1;
        unsigned i = done.ep_index;
        struct usb_fs_endpoint *ep = &br_ep[i];
        if (i < BR_RX_N) {
            u->rx_busy[i] = 0;
            u->rx_done[i] = 1;
            u->rx_status[i] = ep->status;
            u->rx_got[i] = ep->status ? 0 : br_len[i][0];
            if (ep->status == BR_USB_ERR_CANCELLED) return -1;
        } else if (i < BR_RX_N + BR_TX_N) {
            unsigned t = i - BR_RX_N;
            u->tx_busy[t] = 0;
            if (ep->status && ep->status != BR_USB_ERR_CANCELLED) {
                /* the same answers again, the endpoint cleared first: an answer lost is a send stuck */
                usb_st_tx_err++;
                if (usb_st_tx_err <= 8) usb_log("an answer transfer ended with USB error %d: sent again", ep->status);
                u->clear_tx = 1;
                if (br_tx_start(u, t) < 0) return -1;
            } else {
                u->tx_len[t] = 0;
            }
        }
    }
}

/* Answers queued by the writers, into a free TX transfer */
static int br_flush_answers(usb_state_t *u) {
    for (unsigned t = 0; t < BR_TX_N; t++) {
        if (u->tx_busy[t]) continue;
        pthread_mutex_lock(&u->ack_lock);
        size_t n = u->ack_have < BR_TX_SIZE ? u->ack_have : BR_TX_SIZE;
        if (n) {
            memcpy(u->tx_buf[t], u->ack_pending, n);
            memmove(u->ack_pending, u->ack_pending + n, u->ack_have - n);
            u->ack_have -= n;
        }
        pthread_mutex_unlock(&u->ack_lock);
        if (!n) return 0;
        u->tx_len[t] = (uint32_t)n;
        if (br_tx_start(u, t) < 0) return -1;
        usb_st_acks += n;
    }
    return 0;
}

/* The writers' answers: queued for the reader thread, which owns USB_FS */
static void br_answers(usb_state_t *u, const uint8_t *acks, size_t n) {
    pthread_mutex_lock(&u->ack_lock);
    if (u->ack_have + n <= sizeof(u->ack_pending)) {
        memcpy(u->ack_pending + u->ack_have, acks, n);
        u->ack_have += n;
    } else {
        usb_log("answers overflowed their queue: the send will stop (and the cable be reopened)");
    }
    pthread_mutex_unlock(&u->ack_lock);
    uint8_t one = 1;
    if (write(u->wake[1], &one, 1) < 0) { /* the reader is awake anyway */ }
}

/* The stream: the RX transfers' data in the order they were queued */
static int br_read_stream(void *ctx, void *out, size_t len) {
    usb_state_t *u = ctx;
    uint8_t *dst = out;
    while (len) {
        if (br_flush_answers(u) < 0) return -1;
        unsigned slot = u->rx_next;
        if (!u->rx_done[slot]) {
            if (br_reap(u) < 0) {
                usb_log("the cable's USB_FS session ended");
                return -1;
            }
            if (u->rx_done[slot]) continue;
            if (lanes_parked()) return -1;    /* 0.44: the app is minimised: the lane lets go of the cable */
            struct pollfd p[2] = {{u->ctrl_fd, POLLIN, 0}, {u->wake[0], POLLIN, 0}};
            uint64_t t0 = mono_us();
            int r = poll(p, 2, 200);          /* 0.44: 200 ms (was 1000), to see a park soon */
            usb_st_read_us += mono_us() - t0;
            if (r > 0 && (p[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
                usb_log("the cable went away (poll)");
                return -1;
            }
            if (r > 0 && (p[1].revents & POLLIN)) {
                uint8_t drain[64];
                while (read(u->wake[0], drain, sizeof(drain)) > 0) {}
            }
            continue;
        }
        if (u->rx_status[slot]) {
            /* Lost data: the stream skips to the next piece (frame pump), the
             * sender's answer timeout resends what went */
            usb_st_rx_err++;
            if (usb_st_rx_err <= 8) usb_log("a cable read ended with USB error %d: its data is lost", u->rx_status[slot]);
            u->clear_rx = 1;
        }
        size_t have = u->rx_got[slot] - u->rx_at;
        if (have) {
            size_t take = have < len ? have : len;
            memcpy(dst, u->rx_buf[slot] + u->rx_at, take);
            u->rx_at += take;
            dst += take;
            len -= take;
            if (u->rx_at < u->rx_got[slot]) continue;
        }
        /* this transfer is used up: back in the queue, the next one */
        if (u->rx_got[slot]) {
            usb_st_reads++;
            usb_st_read_bytes += u->rx_got[slot];
        } else if (!u->rx_status[slot] && ++usb_st_zero % 1000 == 0) {
            usleep(1000);    /* empty transfers back to back: don't spin */
        }
        u->rx_at = 0;
        u->rx_done[slot] = 0;
        if (br_rx_start(u, slot) < 0) return -1;
        u->rx_next = (slot + 1) % BR_RX_N;
    }
    return 0;
}

static int br_fs_setup(usb_state_t *u) {
    struct usb_fs_init init;
    memset(&init, 0, sizeof(init));
    memset(br_ep, 0, sizeof(br_ep));
    /* v2: try BR_RX_SIZE (128 KB), stepping down to 64 KB on ENOMEM so multiple
     * bridge cables / 10 GbE dongles never silently fall back to slow plain read() */
    uint32_t try_sz = BR_RX_SIZE;
retry_fs:
    memset(&init, 0, sizeof(init));
    memset(br_ep, 0, sizeof(br_ep));
    init.pEndpoints = br_ep;
    init.ep_index_max = BR_RX_N + BR_TX_N;
    if (ioctl(u->ctrl_fd, USB_FS_INIT, &init) < 0) {
        usb_log("USB_FS_INIT failed: errno %d (plain reads instead)", errno);
        return -1;
    }
    for (unsigned i = 0; i < BR_RX_N + BR_TX_N; i++) {
        int rx = i < BR_RX_N;
        struct usb_fs_open op;
        memset(&op, 0, sizeof(op));
        op.max_bufsize = rx ? try_sz : BR_TX_SIZE;
        op.max_frames = 1;
        op.ep_index = (uint8_t)i;
        op.ep_no = (uint8_t)(rx ? (u->in_ep | UE_DIR_IN) : u->out_ep);
        if (ioctl(u->ctrl_fd, USB_FS_OPEN, &op) < 0) {
            int oerr = errno;
            struct usb_fs_uninit un = {0};
            ioctl(u->ctrl_fd, USB_FS_UNINIT, &un);
            if (rx && oerr == ENOMEM && try_sz > (64u * 1024u)) {
                try_sz >>= 1;
                usb_log("USB_FS_OPEN ENOMEM at %u KB: retrying bridge RX at %u KB",
                        (try_sz << 1) >> 10, try_sz >> 10);
                goto retry_fs;
            }
            usb_log("USB_FS_OPEN of %s transfer %u failed: errno %d (plain reads instead)", rx ? "a cable read" : "an answer",
                    i, oerr);
            return -1;
        }
    }
    u->rx_sz = try_sz;
    for (unsigned i = 0; i < BR_RX_N; i++) {
        if (!u->rx_buf[i]) u->rx_buf[i] = malloc(BR_RX_SIZE);
        if (!u->rx_buf[i]) {
            usb_log("out of memory for the cable's reads");
            struct usb_fs_uninit un = {0};
            ioctl(u->ctrl_fd, USB_FS_UNINIT, &un);
            return -1;
        }
    }
    memset(u->rx_busy, 0, sizeof(u->rx_busy));
    memset(u->rx_done, 0, sizeof(u->rx_done));
    memset(u->tx_busy, 0, sizeof(u->tx_busy));
    u->rx_next = 0;
    u->rx_at = 0;
    u->clear_rx = u->clear_tx = 0;
    u->ack_have = 0;
    for (unsigned i = 0; i < BR_RX_N; i++)
        if (br_rx_start(u, i) < 0) {
            struct usb_fs_uninit un = {0};
            ioctl(u->ctrl_fd, USB_FS_UNINIT, &un);
            return -1;
        }
    u->fs = 1;
    usb_st_fs = 1;
    return 0;
}

static void br_fs_close(usb_state_t *u) {
    if (!u->fs) return;
    for (unsigned i = 0; i < BR_RX_N + BR_TX_N; i++) {
        struct usb_fs_stop stop = {(uint8_t)i};
        ioctl(u->ctrl_fd, USB_FS_STOP, &stop);
    }
    uint64_t from = mono_us();
    for (;;) {
        int busy = 0;
        for (unsigned i = 0; i < BR_RX_N; i++) busy += u->rx_busy[i];
        for (unsigned i = 0; i < BR_TX_N; i++) busy += u->tx_busy[i];
        if (!busy || mono_us() - from > 500000) break;
        struct usb_fs_complete done = {0};
        if (ioctl(u->ctrl_fd, USB_FS_COMPLETE, &done) == 0) {
            if (done.ep_index < BR_RX_N) u->rx_busy[done.ep_index] = 0;
            else if (done.ep_index < BR_RX_N + BR_TX_N) u->tx_busy[done.ep_index - BR_RX_N] = 0;
            continue;
        }
        if (errno != EBUSY) break;
        struct pollfd p = {u->ctrl_fd, POLLIN, 0};
        poll(&p, 1, 20);
    }
    struct usb_fs_uninit un = {0};
    ioctl(u->ctrl_fd, USB_FS_UNINIT, &un);
    u->fs = 0;
}

/* Opens the cable when it's plugged in: 0, or -1 (the log says why). */
static int usb_open(usb_state_t *u) {
    /* Every USB device seen, logged when the list changes, so a cable that
     * doesn't match shows what it is instead */
    static char last_seen[1024] = "(none yet)";
    char seen[1024] = "";
    size_t seen_len = 0;
    DIR *dev = opendir("/dev");
    if (!dev) return -1;
    struct dirent *e;
    int found = -1;
    while (found < 0 && (e = readdir(dev)) != NULL) {
        int bus, addr;
        if (sscanf(e->d_name, "ugen%d.%d", &bus, &addr) != 2) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/%s", e->d_name);
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            if (seen_len < sizeof(seen) - 64)
                seen_len += snprintf(seen + seen_len, sizeof(seen) - seen_len, " %s:errno%d", e->d_name, errno);
            continue;
        }
        struct usb_device_descriptor dd;
        int got = ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0;
        if (seen_len < sizeof(seen) - 64) {
            if (got)
                seen_len += snprintf(seen + seen_len, sizeof(seen) - seen_len, " %s:%04x:%04x(class %d)",
                                     e->d_name, UGETW(dd.idVendor), UGETW(dd.idProduct), dd.bDeviceClass);
            else
                seen_len += snprintf(seen + seen_len, sizeof(seen) - seen_len, " %s:desc-errno%d", e->d_name, errno);
        }
        if (got && is_bridge(UGETW(dd.idVendor), UGETW(dd.idProduct)) &&
            !lane_claim(lane_port_key(fd, bus, addr), LANE_KIND_BRIDGE, LANE_N, &usb_claim_owner)) {
            close(fd);         /* receiver 46: another bridge lane's cable */
            continue;
        }
        if (got && is_bridge(UGETW(dd.idVendor), UGETW(dd.idProduct))) {
            u->port_key = lane_port_key(fd, bus, addr);
            if (usb_verbose) usb_log("found the bridge at %s (%04x:%04x)", path, UGETW(dd.idVendor), UGETW(dd.idProduct));
            u->bus = bus;
            u->addr = addr;
            u->ctrl_fd = fd;
            found = 0;
        } else {
            close(fd);
        }
    }
    closedir(dev);
    if (found < 0 && strcmp(seen, last_seen)) {
        usb_log("USB devices:%s", seen[0] ? seen : " none");
        snprintf(last_seen, sizeof(last_seen), "%s", seen);
    }
    if (found < 0) return -1;

    {   /* the speed both sides see: SuperSpeed shows as bcdUSB 3.x (the PS5's udi_speed doesn't say: RTL lane) */
        struct usb_device_info info;
        struct usb_device_descriptor dd;
        memset(&info, 0, sizeof(info));
        ioctl(u->ctrl_fd, USB_GET_DEVICEINFO, &info);
        int got = ioctl(u->ctrl_fd, USB_GET_DEVICE_DESC, &dd) == 0;
        static int last_bcd = -1;
        int bcd = got ? UGETW(dd.bcdUSB) : 0;
        if (bcd != last_bcd) {
            usb_log("the bridge's PS5 end: %s (bcdUSB 0x%04x, udi_speed %d)",
                    bcd >= 0x0300 || info.udi_speed >= USB_SPEED_SUPER ? "USB 3 (SuperSpeed)" : "USB 2.0", bcd,
                    info.udi_speed);
            last_bcd = bcd;
        }
    }

    int config = 0;
    if (ioctl(u->ctrl_fd, USB_GET_CONFIG, &config) == 0 && config == 0) {
        config = 1;
        if (ioctl(u->ctrl_fd, USB_SET_CONFIG, &config) < 0)
            usb_log("USB_SET_CONFIG 1 failed: errno %d", errno);
    }
    if (find_endpoints(u) < 0) {
        /* v4.52 on the PS5: the bridge stayed listed but every descriptor
         * read failed (ENXIO) until it was replugged. After a few tries it
         * is re-enumerated, as replugging it would. */
        static int failures;
        static time_t last_reset;
        /* At once (receiver 33): it needed it every time on 2026-10-24,
         * after a console boot, and the 10 s of tries before missed a test */
        if (++failures >= 1 && time(NULL) - last_reset >= 20) {
            int zero = 0;
            if (ioctl(u->ctrl_fd, USB_DEVICEENUMERATE, &zero) == 0 && (u->last_bus = -1) == -1)
                usb_log("the bridge doesn't answer: re-enumerated it, as replugging would");
            else
                usb_log("the bridge doesn't answer, and re-enumerating it failed: errno %d (replug it)", errno);
            last_reset = time(NULL);
            failures = 0;
        }
        goto fail;
    }
    int iface = u->iface;
    ioctl(u->ctrl_fd, USB_IFACE_DRIVER_DETACH, &iface);   /* a kernel driver holding it, if any */
    /* The QuickLink reset (both directions) once per cable: on a reopen it
     * would throw away what the PC has already sent */
    if (u->bus != u->last_bus || u->addr != u->last_addr) {
        quicklink_reset(u);
        u->last_bus = u->bus;
        u->last_addr = u->addr;
    }
    u->zero_reads = 0;

    u->in_fd = u->out_fd = -1;
    u->fs = 0;
    if (br_fs_setup(u) == 0) {
        u->have = u->used = 0;
        if (usb_verbose) usb_log("USB lane open (USB_FS: %d reads of %d KB queued, %d writers)", BR_RX_N, BR_RX_SIZE >> 10,
                                 PUMP_WRITERS_USB);
        return 0;
    }
    usb_st_fs = 0;
    char path[64];
    snprintf(path, sizeof(path), "/dev/usb/%d.%d.%d", u->bus, u->addr, u->in_ep);
    u->in_fd = open(path, O_RDONLY);
    if (u->in_fd < 0) {
        usb_log("open %s for reading failed: errno %d", path, errno);
        goto fail;
    }
    snprintf(path, sizeof(path), "/dev/usb/%d.%d.%d", u->bus, u->addr, u->out_ep);
    u->out_fd = open(path, O_WRONLY);
    if (u->out_fd < 0) {
        usb_log("open %s for writing failed: errno %d", path, errno);
        close(u->in_fd);
        goto fail;
    }
    int one = 1, forever = 0;
    if (ioctl(u->in_fd, USB_SET_RX_SHORT_XFER, &one) < 0)
        usb_log("USB_SET_RX_SHORT_XFER failed: errno %d", errno);
    ioctl(u->in_fd, USB_SET_RX_TIMEOUT, &forever);
    ioctl(u->out_fd, USB_SET_TX_TIMEOUT, &forever);
    /* ugen moves one transfer of its buffer size per read() (32 KB unless
     * set): as big as it takes */
    u->read_size = USB_READ_SIZE;
#ifdef USB_SET_RX_BUFFER_SIZE
    int size = USB_READ_SIZE;
    if (ioctl(u->in_fd, USB_SET_RX_BUFFER_SIZE, &size) < 0)
        usb_log("USB_SET_RX_BUFFER_SIZE %d failed: errno %d", size, errno);
#endif
#ifdef USB_GET_RX_BUFFER_SIZE
    int now = 0;
    if (ioctl(u->in_fd, USB_GET_RX_BUFFER_SIZE, &now) == 0 && now > 0) {
        if ((size_t)now < u->read_size) u->read_size = (size_t)now & ~(size_t)1023;
        if (!u->read_size) u->read_size = 1024;
    }
#endif
    u->have = u->used = 0;
    if (usb_verbose) usb_log("USB lane open (reads of %zu KB, %d writers)", u->read_size >> 10, PUMP_WRITERS_USB);
    return 0;

fail:
    close(u->ctrl_fd);
    return -1;
}

static void usb_close(usb_state_t *u) {
    br_fs_close(u);
    if (u->in_fd >= 0) close(u->in_fd);
    if (u->out_fd >= 0) close(u->out_fd);
    close(u->ctrl_fd);
    lane_release(u->port_key, &usb_claim_owner);
}

static int usb_read_stream(void *ctx, void *out, size_t len) {
    usb_state_t *u = ctx;
    uint8_t *dst = out;
    while (len) {
        if (u->used == u->have) {
            u->used = u->have = 0;
            /* 0.44: waited for in 200 ms steps so that a parked lane can let go; anything but
             * "nothing yet" from poll() and the read goes ahead as before */
            for (;;) {
                struct pollfd pp = {u->in_fd, POLLIN, 0};
                if (lanes_parked()) return -1;
                if (poll(&pp, 1, 200) != 0) break;
            }
            uint64_t t0 = mono_us();
            ssize_t n = read(u->in_fd, u->buf, u->read_size);
            usb_st_read_us += mono_us() - t0;
            if (n < 0 && errno == EINTR) continue;
            if (n == 0) {
                /* A zero-length transfer, not the end: the bridge sends them
                 * (around the PC end opening the cable). Receiver 30 closed
                 * the lane on each and, reopening, reset the cable again,
                 * so nothing ever got across (2026-10-24). */
                if (++u->zero_reads == 1000) usb_log("the cable keeps sending empty transfers: waiting for data");
                if (u->zero_reads > 1000) usleep(1000);   /* not a spin while only empty ones come */
                continue;
            }
            if (n < 0) {
                static time_t last_said;
                static int quiet;
                /* the cable's other end not open (no sender using it) ends
                 * every read at once: said once a minute, not every second */
                if (time(NULL) - last_said >= 60) {
                    usb_log("read from the cable ended: %zd, errno %d%s", n, errno,
                            quiet ? " (and since the last line, the same each time it was opened)" : "");
                    last_said = time(NULL);
                    quiet = 0;
                } else {
                    quiet = 1;
                }
                return -1;
            }
            u->zero_reads = 0;
            usb_st_reads++;
            usb_st_read_bytes += (uint64_t)n;
            u->have = (size_t)n;
        }
        size_t take = u->have - u->used < len ? u->have - u->used : len;
        memcpy(dst, u->buf + u->used, take);
        u->used += take;
        dst += take;
        len -= take;
    }
    return 0;
}

/* The answers, in order, as many as are ready in one write */
static void usb_answers(void *ctx, const uint8_t *acks, size_t n) {
    usb_state_t *u = ctx;
    if (u->fs) {
        br_answers(u, acks, n);
        return;
    }
    uint64_t t0 = mono_us();
    ssize_t w = write(u->out_fd, acks, n);
    usb_st_ack_us += mono_us() - t0;
    usb_st_acks += n;
    if (w != (ssize_t)n) {
        static time_t last_said;
        if (time(NULL) - last_said >= 60) {
            usb_log("answer over the cable failed: errno %d", errno);
            last_said = time(NULL);
        }
    }
}

/* Every 5 s while frames come: MB/s off the cable, frames, how big the reads
 * came back, the time spent in read() and in answering */
static void *usb_stats_thread(void *arg) {
    (void)arg;
    uint64_t last_t = mono_us(), last_bytes = 0, last_frames = 0, last_reads = 0, last_rbytes = 0;
    uint64_t last_rus = 0, last_acks = 0, last_aus = 0;
    while (1) {
        sleep(5);
        uint64_t t = mono_us();
        uint64_t bytes = __atomic_load_n(&usb_pump_stats.bytes, __ATOMIC_RELAXED);
        uint64_t frames = __atomic_load_n(&usb_pump_stats.frames, __ATOMIC_RELAXED);
        uint64_t reads = usb_st_reads, rbytes = usb_st_read_bytes, rus = usb_st_read_us;
        uint64_t acks = usb_st_acks, aus = usb_st_ack_us;
        if (bytes != last_bytes) {
            double secs = (double)(t - last_t) / 1e6;
            uint64_t dr = reads - last_reads;
            usb_log("in: %.1f MB/s (%llu MB in all), %llu frames, %llu reads of %.1f KB each, %.0f%% of the time "
                    "waiting on the cable; %llu answers, %.0f%% of the time writing them; %d writers; %llu bytes skipped to "
                    "find a frame in all; %s, USB errors %llu in / %llu out",
                    (double)(bytes - last_bytes) / 1048576.0 / secs, (unsigned long long)(bytes >> 20),
                    (unsigned long long)(frames - last_frames), (unsigned long long)dr,
                    dr ? (double)(rbytes - last_rbytes) / 1024.0 / (double)dr : 0.0,
                    (double)(rus - last_rus) / 10000.0 / secs, (unsigned long long)(acks - last_acks),
                    (double)(aus - last_aus) / 10000.0 / secs, PUMP_WRITERS_USB,
                    (unsigned long long)__atomic_load_n(&usb_pump_stats.skipped, __ATOMIC_RELAXED),
                    usb_st_fs ? "USB_FS, " BR_RX_N_S " reads queued" : "plain read()", (unsigned long long)usb_st_rx_err,
                    (unsigned long long)usb_st_tx_err);
        }
        last_t = t;
        last_bytes = bytes;
        last_frames = frames;
        last_reads = reads;
        last_rbytes = rbytes;
        last_rus = rus;
        last_acks = acks;
        last_aus = aus;
    }
    return NULL;
}

static void *usb_thread(void *arg) {
    (void)arg;
    /* on the heap: with the queued transfers' state and the answers'
     * queue (~70 KB) it overflowed the thread's stack (receiver 34 died
     * at start, 2026-10-24) */
    usb_state_t *up = calloc(1, sizeof(*up));
    if (!up) {
        usb_log("out of memory for the USB lane");
        return NULL;
    }
#define u (*up)
    usb_log("receiver %d: USB lane started (state %u bytes, on the heap)", RECEIVER_VERSION, (unsigned)sizeof(*up));
    u.last_bus = u.last_addr = -1;    /* the first open resets the cable */
    pthread_mutex_init(&u.ack_lock, NULL);
    if (pipe(u.wake) < 0) {
        usb_log("pipe() failed: errno %d; no USB lane", errno);
        return NULL;
    }
    fcntl(u.wake[0], F_SETFL, O_NONBLOCK);
    fcntl(u.wake[1], F_SETFL, O_NONBLOCK);
    u.buf = malloc(USB_BUF_SIZE);
    if (!u.buf) return NULL;
    pthread_t tid;
    if (pthread_create(&tid, NULL, usb_stats_thread, NULL) == 0) pthread_detach(tid);
    int reported = 0, idle = 0, parked_said = 0;
    while (1) {
        /* 0.44: parked (the app is minimised): no cable held, none looked for */
        if (lanes_parked()) {
            if (!parked_said) usb_log("parked: the app is in the background, the cable is left alone");
            parked_said = 1;
            usleep(100000);
            continue;
        }
        if (parked_said) {
            usb_log("no longer parked: looking for the cable again");
            parked_said = 0;
            reported = 0;
            idle = 0;
        }
        if (!lane_open_begin()) continue;
        int opened = usb_open(&u);
        if (opened >= 0) lane_holds_adapter();
        lane_open_end();
        if (opened < 0) {
            if (!reported) usb_log("no USB bridge cable yet: looking every 2 seconds");
            reported = 1;
            sleep(2);
            continue;
        }
        reported = 0;
        uint64_t before = __atomic_load_n(&usb_pump_stats.frames, __ATOMIC_RELAXED);
        usb_lane_up = 1;
        pump_label = "USB cable";
        int r = pump_run(u.fs ? br_read_stream : usb_read_stream, &u, usb_answers, &u, 1, &usb_pump_stats);
        usb_lane_up = 0;
        int carried = __atomic_load_n(&usb_pump_stats.frames, __ATOMIC_RELAXED) != before;
        if (carried || r < 0) usb_log("USB lane closed%s: reopening", r < 0 ? " (a frame it couldn't take)" : "");
        usb_close(&u);
        lane_let_go();              /* 0.44: after the close */
        if (lanes_parked()) continue;
        /* nothing came: the PC's end isn't being used; don't reopen every second */
        idle = carried ? 0 : idle + 1;
        if (idle == 4) usb_log("the cable opens but nothing comes: is the sender using it? (looking every 5 s, quietly)");
        usb_verbose = idle < 4;
        sleep(idle > 3 ? 5 : 1);
    }
    return NULL;
}
#undef u

void usb_link_start(void) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, usb_thread, NULL) == 0) pthread_detach(tid);
}

#else
void usb_link_start(void) {
}
#endif
