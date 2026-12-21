/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * The receiver's AX88179 lane: an ASIX AX88179 USB 3 gigabit Ethernet
 * adapter plugged straight into the PS5, cabled to a second Ethernet port on
 * the PC. The PS5 has no driver for it and won't let a payload make a
 * network interface (no tap/tun), so this file is both:
 *
 *  - the adapter's driver, from userland over FreeBSD's ugen nodes. Register
 *    setup and frame layout follow FreeBSD's if_axge.c (BSD-2-Clause, Kevin
 *    Lo and Pyun YongHyeon) and Linux's ax88179_178a.c;
 *  - a small IPv4 stack on top: ARP, ping, a DHCP server that gives the PC
 *    PC_IP (so its adapter needs no setup), and TCP on port 9030 at AX_IP,
 *    and at AX_LL_IP for a PC that gave itself a link-local address first,
 *    each connection handed to serve() like a socket of the main lane.
 *
 * The TCP side only receives in order (a gap is answered with a duplicate
 * ACK, so the PC resends) and sends nothing but the receiver's one-byte
 * answers, which are resent until acknowledged. Window scaling lets one
 * connection have RING_SIZE in flight.
 *
 * The register values, the RX batch table and the frame layouts come from
 * if_axge.c / if_axgereg.h, under this notice:
 *
 *   Copyright (c) 2013-2014 Kevin Lo. All rights reserved.
 *   Redistribution and use in source and binary forms, with or without
 *   modification, are permitted provided that the following conditions
 *   are met: 1. Redistributions of source code must retain the above
 *   copyright notice, this list of conditions and the following
 *   disclaimer. 2. Redistributions in binary form must reproduce the above
 *   copyright notice, this list of conditions and the following disclaimer
 *   in the documentation and/or other materials provided with the
 *   distribution. THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS
 *   ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES ARE DISCLAIMED (see
 *   licenses/FreeBSD-if_axge-BSD-2-Clause.txt for the full text).
 *
 * Threads: RX reads the adapter and runs the stack under ax_lock. Frames
 * are built under ax_lock into a queue and written after it is let go, by
 * whichever thread built them (ax_tx_flush; one at a time, the others
 * leave theirs to it), so a USB write that stalls never holds ax_lock
 * (v4.42 wrote under the lock: one stuck write froze the lane, RX and the
 * timer with it). The ACKs for a batch are written by the RX thread between
 * its reads, as in v4.42 (v4.43's separate TX thread wrote while RX read,
 * and on the PS5 frames got lost both ways). A link thread polls the PHY
 * and resets the adapter when its TX looks stuck (a write that doesn't
 * end, or a PC that keeps resending what we acknowledged); the timer
 * resends and tidies up. Since v4.48 queued frames go out together, up to
 * TX_BATCH in one USB_FS transfer with each frame its own USB frame (see
 * ax_fs_write: the OUT fifo ran them together).
 *
 * Included by mux_receiver.c. Every step logs to AX_LOG. Built with
 * -DMUX_TAP_TEST on Linux, the adapter is a tap interface instead (frames
 * wrapped in the chip's USB format both ways), for tests on a PC.
 */
#if (defined(__FreeBSD__) && !defined(MUX_NO_AX) && __has_include(<dev/usb/usb_ioctl.h>)) || defined(MUX_TAP_TEST)
#include <dirent.h>
#include <stdarg.h>
#include <time.h>
#include <stddef.h>
#include <poll.h>
#include "lane_park.h"      /* 0.44: the lanes let go of USB while the app is minimised */

/* Receiver 46: included up to three times (LANE_N 1..3, names renamed per
 * copy: lane_names.h). Copy N drives the Nth AX88179, at 10.0.1.2, then
 * 10.0.5.2 and 10.0.6.2, logging to ax-link.log, ax-link-2.log, ax-link-3.log. */
#ifndef LANE_N
#define LANE_N 1
#endif
#define AX_PICK(a, b, c, d) (LANE_N == 1 ? (a) : LANE_N == 2 ? (b) : LANE_N == 3 ? (c) : (d))
#ifdef MUX_TAP_TEST
#include <poll.h>
#include <linux/if_tun.h>
#define AX_LOG AX_PICK("ax-link.log", "ax-link-2.log", "ax-link-3.log", "ax-link-4.log")
#else
#include <poll.h>
#include <sched.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#define AX_LOG AX_PICK("/data/prospero-sender/ax-link.log", "/data/prospero-sender/ax-link-2.log", \
                      "/data/prospero-sender/ax-link-3.log", "/data/prospero-sender/ax-link-4.log")
#ifndef USB_SHORT_XFER_OK
#define USB_SHORT_XFER_OK 0x0004   /* FreeBSD's usb_ioctl.h; the SDK's copy lacks it */
#endif
#endif

#define AX_NET    AX_PICK(1u, 5u, 6u, 10u)              /* 10.0.1.x, 10.0.5.x, 10.0.6.x, 10.0.10.x */
#define AX_IP     (0x0A000002u | (AX_NET << 8))         /* 10.0.1.2: the PS5 on this lane */
#define PC_IP     (0x0A000001u | (AX_NET << 8))         /* 10.0.1.1: what the DHCP server gives the PC */
#define AX_LL_NET AX_PICK(77u, 78u, 79u, 83u)           /* 169.254.77.2, 78.2, 79.2, 83.2 */
#define AX_LL_IP  (0xA9FE0002u | (AX_LL_NET << 8))      /* to a link-local PC */
#define AX_MASK  0xFFFFFF00u
#define RING_SIZE (4u << 20)    /* per connection; a power of two */
#define WSCALE   7              /* 65535 << 7 covers RING_SIZE */
#define MSS      1460
#define MAX_TCB  32
#define MAX_OOO  8              /* ranges held past gaps, per connection */
#define RX_SIZE  (64 * 1024)    /* one USB read: the chip's batches are ~20 KB */
#define RTO_MIN_MS 250
#define RTO_MAX_MS 4000
#define TXQ_SLOTS  4096           /* frames waiting to be written */
#define TX_SLOT    1536           /* 8-byte header + 1514 + a pad byte */
#define TX_STUCK_MS 2500          /* one USB write this long: the adapter's TX is stuck */
#define TX_SLOW_MS  500           /* logged */
#define TX_BATCH    32            /* frames per USB transfer, each its own USB frame */
#define TX_FS_MS    2000          /* a USB_FS transfer's time limit */
#define DEAF_MS     3000          /* the PC resends what we acknowledged this long: it doesn't hear us */
#define ARP_DEAF    4             /* the PC asks for our address this often in DEAF_MS: the same */
#define STATS_MS   5000

/* Chip registers (if_axgereg.h) */
#define AXGE_ACCESS_MAC 0x01
#define AXGE_ACCESS_PHY 0x02
#define AXGE_FW_MODE    0x08
#define AXGE_PLSR       0x02
#define PLSR_USB_HS     0x02
#define PLSR_USB_SS     0x04
#define AXGE_RCR        0x0b
#define RCR_ACPT_BCAST  0x0008
#define RCR_START       0x0080
#define RCR_DROP_CRCERR 0x0100
#define AXGE_NIDR       0x10
#define AXGE_MSR        0x22
#define MSR_GM          0x0001
#define MSR_FD          0x0002
#define MSR_EN_125MHZ   0x0008
#define MSR_RFC         0x0010
#define MSR_TFC         0x0020
#define MSR_RE          0x0100
#define MSR_PS          0x0200
#define AXGE_MMSR       0x24
#define AXGE_EPPRCR     0x26
#define EPPRCR_IPRL     0x0020
#define AXGE_RX_BULKIN_QCTRL 0x2e
#define AXGE_CLK_SELECT 0x33
#define AXGE_CLK_SELECT_BCS 0x01
#define AXGE_CLK_SELECT_ACS 0x02
#define AXGE_CRCR       0x34
#define AXGE_CTCR       0x35
#define AXGE_PWLHR      0x54
#define AXGE_PWLLR      0x55
#define AXGE_PHY_ADDR   3
#define PHY_BMCR        0x00
#define PHY_PHYSR       0x11
#define PHYSR_LINK      0x0400
#define PHYSR_FULL      0x2000
#define PHYSR_SMASK     0xc000
#define PHYSR_GIGA      0x8000
#define PHYSR_100       0x4000
#define AXGE_RX_CRC_ERR  0x20000000u
#define AXGE_RX_DROP_PKT 0x80000000u
#define AXGE_CSUM_DISABLE 0x80000000u
#define AXGE_PADDING      0x80008000u

static const uint8_t axge_bulk_size[4][5] = {
    {7, 0xa0, 0x00, 0x18, 0xff},   /* gigabit, USB 3: waits ~2x longer than if_axge's
                                       {7, 0x4f, 0, 0x12}, so a batch carries ~2x the frames
                                       (v4.82 averaged 9.5 KB a transfer) */
    {7, 0x20, 0x03, 0x16, 0xff},   /* gigabit, USB 2 */
    {7, 0xae, 0x07, 0x18, 0xff},   /* 100 Mbit */
    {7, 0xcc, 0x4c, 0x18, 0x08},   /* the rest */
};

/* Adapters with this chip (if_axge.c's list) */
static const uint16_t ax_ids[][2] = {
    {0x0b95, 0x1790}, {0x0b95, 0x178a}, {0x050d, 0x0128},
    {0x2001, 0x4a00}, {0x17ef, 0x304b}, {0x0df6, 0x0072},
};

static FILE *ax_log_file;
static char ax_status_text[256] = "AX88179: not plugged in";

static void ax_log(const char *format, ...) {
    if (!ax_log_file) ax_log_file = fopen(AX_LOG, "a");
    FILE *out = ax_log_file ? ax_log_file : stdout;
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&now));
    char text[600];
    int n = snprintf(text, sizeof(text), "%s ", stamp);
    va_list args;
    va_start(args, format);
    int more = vsnprintf(text + n, sizeof(text) - (size_t)n, format, args);
    va_end(args);
    if (more > 0) n += more;
    if (n > (int)sizeof(text) - 2) n = (int)sizeof(text) - 2;
    text[n++] = '\n';
    text[n] = '\0';
    fputs(text, out);
    live_line(text, (size_t)n);
    fflush(out);
    if (ax_log_file) fsync(fileno(ax_log_file));    /* survives a power-off */
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static __attribute__((unused)) uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

static uint64_t ax_fs_wait_us;      /* time spent waiting for USB_FS transfers to end */

/* ---- The adapter ---------------------------------------------------- */

typedef struct {
    int ctrl_fd, in_fd, out_fd;
    int bus, addr, out_max;
    uint8_t mac[6];
    int link;            /* Mbit/s, 0 = no link */
    int fs;              /* TX through USB_FS on ctrl_fd, not the OUT fifo */
    uint32_t port_key;   /* receiver 46: the USB port it's on (lane_claim) */
} ax_dev_t;

static const char ax_claim_owner = 0;   /* its address names this copy in lane_claim() */

static ax_dev_t ax_dev = {-1, -1, -1, 0, 0, 512, {0}, 0};

#ifdef MUX_TAP_TEST
/* AX_DROP=N loses one frame in N each way, to test the recovery */
static int ax_test_drop(void) {
    static int every = -1;
    static unsigned seed = 1;
    if (every < 0) every = getenv("AX_DROP") ? atoi(getenv("AX_DROP")) : 0;
    return every > 0 && rand_r(&seed) % every == 0;
}

/* The tap's frames, put in the chip's USB batch layout: frames on 8-byte
 * boundaries, then a 4-byte header per frame, then count | header offset. */
static int ax_dev_open(ax_dev_t *d) {
    int fd = open("/dev/net/tun", O_RDWR);
    if (fd < 0) return -1;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    {
        char key[16] = "AX_TAP";
        if (LANE_N > 1) snprintf(key, sizeof(key), "AX_TAP_%d", LANE_N);
        snprintf(ifr.ifr_name, IFNAMSIZ, "%s", getenv(key) ? getenv(key) : "axt0");
    }
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        close(fd);
        return -1;
    }
    d->in_fd = d->out_fd = fd;
    d->out_max = 1024;
    memcpy(d->mac, "\x02\x50\x53\x35\x41\x58", 6);
    d->link = 1000;
    ax_log("tap %s open", ifr.ifr_name);
    snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: tap test");
    return 0;
}

static ssize_t ax_tap_batch(ax_dev_t *d, uint8_t *buf, size_t cap);
static int ax_test_stalled(void);
static int ax_test_deaf(void);

/* AX_JOIN=1 joins two batches in one read, as a ugen that didn't keep
 * transfers apart would */
static ssize_t ax_dev_read(ax_dev_t *d, uint8_t *buf, size_t cap) {
    ssize_t n = ax_tap_batch(d, buf, cap / 2);
    if (n > 0 && getenv("AX_JOIN")) {
        int flags = fcntl(d->in_fd, F_GETFL);
        fcntl(d->in_fd, F_SETFL, flags | O_NONBLOCK);
        ssize_t more = ax_tap_batch(d, buf + n, cap / 2);
        fcntl(d->in_fd, F_SETFL, flags);
        if (more > 0) n += more;
    }
    return n;
}

static volatile int ax_tap_gone;    /* set by ax_dev_reset: reads end */

static ssize_t ax_tap_batch(ax_dev_t *d, uint8_t *buf, size_t cap) {
    uint32_t hdrs[64];
    int count = 0;
    size_t pos = 0;
    int flags = fcntl(d->in_fd, F_GETFL);
    struct pollfd pfd = {d->in_fd, POLLIN, 0};
    while (poll(&pfd, 1, 200) == 0)
        if (ax_tap_gone) return -1;
    while (count < 64 && pos + 2048 + 4 * 65 < cap) {
        if (count) fcntl(d->in_fd, F_SETFL, flags | O_NONBLOCK);
        ssize_t n = read(d->in_fd, buf + pos, 2048);
        if (count) fcntl(d->in_fd, F_SETFL, flags);
        if (n <= 0) break;
        if (ax_test_drop()) continue;
        hdrs[count++] = (uint32_t)n << 16;
        pos += ((size_t)n + 7) & ~(size_t)7;
    }
    if (!count) return -1;
    uint32_t hdr_off = (uint32_t)pos;
    for (int i = 0; i < count; i++) {
        memcpy(buf + pos, &hdrs[i], 4);
        pos += 4;
    }
    uint32_t rx = (uint32_t)count | hdr_off << 16;
    memcpy(buf + pos, &rx, 4);
    return (ssize_t)pos + 4;
}

static int ax_dev_write(ax_dev_t *d, const uint8_t *buf, size_t len) {
    uint32_t hdr;
    memcpy(&hdr, buf, 4);
    if ((hdr & 0x1FFFF) + 8 > len) return -1;
    if (ax_test_drop()) return 0;
    if (ax_test_stalled()) {
        sleep(8);                    /* as a write the chip never takes */
        return 0;
    }
    if (ax_test_deaf()) return 0;
    return write(d->out_fd, buf + 8, hdr & 0x1FFFF) < 0 ? -1 : 0;
}

static int ax_dev_write_batch(ax_dev_t *d, uint8_t **frames, uint32_t *lens, int n) {
    int failed = 0;
    for (int i = 0; i < n; i++)
        if (ax_dev_write(d, frames[i], lens[i]) < 0) failed = 1;
    return failed ? -1 : 0;
}

static void ax_dev_poll_link(ax_dev_t *d) {
    (void)d;
}

/* AX_STALL=N: from the Nth TX write on, each takes 8 s (a write the chip
 * never takes); AX_DEAF=N: from the Nth on, frames vanish (what the PS5 did
 * with v4.43). The reset then ends the tap's reads, as a re-enumerated
 * adapter would, and the "new" adapter works. */
static int ax_stall_from = -1, ax_deaf_from = -1, ax_test_writes;

static int ax_test_stalled(void) {
    if (ax_stall_from < 0) ax_stall_from = getenv("AX_STALL") ? atoi(getenv("AX_STALL")) : 0;
    return ax_stall_from > 0 && ++ax_test_writes >= ax_stall_from;
}

static int ax_test_deaf(void) {
    static int writes;
    if (ax_deaf_from < 0) ax_deaf_from = getenv("AX_DEAF") ? atoi(getenv("AX_DEAF")) : 0;
    return ax_deaf_from > 0 && ++writes >= ax_deaf_from;
}

static int ax_dev_reset(ax_dev_t *d) {
    (void)d;
    ax_stall_from = ax_deaf_from = 0;    /* the "replugged" adapter works */
    ax_tap_gone = 1;
    return 0;
}

static void ax_dev_close(ax_dev_t *d) {
    close(d->in_fd);
    d->in_fd = d->out_fd = -1;
    ax_tap_gone = 0;
}
#else
static int ax_request(ax_dev_t *d, int write_dir, uint8_t cmd, uint16_t value, uint16_t index,
                      void *buf, uint16_t len) {
    struct usb_ctl_request req;
    memset(&req, 0, sizeof(req));
    req.ucr_request.bmRequestType = write_dir ? UT_WRITE_VENDOR_DEVICE : UT_READ_VENDOR_DEVICE;
    req.ucr_request.bRequest = cmd;
    USETW(req.ucr_request.wValue, value);
    USETW(req.ucr_request.wIndex, index);
    USETW(req.ucr_request.wLength, len);
    req.ucr_data = buf;
    req.ucr_flags = USB_SHORT_XFER_OK;
    if (ioctl(d->ctrl_fd, USB_DO_REQUEST, &req) < 0) {
        ax_log("request %s 0x%02x 0x%04x/0x%04x failed: errno %d", write_dir ? "write" : "read",
               cmd, value, index, errno);
        return -1;
    }
    return 0;
}

static void ax_write1(ax_dev_t *d, uint16_t reg, uint8_t val) {
    ax_request(d, 1, AXGE_ACCESS_MAC, reg, 1, &val, 1);
}

static void ax_write2(ax_dev_t *d, uint16_t reg, uint16_t val) {
    uint8_t b[2] = {val & 0xff, val >> 8};
    ax_request(d, 1, AXGE_ACCESS_MAC, reg, 2, b, 2);
}

static int ax_read1(ax_dev_t *d, uint16_t reg) {
    uint8_t b = 0;
    return ax_request(d, 0, AXGE_ACCESS_MAC, reg, 1, &b, 1) < 0 ? -1 : b;
}

static int ax_phy_read(ax_dev_t *d, uint16_t reg) {
    uint8_t b[2] = {0, 0};
    if (ax_request(d, 0, AXGE_ACCESS_PHY, AXGE_PHY_ADDR, reg, b, 2) < 0) return -1;
    return b[0] | b[1] << 8;
}

static void ax_phy_write(ax_dev_t *d, uint16_t reg, uint16_t val) {
    uint8_t b[2] = {val & 0xff, val >> 8};
    ax_request(d, 1, AXGE_ACCESS_PHY, AXGE_PHY_ADDR, reg, b, 2);
}

static int ax_is_chip(unsigned vendor, unsigned product) {
    for (size_t i = 0; i < sizeof(ax_ids) / sizeof(ax_ids[0]); i++)
        if (ax_ids[i][0] == vendor && ax_ids[i][1] == product) return 1;
    return 0;
}

/* Bulk IN/OUT endpoints of the current configuration, and OUT's packet size. */
static int ax_endpoints(ax_dev_t *d, int *in_ep, int *out_ep) {
    uint8_t desc[1024];
    struct usb_gen_descriptor ugd;
    memset(&ugd, 0, sizeof(ugd));
    ugd.ugd_data = desc;
    ugd.ugd_maxlen = sizeof(desc);
    ugd.ugd_config_index = USB_UNCONFIG_INDEX;
    if (ioctl(d->ctrl_fd, USB_GET_FULL_DESC, &ugd) < 0) {
        ax_log("USB_GET_FULL_DESC failed: errno %d", errno);
        return -1;
    }
    size_t len = ugd.ugd_actlen ? ugd.ugd_actlen : sizeof(desc);
    *in_ep = *out_ep = -1;
    for (size_t at = 0; at + 2 <= len && desc[at] >= 2; at += desc[at]) {
        if (desc[at + 1] != UDESC_ENDPOINT || at + 6 > len) continue;
        int address = desc[at + 2], attributes = desc[at + 3];
        int max = desc[at + 4] | desc[at + 5] << 8;
        if ((attributes & 3) != UE_BULK) continue;
        if ((address & UE_DIR_IN) && *in_ep < 0) *in_ep = address & UE_ADDR;
        if (!(address & UE_DIR_IN) && *out_ep < 0) {
            *out_ep = address & UE_ADDR;
            d->out_max = max ? max : 512;
        }
    }
    ax_log("bulk IN %d, OUT %d (packets of %d)", *in_ep, *out_ep, d->out_max);
    return *in_ep >= 0 && *out_ep >= 0 ? 0 : -1;
}

/* Sets MSR and the RX batching for the PHY's link: if_axge.c's statchg. */
static void ax_dev_poll_link(ax_dev_t *d) {
    int physr = ax_phy_read(d, PHY_PHYSR);
    if (physr < 0) return;
    int speed = 0;
    if (physr & PHYSR_LINK)
        speed = (physr & PHYSR_SMASK) == PHYSR_GIGA ? 1000 : (physr & PHYSR_SMASK) == PHYSR_100 ? 100 : 10;
    if (speed == d->link) return;
    d->link = speed;
    if (!speed) {
        ax_log("link down");
        snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: no cable link");
        return;
    }
    int plsr = ax_read1(d, AXGE_PLSR);
    uint16_t msr = MSR_RE | MSR_RFC | MSR_TFC;
    const uint8_t *bulk = axge_bulk_size[3];
    if (physr & PHYSR_FULL) msr |= MSR_FD;
    if (speed == 1000) {
        msr |= MSR_GM | MSR_EN_125MHZ;
        bulk = plsr >= 0 && (plsr & PLSR_USB_SS) ? axge_bulk_size[0]
             : plsr >= 0 && (plsr & PLSR_USB_HS) ? axge_bulk_size[1] : axge_bulk_size[3];
    } else if (speed == 100) {
        msr |= MSR_PS;
        if (plsr >= 0 && (plsr & (PLSR_USB_SS | PLSR_USB_HS))) bulk = axge_bulk_size[2];
    }
    uint8_t tmp[5];
    memcpy(tmp, bulk, 5);
    ax_request(d, 1, AXGE_ACCESS_MAC, AXGE_RX_BULKIN_QCTRL, 5, tmp, 5);
    ax_write2(d, AXGE_MSR, msr);
    const char *usb = plsr < 0 ? "?" : (plsr & PLSR_USB_SS) ? "USB 3" : (plsr & PLSR_USB_HS) ? "USB 2.0" : "USB 1";
    ax_log("link up: %d Mbit/s %s duplex, adapter on %s (PLSR 0x%02x)", speed,
           (physr & PHYSR_FULL) ? "full" : "half", usb, plsr);
    snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: %d Mbit/s link, adapter on %s", speed, usb);
}

/* TX through ugen's USB_FS interface on the control fd. Writes to the OUT
 * fifo are joined by ugen into one USB transfer when several wait (its
 * write callback fills a transfer from as many queued writes as fit), so
 * frames written back to back reached the chip run together, with no
 * transfer end between them: it took the first and lost the rest, which
 * is why one connection worked and several didn't. Here each frame is its
 * own USB frame in the transfer, as FreeBSD's if_axge sends them, and a
 * transfer has a real time limit and status (no clear-stall after it). */
#define FS_SLOTS 2                  /* transfers in flight at once */
static struct usb_fs_endpoint ax_fs_ep[FS_SLOTS];
static int ax_fs_slots;             /* opened: 1, or 2 when the PS5 allows */
static int ax_fs_busy[FS_SLOTS];
static uint64_t ax_fs_started[FS_SLOTS];
static uint8_t ax_fs_buf[FS_SLOTS][TX_BATCH][TX_SLOT];
static void *ax_fs_ptr[FS_SLOTS][TX_BATCH];
static uint32_t ax_fs_len[FS_SLOTS][TX_BATCH];
static int ax_fs_status_logged;

static int ax_fs_open(ax_dev_t *d, int out_ep) {
    struct usb_fs_init init;
    memset(&init, 0, sizeof(init));
    memset(ax_fs_ep, 0, sizeof(ax_fs_ep));
    memset(ax_fs_busy, 0, sizeof(ax_fs_busy));
    init.pEndpoints = ax_fs_ep;
    init.ep_index_max = FS_SLOTS;
    if (ioctl(d->ctrl_fd, USB_FS_INIT, &init) < 0) {
        ax_log("USB_FS_INIT failed: errno %d; TX goes through the OUT fifo", errno);
        return -1;
    }
    ax_fs_slots = 0;
    unsigned packet = 0;
    for (int slot = 0; slot < FS_SLOTS; slot++) {
        struct usb_fs_open op;
        memset(&op, 0, sizeof(op));
        op.max_bufsize = TX_BATCH * TX_SLOT;
        op.max_frames = TX_BATCH;
        op.ep_index = (uint8_t)slot;
        op.ep_no = (uint8_t)out_ep;
        if (ioctl(d->ctrl_fd, USB_FS_OPEN, &op) < 0) {
            ax_log("USB_FS_OPEN of transfer %d failed: errno %d", slot, errno);
            break;
        }
        packet = op.max_packet_length;
        ax_fs_slots++;
    }
    if (!ax_fs_slots) {
        ax_log("TX goes through the OUT fifo");
        struct usb_fs_uninit un = {0};
        ioctl(d->ctrl_fd, USB_FS_UNINIT, &un);
        return -1;
    }
    ax_fs_status_logged = 0;
    ax_log("TX through USB_FS: each frame its own USB frame, up to %d a transfer, %d in flight (packets of %u)",
           TX_BATCH, ax_fs_slots, packet);
    return 0;
}

/* Collects ended transfers; with wait, until one slot is free. -1: a
 * transfer failed (its USB error is logged) or never ended. */
static int ax_fs_reap(ax_dev_t *d, int wait) {
    int failed = 0;
    uint64_t began_us = now_us();
    for (;;) {
        int busy = 0, free_slot = 0;
        for (int slot = 0; slot < ax_fs_slots; slot++) {
            busy += ax_fs_busy[slot];
            free_slot |= !ax_fs_busy[slot];
        }
        if (!busy) break;
        struct usb_fs_complete done = {0};
        if (ioctl(d->ctrl_fd, USB_FS_COMPLETE, &done) == 0) {
            int slot = done.ep_index;
            if (slot < ax_fs_slots && ax_fs_busy[slot]) {
                ax_fs_busy[slot] = 0;
                if (ax_fs_ep[slot].status) {
                    if (ax_fs_status_logged++ < 5)
                        ax_log("USB_FS transfer of %u frames ended with USB error %d", ax_fs_ep[slot].nFrames,
                               ax_fs_ep[slot].status);
                    failed = 1;
                }
            }
            continue;               /* more may have ended */
        }
        if (errno != EBUSY) return -1;
        if (!wait || free_slot) break;
        for (int slot = 0; slot < ax_fs_slots; slot++)
            if (ax_fs_busy[slot] && now_ms() - ax_fs_started[slot] > TX_FS_MS + 1000) {
                struct usb_fs_stop stop = {(uint8_t)slot};
                ioctl(d->ctrl_fd, USB_FS_STOP, &stop);   /* the kernel's limit didn't end it */
                ax_fs_busy[slot] = 0;
                errno = ETIMEDOUT;
                return -1;
            }
        /* both transfers in flight: they end within ~100 us, so look again
         * at once (v4.50 slept, and the PS5's sleeps are far longer) */
        sched_yield();
    }
    if (wait) ax_fs_wait_us += now_us() - began_us;
    return failed ? -1 : 0;
}

/* Starts the frames as one transfer and returns without waiting for it:
 * the RX thread goes back to reading while the chip sends. It waits only
 * when every transfer slot is still in flight. */
static int ax_fs_write(ax_dev_t *d, uint8_t **frames, uint32_t *lens, int n) {
    int failed = ax_fs_reap(d, 0) < 0;
    int slot = -1;
    for (int tries = 0; slot < 0 && tries < 2; tries++) {
        for (int i = 0; i < ax_fs_slots; i++)
            if (!ax_fs_busy[i]) {
                slot = i;
                break;
            }
        if (slot < 0 && ax_fs_reap(d, 1) < 0) failed = 1;
    }
    if (slot < 0) return -1;
    for (int i = 0; i < n; i++) {
        memcpy(ax_fs_buf[slot][i], frames[i], lens[i]);
        ax_fs_ptr[slot][i] = ax_fs_buf[slot][i];
        ax_fs_len[slot][i] = lens[i];
    }
    struct usb_fs_endpoint *ep = &ax_fs_ep[slot];
    ep->ppBuffer = ax_fs_ptr[slot];
    ep->pLength = ax_fs_len[slot];
    ep->nFrames = (uint32_t)n;
    ep->aFrames = 0;
    ep->flags = 0;
    ep->timeout = TX_FS_MS;
    ep->status = 0;
    struct usb_fs_start start = {(uint8_t)slot};
    if (ioctl(d->ctrl_fd, USB_FS_START, &start) < 0) return -1;
    ax_fs_busy[slot] = 1;
    ax_fs_started[slot] = now_ms();
    if (failed) errno = EIO;
    return failed ? -1 : 0;
}

static int ax_dev_open(ax_dev_t *d) {
    static char last_seen[1024] = "(none yet)";
    char seen[1024] = "";
    size_t seen_len = 0;
    DIR *dev = opendir("/dev");
    if (!dev) return -1;
    struct dirent *e;
    int found = -1, bcd = 0;
    while (found < 0 && (e = readdir(dev)) != NULL) {
        int bus, addr;
        if (sscanf(e->d_name, "ugen%d.%d", &bus, &addr) != 2) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/%s", e->d_name);
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            /* EBUSY: the USB lane's search has it open for a moment */
            if (seen_len < sizeof(seen) - 64)
                seen_len += snprintf(seen + seen_len, sizeof(seen) - seen_len, " %s:errno%d", e->d_name, errno);
            continue;
        }
        struct usb_device_descriptor dd;
        int got = ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0;
        if (got && seen_len < sizeof(seen) - 64)
            seen_len += snprintf(seen + seen_len, sizeof(seen) - seen_len, " %s:%04x:%04x",
                                 e->d_name, UGETW(dd.idVendor), UGETW(dd.idProduct));
        if (got && ax_is_chip(UGETW(dd.idVendor), UGETW(dd.idProduct)) &&
            !lane_claim(lane_port_key(fd, bus, addr), LANE_KIND_AX, LANE_N, &ax_claim_owner)) {
            close(fd);         /* receiver 46: another AX lane's adapter */
            continue;
        }
        if (got && ax_is_chip(UGETW(dd.idVendor), UGETW(dd.idProduct))) {
            d->port_key = lane_port_key(fd, bus, addr);
            bcd = UGETW(dd.bcdDevice);
            ax_log("found the adapter at %s (%04x:%04x, bcdDevice 0x%04x, bcdUSB 0x%04x)", path,
                   UGETW(dd.idVendor), UGETW(dd.idProduct), bcd, UGETW(dd.bcdUSB));
            d->bus = bus;
            d->addr = addr;
            d->ctrl_fd = fd;
            found = 0;
        } else {
            close(fd);
        }
    }
    closedir(dev);
    if (found < 0) {
        if (strcmp(seen, last_seen)) {
            ax_log("no AX88179 among the USB devices:%s", seen[0] ? seen : " none");
            snprintf(last_seen, sizeof(last_seen), "%s", seen);
        }
        return -1;
    }

    int config = 0;
    if (ioctl(d->ctrl_fd, USB_GET_CONFIG, &config) == 0 && config == 0) {
        config = 1;
        if (ioctl(d->ctrl_fd, USB_SET_CONFIG, &config) < 0) ax_log("USB_SET_CONFIG 1 failed: errno %d", errno);
    }
    int in_ep, out_ep;
    if (ax_endpoints(d, &in_ep, &out_ep) < 0) goto fail;
    int iface = 0;
    ioctl(d->ctrl_fd, USB_IFACE_DRIVER_DETACH, &iface);

    /* Power up the PHY, pick the clocks; an AX88179A goes to the old
     * (AX88179) batch layout */
    ax_write2(d, AXGE_EPPRCR, 0);
    ax_write2(d, AXGE_EPPRCR, EPPRCR_IPRL);
    usleep(250000);
    ax_write1(d, AXGE_CLK_SELECT, AXGE_CLK_SELECT_ACS | AXGE_CLK_SELECT_BCS);
    usleep(100000);
    if (bcd >= 0x200) {
        uint8_t zero = 0;
        ax_request(d, 1, AXGE_FW_MODE, 0, 1, &zero, 1);
    }
    if (ax_request(d, 0, AXGE_ACCESS_MAC, AXGE_NIDR, 6, d->mac, 6) < 0 ||
        !(d->mac[0] | d->mac[1] | d->mac[2] | d->mac[3] | d->mac[4] | d->mac[5])) {
        memcpy(d->mac, "\x02\x50\x53\x35\x41\x58", 6);   /* locally administered */
        ax_request(d, 1, AXGE_ACCESS_MAC, AXGE_NIDR, 6, d->mac, 6);
    }
    ax_log("MAC %02x:%02x:%02x:%02x:%02x:%02x", d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
    ax_write1(d, AXGE_PWLLR, 0x34);
    ax_write1(d, AXGE_PWLHR, 0x52);
    ax_write1(d, AXGE_CTCR, 0);     /* checksums done here, both ways */
    ax_write1(d, AXGE_CRCR, 0);
    ax_write2(d, AXGE_RCR, RCR_DROP_CRCERR | RCR_START | RCR_ACPT_BCAST);
    ax_write1(d, AXGE_MMSR, 0);
    ax_write2(d, AXGE_MSR, MSR_GM | MSR_FD | MSR_RFC | MSR_TFC | MSR_RE);
    {
        uint8_t tmp[5];
        memcpy(tmp, axge_bulk_size[0], 5);
        ax_request(d, 1, AXGE_ACCESS_MAC, AXGE_RX_BULKIN_QCTRL, 5, tmp, 5);
    }
    int bmcr = ax_phy_read(d, PHY_BMCR);
    if (bmcr >= 0) ax_phy_write(d, PHY_BMCR, (uint16_t)(bmcr | 0x1000 | 0x0200));  /* autonegotiate again */

    char path[64];
    snprintf(path, sizeof(path), "/dev/usb/%d.%d.%d", d->bus, d->addr, in_ep);
    d->in_fd = open(path, O_RDONLY);
    if (d->in_fd < 0) {
        ax_log("open %s failed: errno %d", path, errno);
        goto fail;
    }
    d->fs = ax_fs_open(d, out_ep) == 0;
    snprintf(path, sizeof(path), "/dev/usb/%d.%d.%d", d->bus, d->addr, out_ep);
    d->out_fd = d->fs ? -1 : open(path, O_WRONLY);
    if (!d->fs && d->out_fd < 0) {
        ax_log("open %s failed: errno %d", path, errno);
        close(d->in_fd);
        goto fail;
    }
    /* No time limit either way: a ugen transfer that times out is followed
     * by a clear-stall, which this chip doesn't take well (v4.43's 1 s TX
     * limit: frames stopped reaching the PC). A stuck TX is caught by the
     * link thread instead (TX_STUCK_MS, and the stack's deafness checks). */
    int one = 1, forever = 0;
    if (ioctl(d->in_fd, USB_SET_RX_SHORT_XFER, &one) < 0) ax_log("USB_SET_RX_SHORT_XFER failed: errno %d", errno);
    ioctl(d->in_fd, USB_SET_RX_TIMEOUT, &forever);
    if (!d->fs) ioctl(d->out_fd, USB_SET_TX_TIMEOUT, &forever);
#ifdef USB_SET_RX_BUFFER_SIZE
    int size = RX_SIZE;
    if (ioctl(d->in_fd, USB_SET_RX_BUFFER_SIZE, &size) < 0) ax_log("USB_SET_RX_BUFFER_SIZE failed: errno %d", errno);
#endif
    d->link = -1;
    snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: plugged in, waiting for a cable link");
    ax_log("adapter ready");
    return 0;

fail:
    close(d->ctrl_fd);
    d->ctrl_fd = -1;
    return -1;
}

static ssize_t ax_dev_read(ax_dev_t *d, uint8_t *buf, size_t cap) {
    ssize_t n;
    /* 0.44: the read is waited for in 200 ms steps, so that a parked lane (the app minimised) can
     * let go of the adapter. If poll() says anything but "nothing yet", the read goes ahead as before. */
    for (;;) {
        struct pollfd pfd = {d->in_fd, POLLIN, 0};
        if (lanes_parked()) {
            errno = ECANCELED;
            return -1;
        }
        if (poll(&pfd, 1, 200) != 0) break;
    }
    do n = read(d->in_fd, buf, cap); while (n < 0 && errno == EINTR);
    return n;
}

static int ax_dev_write(ax_dev_t *d, const uint8_t *buf, size_t len) {
    ssize_t n;
    do n = write(d->out_fd, buf, len); while (n < 0 && errno == EINTR);
    return n == (ssize_t)len ? 0 : -1;
}

static int ax_dev_write_batch(ax_dev_t *d, uint8_t **frames, uint32_t *lens, int n) {
    if (d->fs) return ax_fs_write(d, frames, lens, n);
    int failed = 0;
    for (int i = 0; i < n; i++)
        if (ax_dev_write(d, frames[i], lens[i]) < 0) failed = 1;
    return failed ? -1 : 0;
}

/* As unplugging and plugging it in again: the adapter goes away (the RX
 * read ends) and comes back to be opened afresh. */
static int ax_dev_reset(ax_dev_t *d) {
    int zero = 0;
    if (ioctl(d->ctrl_fd, USB_DEVICEENUMERATE, &zero) < 0) {
        ax_log("USB_DEVICEENUMERATE failed: errno %d", errno);
        return -1;
    }
    return 0;
}

static void ax_dev_close(ax_dev_t *d) {
    if (d->fs && d->ctrl_fd >= 0) {
        /* transfers still in the kernel end before their descriptor goes */
        for (int slot = 0; slot < ax_fs_slots; slot++)
            if (ax_fs_busy[slot]) {
                struct usb_fs_stop stop = {(uint8_t)slot};
                ioctl(d->ctrl_fd, USB_FS_STOP, &stop);
            }
        uint64_t from = now_ms();
        while (now_ms() - from < 500) {
            int busy = 0;
            for (int slot = 0; slot < ax_fs_slots; slot++) busy += ax_fs_busy[slot];
            if (!busy) break;
            struct usb_fs_complete done = {0};
            if (ioctl(d->ctrl_fd, USB_FS_COMPLETE, &done) == 0) {
                if (done.ep_index < ax_fs_slots) ax_fs_busy[done.ep_index] = 0;
            } else {
                usleep(1000);
            }
        }
        struct usb_fs_uninit un = {0};
        ioctl(d->ctrl_fd, USB_FS_UNINIT, &un);
        memset(ax_fs_busy, 0, sizeof(ax_fs_busy));
    }
    close(d->in_fd);
    if (d->out_fd >= 0) close(d->out_fd);   /* -1: left to a write that never ended */
    close(d->ctrl_fd);                       /* ends USB_FS too */
    d->in_fd = d->out_fd = d->ctrl_fd = -1;
    d->fs = 0;
    lane_release(d->port_key, &ax_claim_owner);
    snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: unplugged");
}
#endif

/* ---- The IPv4 stack ------------------------------------------------- */

enum { TCB_FREE, TCB_SYN_RCVD, TCB_ESTABLISHED, TCB_CLOSED };
#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

typedef struct tcb {
    pthread_cond_t cv;              /* first: kept when the slot is reused */
    int state;
    uint8_t peer_mac[6];
    uint32_t peer_ip, local_ip;
    uint16_t peer_port, local_port;
    uint32_t rcv_nxt, adv_right;
    uint32_t iss, snd_una, snd_nxt;
    int wscale_ok, sack_ok;
    uint32_t ooo[MAX_OOO][2];       /* data past a gap, already in ring: [start, end) */
    int ooo_count, ooo_recent;
    uint8_t sbuf[1024];             /* sent, not yet acknowledged, from snd_una */
    uint32_t sbuf_len;
    uint64_t rto_at;
    int rto_ms;
    uint8_t *ring;
    uint64_t head, tail;            /* bytes put in / taken out of ring */
    uint64_t want;                  /* v2: batch reader wake-up threshold (cuts futex storms ~45x) */
    int ack_due, peer_fin, reset, fin_sent, worker_started, worker_done;
    uint64_t born, last_rx, done_at;
    uint64_t last_new, deaf_since;  /* new data last came; old data resent to us since */
    int deaf_count, deaf_logged;
    conn_t conn;
} tcb_t;

static pthread_mutex_t ax_lock = PTHREAD_MUTEX_INITIALIZER;
static tcb_t ax_tcbs[MAX_TCB];
static uint16_t ax_ip_id;
static int ax_up;                   /* the adapter is open */
static uint8_t ax_peers[4][6];      /* MACs seen: more than one means a network, not a cable */
static int ax_peer_count, ax_dhcp_off;
static uint8_t ax_txbuf[2048];
static uint64_t ax_rx_frames, ax_rx_bytes, ax_drops, ax_dupacks;
static uint64_t ax_rx_batches;     /* USB transfers read from the adapter */
static uint64_t ax_acks_held;      /* ACKs left for the next batch to carry */

/* The TX queue: frames put in under ax_lock, written by ax_tx_flush with
 * only txq_lock held around the queue itself, never around a write. */
static pthread_mutex_t txq_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t (*txq)[TX_SLOT];
static uint16_t txq_len[TXQ_SLOTS];
static unsigned txq_head, txq_tail;
static int tx_open;                 /* frames may be written to the adapter */
static int tx_writing;              /* a thread is flushing the queue */
static int ax_reset_wanted;         /* the link thread resets the adapter */
static uint64_t ax_tx_batches;     /* USB transfers (or fifo write rounds) */
static uint64_t ax_tx_frames, ax_tx_full, ax_tx_slow, ax_tx_errors, ax_nomem, ax_resets, ax_arp_asks;
static uint64_t ax_last_new;        /* new data last came on any connection */
static uint64_t tx_write_start;     /* when the current write began */
static int tx_gen;                  /* a flusher whose number this isn't stops */
static uint64_t arp_times[ARP_DEAF];  /* the latest asks for our address */
static void ax_want_reset(const char *why);
static void ax_tx_flush(void);

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xff; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v & 0xff; }

static uint32_t csum_add(uint32_t sum, const uint8_t *p, size_t len) {
    while (len > 1) {
        sum += (uint32_t)p[0] << 8 | p[1];
        p += 2;
        len -= 2;
    }
    if (len) sum += (uint32_t)p[0] << 8;
    return sum;
}

static uint16_t csum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t l4_csum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *seg, size_t len) {
    uint8_t pseudo[12];
    put32(pseudo, src);
    put32(pseudo + 4, dst);
    pseudo[8] = 0;
    pseudo[9] = proto;
    put16(pseudo + 10, (uint16_t)len);
    return csum_fold(csum_add(csum_add(0, pseudo, 12), seg, len));
}

/* Queues one Ethernet frame for ax_tx_flush (the caller holds ax_lock):
 * eth points at ax_txbuf + 8, len is the frame's length. */
static void ax_send_frame(size_t len) {
    if (!ax_up) return;
    if (len < 60) {
        memset(ax_txbuf + 8 + len, 0, 60 - len);
        len = 60;
    }
    uint32_t hdr0 = (uint32_t)len, hdr1 = 0;
    size_t total = len + 8;
    if (total % (size_t)ax_dev.out_max == 0) {
        hdr1 |= AXGE_PADDING;        /* as Linux: the chip skips one byte after */
        ax_txbuf[total++] = 0;
    }
    uint8_t *h = ax_txbuf;
    h[0] = hdr0; h[1] = hdr0 >> 8; h[2] = hdr0 >> 16; h[3] = hdr0 >> 24;
    h[4] = hdr1; h[5] = hdr1 >> 8; h[6] = hdr1 >> 16; h[7] = hdr1 >> 24;
    pthread_mutex_lock(&txq_lock);
    if (!tx_open || txq_head - txq_tail >= TXQ_SLOTS) {
        ax_tx_full++;                /* lost: TCP resends, the PC asks again */
    } else {
        unsigned slot = txq_head++ % TXQ_SLOTS;
        memcpy(txq[slot], ax_txbuf, total);
        txq_len[slot] = (uint16_t)total;
    }
    pthread_mutex_unlock(&txq_lock);
}

/* Fills Ethernet + IPv4 headers in ax_txbuf; returns where the payload goes. */
static uint8_t *ax_ip_header(const uint8_t *dst_mac, uint32_t src, uint32_t dst, uint8_t proto, size_t payload) {
    uint8_t *eth = ax_txbuf + 8;
    memcpy(eth, dst_mac, 6);
    memcpy(eth + 6, ax_dev.mac, 6);
    put16(eth + 12, 0x0800);
    uint8_t *ip = eth + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    put16(ip + 2, (uint16_t)(20 + payload));
    put16(ip + 4, ax_ip_id++);
    put16(ip + 6, 0x4000);           /* don't fragment */
    ip[8] = 64;
    ip[9] = proto;
    put16(ip + 10, 0);
    put32(ip + 12, src);
    put32(ip + 16, dst);
    put16(ip + 10, csum_fold(csum_add(0, ip, 20)));
    return ip + 20;
}

static uint32_t tcb_window(tcb_t *t) {
    uint64_t free_bytes = RING_SIZE - (t->head - t->tail);
    uint32_t max = t->wscale_ok ? (65535u << WSCALE) : 65535u;
    return free_bytes > max ? max : (uint32_t)free_bytes;
}

/* One TCP segment on t, with len bytes of data. SYNs carry MSS, window
 * scale and SACK-permitted; ACKs carry SACK blocks while data waits past a
 * gap, the latest first. */
static void tcp_send(tcb_t *t, uint8_t flags, uint32_t seq, const uint8_t *data, size_t len) {
    uint8_t o[40];
    size_t opt = 0;
    if (flags & TH_SYN) {
        uint8_t syn[12] = {2, 4, MSS >> 8, MSS & 0xff, 1, 3, 3, WSCALE, 1, 1, 4, 2};
        if (!t->wscale_ok) syn[5] = syn[6] = syn[7] = 1;
        if (!t->sack_ok) syn[10] = syn[11] = 1;
        memcpy(o, syn, 12);
        opt = 12;
    } else if (t->sack_ok && t->ooo_count) {
        int blocks = t->ooo_count < 3 ? t->ooo_count : 3;
        o[0] = o[1] = 1;
        o[2] = 5;
        o[3] = (uint8_t)(2 + 8 * blocks);
        int order[3] = {t->ooo_recent, -1, -1}, used = 1;
        for (int i = 0; i < t->ooo_count && used < blocks; i++)
            if (i != t->ooo_recent) order[used++] = i;
        for (int b = 0; b < blocks; b++) {
            put32(o + 4 + 8 * b, t->ooo[order[b]][0]);
            put32(o + 8 + 8 * b, t->ooo[order[b]][1]);
        }
        opt = 4 + 8 * (size_t)blocks;
    }
    uint8_t *tcp = ax_ip_header(t->peer_mac, t->local_ip, t->peer_ip, 6, 20 + opt + len);
    put16(tcp, t->local_port);
    put16(tcp + 2, t->peer_port);
    put32(tcp + 4, seq);
    put32(tcp + 8, (flags & TH_ACK) ? t->rcv_nxt : 0);
    tcp[12] = (uint8_t)((20 + opt) / 4) << 4;
    tcp[13] = flags;
    uint32_t wnd = tcb_window(t);
    uint32_t field = (flags & TH_SYN) ? (wnd > 65535 ? 65535 : wnd) : t->wscale_ok ? wnd >> WSCALE : wnd;
    if (!(flags & TH_SYN)) t->adv_right = t->rcv_nxt + (t->wscale_ok ? field << WSCALE : field);
    put16(tcp + 14, (uint16_t)field);
    put16(tcp + 16, 0);
    put16(tcp + 18, 0);
    if (opt) memcpy(tcp + 20, o, opt);
    if (len) memcpy(tcp + 20 + opt, data, len);
    put16(tcp + 16, l4_csum(t->local_ip, t->peer_ip, 6, tcp, 20 + opt + len));
    ax_send_frame(14 + 20 + 20 + opt + len);
    t->ack_due = 0;
}

static void tcp_send_ack(tcb_t *t) {
    tcp_send(t, TH_ACK, t->snd_nxt, NULL, 0);
}

/* A reset for a segment that belongs to no connection */
static void tcp_reset_for(const uint8_t *src_mac, uint32_t src, uint32_t dst, const uint8_t *in, size_t seg_len) {
    uint8_t flags = in[13];
    if (flags & TH_RST) return;
    tcb_t t;
    memset(&t, 0, sizeof(t));
    memcpy(t.peer_mac, src_mac, 6);
    t.peer_ip = src;
    t.local_ip = dst;
    t.peer_port = get16(in);
    t.local_port = get16(in + 2);
    t.head = t.tail = 0;
    if (flags & TH_ACK) {
        tcp_send(&t, TH_RST, get32(in + 8), NULL, 0);
    } else {
        t.rcv_nxt = get32(in + 4) + (uint32_t)seg_len + ((flags & TH_SYN) ? 1 : 0) + ((flags & TH_FIN) ? 1 : 0);
        tcp_send(&t, TH_RST | TH_ACK, 0, NULL, 0);
    }
}

static int ax_read_all(conn_t *c, void *buf, size_t len);

/* Copies n bytes to stream position pos of t's ring. */
static void ring_put(tcb_t *t, uint64_t pos, const uint8_t *src, size_t n) {
    size_t at = (size_t)(pos & (RING_SIZE - 1));
    size_t first = RING_SIZE - at < n ? RING_SIZE - at : n;
    memcpy(t->ring + at, src, first);
    memcpy(t->ring, src + first, n - first);
}

static void rcv_advance(tcb_t *t, uint32_t n) {
    t->head += n;
    t->rcv_nxt += n;
    ax_rx_bytes += n;
}

/* Notes [start, end) as held past a gap: ranges stay sorted and merged. */
static void ooo_add(tcb_t *t, uint32_t start, uint32_t end) {
    int i = 0;
    while (i < t->ooo_count && (int32_t)(t->ooo[i][1] - start) < 0) i++;
    if (i < t->ooo_count && (int32_t)(t->ooo[i][0] - end) <= 0) {
        /* overlaps or touches range i: grow it, then swallow those after */
        if ((int32_t)(start - t->ooo[i][0]) < 0) t->ooo[i][0] = start;
        if ((int32_t)(end - t->ooo[i][1]) > 0) t->ooo[i][1] = end;
        while (i + 1 < t->ooo_count && (int32_t)(t->ooo[i + 1][0] - t->ooo[i][1]) <= 0) {
            if ((int32_t)(t->ooo[i + 1][1] - t->ooo[i][1]) > 0) t->ooo[i][1] = t->ooo[i + 1][1];
            memmove(t->ooo[i + 1], t->ooo[i + 2], sizeof(t->ooo[0]) * (size_t)(t->ooo_count - i - 2));
            t->ooo_count--;
        }
    } else {
        if (t->ooo_count == MAX_OOO) return;     /* not noted: resent later */
        memmove(t->ooo[i + 1], t->ooo[i], sizeof(t->ooo[0]) * (size_t)(t->ooo_count - i));
        t->ooo[i][0] = start;
        t->ooo[i][1] = end;
        t->ooo_count++;
    }
    t->ooo_recent = i;
}
static void ax_ack(conn_t *c, int ok);
static void ax_reply(conn_t *c, const void *buf, size_t len);

static void *ax_worker(void *arg) {
    tcb_t *t = arg;
    pin_thread(other_cpus_mask());   /* not on the RX thread's CPU, which started it */
    pump_label = "AX88179";
    serve_pumped(&t->conn);   /* receiver 37: its frames opened and written side by side */
    pthread_mutex_lock(&ax_lock);
    t->worker_done = 1;
    t->done_at = now_ms();
    if (!t->reset && t->state == TCB_ESTABLISHED) {
        tcp_send(t, TH_FIN | TH_ACK, t->snd_nxt, NULL, 0);
        t->snd_nxt++;
        t->fin_sent = 1;
        if (!t->rto_at) t->rto_at = now_ms() + (uint64_t)t->rto_ms;
    }
    pthread_mutex_unlock(&ax_lock);
    ax_tx_flush();
    return NULL;
}

static void tcb_free(tcb_t *t) {
    free(t->ring);
    t->ring = NULL;
    t->state = TCB_FREE;
}

static void tcp_input(const uint8_t *src_mac, uint32_t src, uint32_t dst, const uint8_t *tcp, size_t len) {
    if (len < 20) return;
    size_t off = (size_t)(tcp[12] >> 4) * 4;
    if (off < 20 || off > len) return;
    if (l4_csum(src, dst, 6, tcp, len) != 0) {
        ax_drops++;
        return;
    }
    uint16_t sport = get16(tcp), dport = get16(tcp + 2);
    uint32_t seq = get32(tcp + 4), ack = get32(tcp + 8);
    uint8_t flags = tcp[13];
    const uint8_t *data = tcp + off;
    size_t data_len = len - off;

    tcb_t *t = NULL, *spare = NULL;
    for (int i = 0; i < MAX_TCB; i++) {
        tcb_t *c = &ax_tcbs[i];
        if (c->state == TCB_FREE) {
            if (!spare) spare = c;
            continue;
        }
        if (c->peer_ip == src && c->peer_port == sport && c->local_port == dport && c->local_ip == dst) {
            t = c;
            break;
        }
    }

    if (!t) {
        if ((flags & (TH_SYN | TH_ACK | TH_RST)) == TH_SYN && dport == LISTEN_PORT && !spare) {
            static uint64_t full_logged;
            if (!full_logged++) ax_log("all %d connection slots in use: a new one refused", MAX_TCB);
        }
        if ((flags & (TH_SYN | TH_ACK | TH_RST)) != TH_SYN || dport != LISTEN_PORT || !spare) {
            tcp_reset_for(src_mac, src, dst, tcp, data_len);
            return;
        }
        t = spare;
        uint8_t *ring = malloc(RING_SIZE);
        if (!ring) {
            if (!ax_nomem++) ax_log("out of memory for a new connection: refused");
            tcp_reset_for(src_mac, src, dst, tcp, data_len);
            return;
        }
        memset((uint8_t *)t + offsetof(tcb_t, state), 0, sizeof(*t) - offsetof(tcb_t, state));
        t->ring = ring;
        t->born = t->last_rx = t->last_new = now_ms();
        t->state = TCB_SYN_RCVD;
        memcpy(t->peer_mac, src_mac, 6);
        t->peer_ip = src;
        t->local_ip = dst;
        t->peer_port = sport;
        t->local_port = dport;
        t->rcv_nxt = seq + 1;
        /* the peer's options: window scaling only when it offers it too */
        for (size_t at = 20; at < off;) {
            uint8_t kind = tcp[at];
            if (kind == 0) break;
            if (kind == 1) { at++; continue; }
            if (at + 1 >= off || tcp[at + 1] < 2) break;
            if (kind == 3) t->wscale_ok = 1;
            if (kind == 4) t->sack_ok = 1;
            at += tcp[at + 1];
        }
        t->iss = (uint32_t)now_ms() * 2654435761u ^ ((uint32_t)sport << 16);
        t->snd_una = t->iss;
        t->snd_nxt = t->iss + 1;
        t->rto_ms = RTO_MIN_MS * 2;
        t->rto_at = now_ms() + (uint64_t)t->rto_ms;
        t->conn.read_all = ax_read_all;
        t->conn.ack = ax_ack;
        t->conn.sock = -1;
        t->conn.pad = 0;
        t->conn.usb = t;
        t->conn.reply = ax_reply;
        tcp_send(t, TH_SYN | TH_ACK, t->iss, NULL, 0);
        ax_log("connection from %u.%u.%u.%u:%u", src >> 24, src >> 16 & 255, src >> 8 & 255, src & 255, sport);
        return;
    }

    if (flags & TH_RST) {
        t->reset = 1;
        t->state = TCB_CLOSED;
        pthread_cond_broadcast(&t->cv);
        if (!t->worker_started) tcb_free(t);
        return;
    }
    if (flags & TH_SYN) {
        if (t->state == TCB_SYN_RCVD) tcp_send(t, TH_SYN | TH_ACK, t->iss, NULL, 0);
        else tcp_send_ack(t);
        return;
    }
    if (!(flags & TH_ACK)) return;
    memcpy(t->peer_mac, src_mac, 6);
    t->last_rx = now_ms();

    if (t->state == TCB_SYN_RCVD) {
        if (ack != t->iss + 1) {
            tcp_reset_for(src_mac, src, dst, tcp, data_len);
            return;
        }
        t->state = TCB_ESTABLISHED;
        t->snd_una = ack;
        t->rto_at = 0;
        t->rto_ms = RTO_MIN_MS;
        pthread_t tid;
        if (pthread_create(&tid, NULL, ax_worker, t) != 0) {
            tcp_send(t, TH_RST | TH_ACK, t->snd_nxt, NULL, 0);
            tcb_free(t);
            return;
        }
        pthread_detach(tid);
        t->worker_started = 1;
    }

    /* what the peer acknowledges of ours */
    int32_t acked = (int32_t)(ack - t->snd_una);
    if (acked > 0 && (int32_t)(ack - t->snd_nxt) <= 0) {
        uint32_t data_acked = (uint32_t)acked;
        if (data_acked > t->sbuf_len) data_acked = t->sbuf_len;   /* the rest is our FIN */
        memmove(t->sbuf, t->sbuf + data_acked, t->sbuf_len - data_acked);
        t->sbuf_len -= data_acked;
        t->snd_una = ack;
        t->rto_ms = RTO_MIN_MS;
        t->rto_at = t->snd_una == t->snd_nxt ? 0 : now_ms() + (uint64_t)t->rto_ms;
    }

    if (!data_len && !(flags & TH_FIN)) return;
    if (t->state != TCB_ESTABLISHED) {
        if (data_len) tcp_send_ack(t);
        return;
    }
    /* Data lands in ring where it belongs, also past a gap (then noted in
     * ooo, and SACKed); rcv_nxt moves once the gap is filled. */
    int32_t ahead = (int32_t)(seq - t->rcv_nxt);
    int all_old = (int32_t)(seq + (uint32_t)data_len - t->rcv_nxt) <= 0;   /* not a window probe */
    const uint8_t *p = data;
    size_t n = data_len;
    if (ahead < 0) {
        size_t skip = (size_t)(-(int64_t)ahead);
        if (skip >= n) n = 0;
        else p += skip, n -= skip;
        ahead = 0;
    }
    if (data_len && all_old) {
        /* all of it acknowledged already: the PC resends, so our ACKs are
         * lost. Only when NO connection got anything new for DEAF_MS is the
         * adapter's TX stuck: while another one moves, frames do reach the
         * PC (v4.45 reset a lane that ran clean, over one connection the PC
         * kept resending to while the others worked) */
        uint64_t now = t->last_rx;
        if (!t->deaf_since) t->deaf_since = now;
        if (++t->deaf_count >= 3 && now - t->deaf_since >= DEAF_MS && now - t->last_new >= DEAF_MS) {
            if (!t->deaf_logged) {
                t->deaf_logged = 1;
                ax_log("connection %u: the PC resends data acknowledged up to %u (got %u+%zu), window %u",
                       t->peer_port, t->rcv_nxt, seq, data_len, tcb_window(t));
            }
            if (now - ax_last_new >= DEAF_MS) {
                t->deaf_since = 0;
                t->deaf_count = 0;
                ax_want_reset("the PC keeps resending data it was told arrived, and nothing new comes");
            }
        }
    } else if (data_len) {
        t->last_new = ax_last_new = t->last_rx;
        t->deaf_since = 0;
        t->deaf_count = 0;
    }
    uint64_t space = RING_SIZE - (t->head - t->tail);
    if ((uint64_t)ahead + n > space) n = space > (uint64_t)ahead ? (size_t)(space - (uint64_t)ahead) : 0;
    int now_ack = !n || ahead > 0 || t->ooo_count;
    if (n && ahead == 0) {
        ring_put(t, t->head, p, n);
        rcv_advance(t, (uint32_t)n);
        while (t->ooo_count && (int32_t)(t->ooo[0][0] - t->rcv_nxt) <= 0) {
            int32_t extra = (int32_t)(t->ooo[0][1] - t->rcv_nxt);
            if (extra > 0) rcv_advance(t, (uint32_t)extra);
            memmove(t->ooo[0], t->ooo[1], sizeof(t->ooo[0]) * (size_t)--t->ooo_count);
            t->ooo_recent = 0;
        }
        if (t->want && t->head - t->tail >= t->want) {
            t->want = 0;
            pthread_cond_signal(&t->cv);
        }
    } else if (n) {
        ring_put(t, t->head + (uint64_t)ahead, p, n);
        ooo_add(t, t->rcv_nxt + (uint32_t)ahead, t->rcv_nxt + (uint32_t)ahead + (uint32_t)n);
        ax_dupacks++;
    }
    if ((flags & TH_FIN) && (uint32_t)(seq + data_len) == t->rcv_nxt && !t->peer_fin) {
        t->rcv_nxt++;
        t->peer_fin = 1;
        pthread_cond_broadcast(&t->cv);
        now_ack = 1;
    }
    if (now_ack)
        tcp_send_ack(t);     /* a gap, a repeat, a full window or a FIN: say where we are now */
    else
        if (!t->ack_due) t->ack_due = 1;   /* acknowledged once the USB batch is done (2: one held already) */
}

/* The DHCP server: the PC's adapter gets PC_IP without any setup. */
static void dhcp_input(const uint8_t *src_mac, const uint8_t *msg, size_t len) {
    if (ax_dhcp_off || len < 240 || msg[0] != 1 || get32(msg + 236) != 0x63825363) return;
    int type = 0;
    uint32_t requested = 0;
    for (size_t at = 240; at < len && msg[at] != 255;) {
        if (msg[at] == 0) { at++; continue; }
        if (at + 1 >= len || at + 2 + msg[at + 1] > len) break;
        if (msg[at] == 53 && msg[at + 1] >= 1) type = msg[at + 2];
        if (msg[at] == 50 && msg[at + 1] == 4) requested = get32(msg + at + 2);
        at += 2 + msg[at + 1];
    }
    int reply;
    if (type == 1) reply = 2;                                       /* DISCOVER: OFFER */
    else if (type == 3) reply = requested && requested != PC_IP ? 6 : 5;   /* REQUEST: ACK, or NAK */
    else if (type == 8) reply = 5;                                  /* INFORM: ACK */
    else return;

    static const uint8_t broadcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    size_t size = 300;
    uint8_t *udp = ax_ip_header(broadcast, AX_IP, 0xFFFFFFFFu, 17, 8 + size);
    uint8_t *out = udp + 8;
    memset(out, 0, size);
    out[0] = 2;
    out[1] = 1;
    out[2] = 6;
    memcpy(out + 4, msg + 4, 4);           /* xid */
    memcpy(out + 10, msg + 10, 2);         /* flags */
    if (type == 8) memcpy(out + 12, msg + 12, 4);
    else if (reply != 6) put32(out + 16, PC_IP);
    put32(out + 20, AX_IP);
    memcpy(out + 28, msg + 28, 16);        /* chaddr */
    put32(out + 236, 0x63825363);
    uint8_t *o = out + 240;
    *o++ = 53; *o++ = 1; *o++ = (uint8_t)reply;
    *o++ = 54; *o++ = 4; put32(o, AX_IP); o += 4;
    if (reply != 6) {
        *o++ = 1; *o++ = 4; put32(o, AX_MASK); o += 4;
        if (type != 8) { *o++ = 51; *o++ = 4; put32(o, 86400); o += 4; }
    }
    *o++ = 255;
    put16(udp, 67);
    put16(udp + 2, 68);
    put16(udp + 4, (uint16_t)(8 + size));
    put16(udp + 6, 0);
    ax_send_frame(14 + 20 + 8 + size);
    ax_log("DHCP %s to %02x:%02x:%02x:%02x:%02x:%02x", reply == 2 ? "offer" : reply == 5 ? "ack" : "nak",
           src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
}

static void note_peer(const uint8_t *mac) {
    if (mac[0] & 1) return;
    for (int i = 0; i < ax_peer_count; i++)
        if (!memcmp(ax_peers[i], mac, 6)) return;
    if (ax_peer_count < 4) memcpy(ax_peers[ax_peer_count++], mac, 6);
    if (ax_peer_count > 1 && !ax_dhcp_off) {
        ax_dhcp_off = 1;
        ax_log("more than one machine on the cable: a network, not a PC; the DHCP server stays off");
    }
}

static void ax_frame(const uint8_t *eth, size_t len) {
    if (len < 14) return;
    ax_rx_frames++;
    const uint8_t *src_mac = eth + 6;
    uint16_t type = get16(eth + 12);
    note_peer(src_mac);
    if (type == 0x0806 && len >= 42) {
        const uint8_t *arp = eth + 14;
        if (get16(arp) != 1 || get16(arp + 2) != 0x0800 || get16(arp + 6) != 1) return;
        uint32_t asked = get32(arp + 24);
        if (asked != AX_IP && asked != AX_LL_IP) return;
        if (get16(arp + 6) == 1) {
            /* a PC that asks again and again didn't get our answers */
            uint64_t now = now_ms();
            ax_arp_asks++;
            memmove(arp_times, arp_times + 1, sizeof(arp_times) - sizeof(arp_times[0]));
            arp_times[ARP_DEAF - 1] = now;
            if (arp_times[0] && now - arp_times[0] <= DEAF_MS) {
                memset(arp_times, 0, sizeof(arp_times));
                ax_want_reset("the PC keeps asking for our address");
            }
        }
        uint8_t *out = ax_txbuf + 8;
        memcpy(out, src_mac, 6);
        memcpy(out + 6, ax_dev.mac, 6);
        put16(out + 12, 0x0806);
        uint8_t *r = out + 14;
        put16(r, 1);
        put16(r + 2, 0x0800);
        r[4] = 6;
        r[5] = 4;
        put16(r + 6, 2);
        memcpy(r + 8, ax_dev.mac, 6);
        put32(r + 14, asked);
        memcpy(r + 18, arp + 8, 10);       /* their MAC and IP */
        ax_send_frame(42);
        return;
    }
    if (type != 0x0800 || len < 34) return;
    const uint8_t *ip = eth + 14;
    size_t ihl = (size_t)(ip[0] & 15) * 4;
    size_t total = get16(ip + 2);
    if ((ip[0] >> 4) != 4 || ihl < 20 || total < ihl || 14 + total > len) return;
    if (get16(ip + 6) & 0x3fff) return;    /* fragments: never needed here */
    if (csum_fold(csum_add(0, ip, ihl)) != 0) {
        ax_drops++;
        return;
    }
    uint32_t src = get32(ip + 12), dst = get32(ip + 16);
    const uint8_t *body = ip + ihl;
    size_t body_len = total - ihl;
    if (ip[9] == 17 && body_len >= 8 && get16(body + 2) == 67) {
        dhcp_input(src_mac, body + 8, body_len - 8);
        return;
    }
    if (dst != AX_IP && dst != AX_LL_IP) return;
    if (ip[9] == 6) {
        tcp_input(src_mac, src, dst, body, body_len);
    } else if (ip[9] == 1 && body_len >= 8 && body[0] == 8 && body_len <= 1400) {
        uint8_t *icmp = ax_ip_header(src_mac, dst, src, 1, body_len);
        memcpy(icmp, body, body_len);
        icmp[0] = 0;
        put16(icmp + 2, 0);
        put16(icmp + 2, csum_fold(csum_add(0, icmp, body_len)));
        ax_send_frame(14 + 20 + body_len);
    }
}

static uint32_t le32(const uint8_t *p) {
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* One USB batch from the chip: [frames, 8-byte aligned][4-byte header per
 * frame][count | header offset << 16] (if_axge.c's axge_rx_frame) */
static void ax_batch(const uint8_t *buf, size_t len) {
    if (len < 4) return;
    uint32_t rx = le32(buf + len - 4);
    uint32_t count = rx & 0xffff, hdr_off = rx >> 16, end = hdr_off, pos = 0;
    while (count--) {
        if (hdr_off + 4 > len) break;
        uint32_t st = le32(buf + hdr_off);
        hdr_off += 4;
        uint32_t frame_len = (st >> 16) & 0x1fff;
        if (!frame_len) continue;          /* newer firmware's dummy headers */
        if (pos + frame_len > end) break;
        if (st & (AXGE_RX_CRC_ERR | AXGE_RX_DROP_PKT)) ax_drops++;
        else ax_frame(buf + pos, frame_len);
        pos += (frame_len + 7) & ~7u;
    }
}

/* The size of the batch ending at buf + len, from its trailer; 0 if it
 * doesn't look like one. */
static size_t batch_size(const uint8_t *buf, size_t len) {
    if (len < 4) return 0;
    uint32_t rx = le32(buf + len - 4);
    size_t count = rx & 0xffff, hdr_off = rx >> 16;
    size_t size = hdr_off + 4 * count + 4;
    return count && !(hdr_off & 7) && size <= len ? size : 0;
}

/* What one read gave: one batch, as ugen keeps transfers apart; but should
 * a read ever join several, they are split from the back, when the whole
 * read divides into batches exactly. Then the waiting connections get
 * their ACKs. */
static void ax_read_done(const uint8_t *buf, size_t len) {
    static int joined_logged;
    size_t ends[64], n = 0, left = len;
    while (left && n < 64) {
        size_t size = batch_size(buf, left);
        if (!size) break;
        ends[n++] = left;
        left -= size;
    }
    if (n > 1 && left == 0) {
        if (!joined_logged) ax_log("a read held %zu USB batches: split", n);
        joined_logged = 1;
        size_t start = 0;
        while (n--) {
            ax_batch(buf + start, ends[n] - start);
            start = ends[n];
        }
    } else {
        ax_batch(buf, len);
    }
    /* Every USB transfer is a chance for the console to trip (v4.82: ~8.9M
     * of them for 42 GB, half of them ACKs), so a batch's ACKs wait for the
     * next batch when one is already waiting to be read, never twice in a row */
    struct pollfd pfd = {ax_dev.in_fd, POLLIN, 0};
    int more = ax_dev.in_fd >= 0 && poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN);
    for (int i = 0; i < MAX_TCB; i++) {
        tcb_t *t = &ax_tcbs[i];
        if (t->state != TCB_ESTABLISHED || !t->ack_due) continue;
        if (more && t->ack_due == 1) {
            t->ack_due = 2;
            ax_acks_held++;
        } else {
            tcp_send_ack(t);
        }
    }
}

/* ---- conn_t for serve() --------------------------------------------- */

static int ax_read_all(conn_t *c, void *out, size_t len) {
    tcb_t *t = c->usb;
    uint8_t *dst = out;
    pthread_mutex_lock(&ax_lock);
    while (len) {
        uint64_t have = t->head - t->tail;
        /* v2: batch wake-ups at 64 KB (capped by len and RING_SIZE/4) with 200 ms timedwait */
        uint64_t need = 65536u;
        if (need > len) need = len;
        if (need > RING_SIZE / 4) need = RING_SIZE / 4;
        if (!need) need = 1;
        if (have < need) {
            if (t->peer_fin || t->reset || !ax_up) {
                if (have) goto take;
                t->want = 0;
                pthread_mutex_unlock(&ax_lock);
                return -1;
            }
            t->want = need;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            int wrc = pthread_cond_timedwait(&t->cv, &ax_lock, &ts);
            if (wrc == ETIMEDOUT && (t->head - t->tail) > 0) {
                have = t->head - t->tail;
                goto take;
            }
            continue;
        }
    take:
        t->want = 0;
        size_t at = (size_t)(t->tail & (RING_SIZE - 1));
        size_t n = have < len ? (size_t)have : len;
        if (n > RING_SIZE - at) n = RING_SIZE - at;
        pthread_mutex_unlock(&ax_lock);
        memcpy(dst, t->ring + at, n);   /* the RX thread only adds after head */
        pthread_mutex_lock(&ax_lock);
        t->tail += n;
        dst += n;
        len -= n;
        /* the window opened a good deal since it was last told: say so */
        if (t->state == TCB_ESTABLISHED) {
            uint32_t right = t->rcv_nxt + tcb_window(t);
            if ((int32_t)(right - t->adv_right) >= (int32_t)(RING_SIZE / 4)) tcp_send_ack(t);
        }
    }
    pthread_mutex_unlock(&ax_lock);
    ax_tx_flush();
    return 0;
}

static void ax_reply(conn_t *c, const void *buf, size_t len) {
    tcb_t *t = c->usb;
    pthread_mutex_lock(&ax_lock);
    if (t->state == TCB_ESTABLISHED && !t->reset && t->sbuf_len + len <= sizeof(t->sbuf)) {
        memcpy(t->sbuf + t->sbuf_len, buf, len);
        t->sbuf_len += (uint32_t)len;
        tcp_send(t, TH_ACK | TH_PSH, t->snd_nxt, buf, len);
        t->snd_nxt += (uint32_t)len;
        if (!t->rto_at) t->rto_at = now_ms() + (uint64_t)t->rto_ms;
    }
    pthread_mutex_unlock(&ax_lock);
    ax_tx_flush();
}

static void ax_ack(conn_t *c, int ok) {
    uint8_t byte = ok ? 1 : 0;
    ax_reply(c, &byte, 1);
}

/* ---- Threads -------------------------------------------------------- */

static pthread_mutex_t ax_dev_lock = PTHREAD_MUTEX_INITIALIZER;   /* the control pipe: link thread vs open/close */
static int ax_dev_ready;            /* open, and not reset yet */

/* Resends what wasn't acknowledged, frees finished connections, and logs
 * the lane's numbers every STATS_MS while it carries data. Never touches
 * the adapter itself (frames go to the TX queue). */
static void *ax_timer_thread(void *arg) {
    (void)arg;
    uint64_t last_stats = 0, last_bytes = 0, last_tx = 0;
    while (1) {
        usleep(50000);
        pthread_mutex_lock(&ax_lock);
        uint64_t now = now_ms();     /* after the lock: no stamp from the RX thread is newer */
        int up = ax_up, open_conns = 0;
        for (int i = 0; i < MAX_TCB; i++) {
            tcb_t *t = &ax_tcbs[i];
            if (t->state == TCB_FREE) continue;
            if (t->worker_done && (t->reset || t->snd_una == t->snd_nxt || now - t->done_at > 10000)) {
                tcb_free(t);
                continue;
            }
            if (t->state == TCB_SYN_RCVD && now - t->born > 20000) {
                tcb_free(t);
                continue;
            }
            open_conns++;
            /* a PC that went away without a word (cable pulled) */
            if (t->worker_started && !t->worker_done && !t->reset && now - t->last_rx > 120000) {
                ax_log("connection silent for 2 minutes: closed");
                t->reset = 1;
                pthread_cond_broadcast(&t->cv);
            }
            if (!t->rto_at || now < t->rto_at || t->reset) continue;
            if (t->state == TCB_SYN_RCVD) {
                tcp_send(t, TH_SYN | TH_ACK, t->iss, NULL, 0);
            } else {
                uint8_t fl = TH_ACK | (t->sbuf_len ? TH_PSH : 0);
                if (t->fin_sent) fl |= TH_FIN;
                tcp_send(t, fl, t->snd_una, t->sbuf, t->sbuf_len);
            }
            t->rto_ms = t->rto_ms * 2 > RTO_MAX_MS ? RTO_MAX_MS : t->rto_ms * 2;
            t->rto_at = now + (uint64_t)t->rto_ms;
        }
        uint64_t bytes = ax_rx_bytes, frames = ax_rx_frames, drops = ax_drops, gaps = ax_dupacks, rx_xfers = ax_rx_batches;
        uint64_t buffered = 0;      /* arrived, not yet taken by the writers */
        for (int i = 0; i < MAX_TCB; i++)
            if (ax_tcbs[i].ring) buffered += ax_tcbs[i].head - ax_tcbs[i].tail;
        pthread_mutex_unlock(&ax_lock);
        ax_tx_flush();               /* resends, and anything another flusher left */
        if (up && now - last_stats >= STATS_MS) {
            pthread_mutex_lock(&txq_lock);
            uint64_t tx = ax_tx_frames, full = ax_tx_full, slow = ax_tx_slow, errs = ax_tx_errors, xfers = ax_tx_batches;
            unsigned queued = txq_head - txq_tail;
            pthread_mutex_unlock(&txq_lock);
            if (bytes != last_bytes || tx != last_tx)
                ax_log("in: %llu frames, %llu MB (%.1f MB/s), %llu dropped, %llu gaps; out: %llu frames in %llu transfers%s "
                       "(waited %.0f us each), "
                       "%u queued, %llu lost to a full queue, %llu slow writes, %llu errors; %d connections; "
                       "%llu ARP asks, %llu resets; in %llu transfers, %.1f MB waiting to be written; %llu ACKs held for the next batch",
                       (unsigned long long)frames, (unsigned long long)(bytes >> 20),
                       last_stats ? (double)(bytes - last_bytes) / 1048576.0 * 1000.0 / (double)(now - last_stats) : 0.0,
                       (unsigned long long)drops, (unsigned long long)gaps, (unsigned long long)tx,
                       (unsigned long long)xfers, ax_dev.fs ? " (USB_FS)" : "",
                       xfers ? (double)ax_fs_wait_us / (double)xfers : 0.0, queued,
                       (unsigned long long)full, (unsigned long long)slow, (unsigned long long)errs, open_conns,
                       (unsigned long long)ax_arp_asks, (unsigned long long)ax_resets,
                       (unsigned long long)rx_xfers, (double)buffered / 1048576.0, (unsigned long long)ax_acks_held);
            last_bytes = bytes;
            last_tx = tx;
            last_stats = now;
        }
    }
    return NULL;
}

/* Asks the link thread to reset the adapter (any thread; cheap). */
static uint64_t ax_last_reset;
static unsigned ax_reset_count;
static uint64_t ax_reset_times[6];    /* the last six, for the cap of six an hour */
static void ax_want_reset(const char *why) {
    uint64_t now = now_ms();
    /* Each reset re-enumerates the adapter: further apart the more there
     * were (10 s, then 60 s, then 300 s), and never more than six an hour
     * (Muse's review, 2026-10-22). */
    uint64_t gap = ax_reset_count < 2 ? 10000 : ax_reset_count < 4 ? 60000 : 300000;
    if (ax_reset_wanted || (ax_last_reset && now - ax_last_reset < gap)) return;
    if (ax_reset_times[0] && now - ax_reset_times[0] < 3600000) {
        static uint64_t capped_logged;
        if (now - capped_logged > 600000) {
            capped_logged = now;
            ax_log("%s: not resetting, six resets in the last hour already", why);
        }
        return;
    }
    memmove(ax_reset_times, ax_reset_times + 1, sizeof(ax_reset_times) - sizeof(ax_reset_times[0]));
    ax_reset_times[5] = now;
    int cpu_c, soc_c;
    temperatures(&cpu_c, &soc_c);
    ax_log("reset #%u: %s (SoC %d C)", ++ax_reset_count, why, soc_c);
    ax_reset_wanted = 1;
}

/* Writes the queued frames, in order. Called with no lock held, after
 * frames were queued; while another thread is at it, that one writes them. */
static void ax_tx_flush(void) {
    static uint8_t batch[TX_BATCH][TX_SLOT];   /* used only by the one flusher */
    static uint8_t *frames[TX_BATCH];
    static uint32_t lens[TX_BATCH];
    static int error_logged;
    int fs_failed = 0;
    pthread_mutex_lock(&txq_lock);
    if (tx_writing) {
        pthread_mutex_unlock(&txq_lock);
        return;
    }
    tx_writing = 1;
    int gen = tx_gen;
    while (tx_open && txq_head != txq_tail) {
        int n = 0;
        while (n < TX_BATCH && txq_head != txq_tail) {
            unsigned slot = txq_tail++ % TXQ_SLOTS;
            lens[n] = txq_len[slot];
            memcpy(batch[n], txq[slot], lens[n]);
            frames[n] = batch[n];
            n++;
        }
        tx_write_start = now_ms();
        pthread_mutex_unlock(&txq_lock);

        int failed = ax_dev_write_batch(&ax_dev, frames, lens, n) < 0;
        if (failed && ax_dev.fs) fs_failed = 1;
        int err = errno;
        uint64_t took = now_ms() - tx_write_start;

        pthread_mutex_lock(&txq_lock);
        if (gen != tx_gen) {         /* left behind in that write: the adapter was reopened */
            pthread_mutex_unlock(&txq_lock);
            return;
        }
        ax_tx_frames += (uint64_t)n;
        ax_tx_batches++;
        if (failed) {
            ax_tx_errors++;
            if (!error_logged++) ax_log("write to the adapter failed: errno %d", err);
        }
        if (took >= TX_SLOW_MS) {
            ax_tx_slow++;
            ax_log("a write to the adapter took %llu ms", (unsigned long long)took);
        }
    }
    if (!tx_open) error_logged = 0;
    tx_writing = 0;
    pthread_mutex_unlock(&txq_lock);
    if (fs_failed) ax_want_reset("a USB transfer to the adapter failed");
}

/* Polls the PHY each second (MSR and the RX batching follow the link),
 * watches for a write that never ends, and resets the adapter when asked.
 * Control requests time out on their own (ugen's 5 s); none of this holds
 * ax_lock. */
static void *ax_link_thread(void *arg) {
    (void)arg;
    uint64_t reset_at = 0;
    while (1) {
        usleep(500000);
        pthread_mutex_lock(&txq_lock);
        uint64_t stuck = tx_writing ? now_ms() - tx_write_start : 0;
        pthread_mutex_unlock(&txq_lock);
        if (stuck >= TX_STUCK_MS) {
            static uint64_t logged_for;
            if (logged_for != tx_write_start) {
                logged_for = tx_write_start;
                ax_want_reset("a write to the adapter hasn't ended in 2.5 s");
            }
        }
        pthread_mutex_lock(&ax_dev_lock);
        if (ax_dev_ready && ax_reset_wanted) {
            ax_reset_wanted = 0;
            ax_last_reset = now_ms();
            ax_resets++;
            if (ax_dev_reset(&ax_dev) == 0) {
                ax_dev_ready = 0;     /* gone until the RX thread opens it again */
                reset_at = now_ms();
                snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: reset, coming back");
            }
        } else if (ax_dev_ready) {
            static uint64_t last_poll;
            if (now_ms() - last_poll >= 1000) {
                ax_dev_poll_link(&ax_dev);
                last_poll = now_ms();
            }
        } else if (reset_at && now_ms() - reset_at > 15000 && ax_up) {
            ax_log("the adapter didn't go away after the reset: unplug it and plug it in again");
            snprintf(ax_status_text, sizeof(ax_status_text), "AX88179: stuck, unplug it and plug it in again");
            reset_at = 0;
        }
        if (!ax_up) reset_at = 0;
        pthread_mutex_unlock(&ax_dev_lock);
    }
    return NULL;
}

static void *ax_rx_thread(void *arg) {
    (void)arg;
    uint8_t *buf = malloc(RX_SIZE);
    txq = malloc(sizeof(*txq) * TXQ_SLOTS);
    if (!buf || !txq) {
        ax_log("out of memory: the AX88179 lane is off");
        return NULL;
    }
    for (int i = 0; i < MAX_TCB; i++) pthread_cond_init(&ax_tcbs[i].cv, NULL);
    pthread_t tid;
    if (pthread_create(&tid, NULL, ax_timer_thread, NULL) == 0) pthread_detach(tid);
    if (pthread_create(&tid, NULL, ax_link_thread, NULL) == 0) pthread_detach(tid);
    pin_thread(ax_cpu_mask());       /* after starting those: they share the other CPUs */
    int reported = 0, parked_said = 0;
    while (1) {
        /* 0.44: parked (the app is minimised): no adapter held, none looked for */
        if (lanes_parked()) {
            if (!parked_said) ax_log("parked: the app is in the background, the adapter is left alone");
            parked_said = 1;
            usleep(100000);
            continue;
        }
        if (parked_said) {
            ax_log("no longer parked: looking for the adapter again");
            parked_said = 0;
            reported = 0;
        }
        if (!lane_open_begin()) continue;
        pthread_mutex_lock(&ax_dev_lock);
        int opened = ax_dev_open(&ax_dev);
        ax_dev_ready = opened == 0;
        ax_reset_wanted = 0;
        pthread_mutex_unlock(&ax_dev_lock);
        if (opened >= 0) lane_holds_adapter();
        lane_open_end();
        if (opened < 0) {
            if (!reported) ax_log("no AX88179 adapter yet: looking every 2 seconds");
            reported = 1;
            sleep(2);
            continue;
        }
        reported = 0;
        ax_peer_count = 0;
        ax_dhcp_off = 0;
        pthread_mutex_lock(&txq_lock);
        txq_head = txq_tail = 0;
        tx_open = 1;
        pthread_mutex_unlock(&txq_lock);
        pthread_mutex_lock(&ax_lock);
        ax_up = 1;
        pthread_mutex_unlock(&ax_lock);
        while (1) {
            ssize_t n = ax_dev_read(&ax_dev, buf, RX_SIZE);
            if (n < 0) {
                if (errno == ECANCELED && lanes_parked())
                    ax_log("parking: the app went to the background, letting go of the adapter");
                else
                    ax_log("read from the adapter ended: errno %d", errno);
                break;
            }
            pthread_mutex_lock(&ax_lock);
            ax_rx_batches++;
            ax_read_done(buf, (size_t)n);
            pthread_mutex_unlock(&ax_lock);
            ax_tx_flush();           /* this batch's ACKs, before the next read */
        }
        /* The flusher lets go of the adapter first; a write that never ends
         * (the adapter gone mid-write) keeps its descriptor, not closed */
        pthread_mutex_lock(&txq_lock);
        tx_open = 0;
        txq_tail = txq_head;
        uint64_t wait_from = now_ms();
        while (tx_writing && now_ms() - wait_from < 3000) {
            pthread_mutex_unlock(&txq_lock);
            usleep(20000);
            pthread_mutex_lock(&txq_lock);
        }
        int orphan = tx_writing;
        if (orphan) {
            tx_gen++;                /* that flusher stops if its write ever ends */
            tx_writing = 0;
        }
        pthread_mutex_unlock(&txq_lock);
        if (orphan) {
            ax_log("a write to the adapter still hasn't ended: left behind");
            ax_dev.out_fd = -1;
        }
        pthread_mutex_lock(&ax_lock);
        ax_up = 0;
        for (int i = 0; i < MAX_TCB; i++) {
            tcb_t *t = &ax_tcbs[i];
            if (t->state == TCB_FREE) continue;
            t->reset = 1;
            pthread_cond_broadcast(&t->cv);
            if (!t->worker_started) tcb_free(t);
        }
        pthread_mutex_unlock(&ax_lock);
        pthread_mutex_lock(&ax_dev_lock);
        ax_dev_ready = 0;
        ax_dev_close(&ax_dev);
        pthread_mutex_unlock(&ax_dev_lock);
        lane_let_go();              /* 0.44: after the close */
        if (lanes_parked()) continue;
        sleep(1);
    }
    return NULL;
}

void ax_link_start(void) {
#ifdef MUX_TAP_TEST
    if (LANE_N > 1) {          /* tests: copy N on AX_TAP_N only when that is set */
        char name[16];
        snprintf(name, sizeof(name), "AX_TAP_%d", LANE_N);
        if (!getenv(name)) return;
    }
#endif
    pthread_t tid;
    if (pthread_create(&tid, NULL, ax_rx_thread, NULL) == 0) pthread_detach(tid);
}

/* copies 2 and 3 say which they are ("AX88179 #2: ...") */
const char *ax_link_status(void) {
    if (LANE_N == 1) return ax_status_text;
    static char tagged[300];
    const char *colon = strchr(ax_status_text, ':');
    int head = colon ? (int)(colon - ax_status_text) : (int)strlen(ax_status_text);
    snprintf(tagged, sizeof(tagged), "%.*s #%d%s", head, ax_status_text, LANE_N, colon ? colon : "");
    return tagged;
}

#else
void ax_link_start(void) {
}

const char *ax_link_status(void) {
    return "AX88179: not built in";
}
#endif
