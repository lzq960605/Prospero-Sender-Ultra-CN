/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Universal USB CDC-NCM / CDC-ECM Ethernet lane (ncm_link.c).
 *
 * Drives any standard USB-IF CDC-NCM (subclass 0x0D) or CDC-ECM (subclass 0x06)
 * Ethernet adapter plugged into the PS5 over FreeBSD's ugen USB_FS async path,
 * with zero vendor-specific register tables or firmware blobs.
 *
 * Tuned specifically for PS5 FW 11.40 kernel limits (usb_usbfs_limits_v2.md):
 *  - XHCI_MAX_TRANSFERS = 16 per bulk endpoint  -> hard cap NCM_RX_MAX = 16
 *  - USB_FS_OPEN max_bufsize = 256 KB (contig)  -> default 128 KB SS / 32 KB HS
 *    with ENOMEM step-down (128 -> 64 -> 32 -> 16 KB) + SET_NTB_INPUT_SIZE
 *  - xHCI IMOD = 0 (no HW interrupt coalescing) -> NCM NTB aggregation on RX/TX
 *    and ack_kb = 512 KB (2 ms timer) to avoid bulk-OUT ACK IRQ storms
 *  - Batched reader wakeups (64 KB t->want + 200 ms timedwait)
 *  - Native-driver priority: skips Realtek/AX88179/Prolific VID:PIDs and waits
 *    NCM_NATIVE_GRACE_MS (8 s) before claiming unknown VID:PIDs so native
 *    lanes (rtl_link.c, ax_link.c, usb_link.c) always get first pick.
 *
 * Included three times by mux_receiver.c (LANE_N 1..3 -> 10.0.7.2, 10.0.8.2,
 * 10.0.9.2; link-local 169.254.80.2, 81.2, 82.2; ncm-link[-2,-3].log).
 */
#if defined(__FreeBSD__) && !defined(MUX_NO_NCM) && __has_include(<dev/usb/usb_ioctl.h>)
#include <dirent.h>
#include <stdarg.h>
#include <time.h>
#include <stddef.h>
#include <poll.h>
#include <sched.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#include "lane_park.h"

#ifndef LANE_N
#define LANE_N 1
#endif
#define NCM_PICK(a, b, c, d) (LANE_N == 1 ? (a) : LANE_N == 2 ? (b) : LANE_N == 3 ? (c) : (d))
#define NCM_LOG NCM_PICK("/data/prospero-sender/ncm-link.log", \
                         "/data/prospero-sender/ncm-link-2.log", \
                         "/data/prospero-sender/ncm-link-3.log", \
                         "/data/prospero-sender/ncm-link-4.log")
#ifndef USB_SHORT_XFER_OK
#define USB_SHORT_XFER_OK 0x0004
#endif

/* Subnets: 10.0.7.2, 10.0.8.2, 10.0.9.2, 10.0.12.2 (no collision with LAN/AX/RTL) */
#define NCM_NET    NCM_PICK(7u, 8u, 9u, 12u)
#define NCM_IP     (0x0A000002u | (NCM_NET << 8))
#define NCM_PC_IP  (0x0A000001u | (NCM_NET << 8))
#define NCM_LL_NET NCM_PICK(80u, 81u, 82u, 84u)
#define NCM_LL_IP  (0xA9FE0002u | (NCM_LL_NET << 8))
#define NCM_MASK   0xFFFFFF00u

/* PS5 11.40 xHCI / USB_FS tuned limits */
#define NCM_RX_MAX           16u               /* XHCI_MAX_TRANSFERS = 16 hard cap */
#define NCM_TX_MAX           4u                /* bulk-OUT in-flight slots */
#define NCM_RX_SS_DEFAULT    (128u << 10)      /* 128 KB NTB on SuperSpeed (32 contig pages) */
#define NCM_RX_HS_DEFAULT    (32u << 10)       /* 32 KB NTB on High-Speed */
#define NCM_RX_MIN           (16u << 10)       /* 16 KB minimum NCM NTB */
#define NCM_TX_BUF_MAX       (16u << 10)       /* 16 KB TX NTB aggregation buffer */
#define NCM_ECM_RX_BUF       (4u << 10)        /* 4 KB per ECM transfer */
#define NCM_TX_TIMEOUT_MS    2000u
#define NCM_NATIVE_GRACE_MS  8000ull           /* let native drivers claim OEM dongles first */

/* TCP / IPv4 stack constants */
#define NCM_RING_SIZE        (4u << 20)        /* 4 MB per connection */
#define NCM_WSCALE           7                 /* 65535 << 7 covers 4 MB */
#define NCM_MAX_TCB          32
#define NCM_MAX_OOO          16
#define NCM_ACK_KB           512u              /* 512 KB batched ACKs (IMOD = 0 friendly) */
#define NCM_ACK_MS           2u                /* or flush ACKs after 2 ms */
#define NCM_WAKE_KB          64u               /* batched reader wakeup threshold */
#define NCM_RTO_MIN_MS       200u
#define NCM_RTO_MAX_MS       4000u
#define NCM_TXQ_SLOTS        1024
#define NCM_FRAME_MAX        2048u             /* safe for 1500-2000 B Ethernet frames */
#define NCM_STATS_MS         5000ull

/* USB CDC class / subclass / descriptor constants */
#define NCM_CLASS_COMM       0x02
#define NCM_CLASS_DATA       0x0A
#define NCM_SUBCLASS_ECM     0x06
#define NCM_SUBCLASS_NCM     0x0D
#define NCM_DESC_CS_IFACE    0x24
#define NCM_CS_UNION         0x06
#define NCM_CS_ETHERNET      0x0F
#define NCM_CS_NCM           0x1A

/* CDC-NCM / ECM class-specific control requests */
#define NCM_REQ_SET_PKT_FILTER     0x43
#define NCM_REQ_GET_NTB_PARAMS     0x80
#define NCM_REQ_GET_NTB_INPUT_SIZE 0x85
#define NCM_REQ_SET_NTB_INPUT_SIZE 0x86
#define NCM_REQ_SET_MAX_DGRAM_SIZE 0x88
#define NCM_PKT_FILTER_DEFAULT     0x000Cu     /* DIRECTED | BROADCAST */

/* NCM NTH/NDP signatures (little-endian) */
#define NCM_NTH16_SIG        0x484D434Eu       /* "NCMH" */
#define NCM_NDP16_SIG0       0x304D434Eu       /* "NCM0" */
#define NCM_NDP16_SIG1       0x314D434Eu       /* "NCM1" */
#define NCM_NTH32_SIG        0x686D636Eu       /* "ncmh" */
#define NCM_NDP32_SIG0       0x306D636Eu       /* "ncm0" */
#define NCM_NDP32_SIG1       0x316D636Eu       /* "ncm1" */

/* TCP flags */
#define NCM_FIN 0x01
#define NCM_SYN 0x02
#define NCM_RST 0x04
#define NCM_PSH 0x08
#define NCM_ACK 0x10

/* ---- helpers ------------------------------------------------------------ */

static uint64_t ncm_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static uint16_t ncm_get16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] << 8 | p[1]); }
static uint32_t ncm_get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void ncm_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void ncm_put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint16_t ncm_le16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8)); }
static uint32_t ncm_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void ncm_put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void ncm_put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t ncm_csum_add(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    while (n >= 2) {
        s += (uint32_t)p[0] << 8 | p[1];
        p += 2;
        n -= 2;
    }
    if (n) s += (uint32_t)p[0] << 8;
    return s;
}

static uint16_t ncm_csum_fold(uint32_t s) {
    while (s >> 16) s = (s & 0xffffu) + (s >> 16);
    return (uint16_t)~s;
}

static uint16_t ncm_l4_csum(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t *seg, size_t len) {
    uint32_t s = (src >> 16) + (src & 0xffffu) + (dst >> 16) + (dst & 0xffffu) + proto + (uint32_t)len;
    s += ncm_csum_add(seg, len);
    return ncm_csum_fold(s);
}

/* ---- logging & status --------------------------------------------------- */

static char ncm_status_text[160] = "CDC-NCM: not plugged in";
static const char ncm_claim_owner = 0;

static void ncm_log(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    time_t now = time(NULL);
    char stamp[32];
    strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&now));
    char line[600];
    int n = snprintf(line, sizeof(line), "%s [ncm%d] %s\n", stamp, LANE_N, msg);
    if (n > 0) live_line(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
    FILE *f = fopen(NCM_LOG, "a");
    if (!f) return;
    fputs(line, f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

/* ---- device state ------------------------------------------------------- */

typedef struct {
    int ctrl_fd;
    int bus, addr;
    uint32_t port_key;
    uint16_t vid, pid;
    int is_ncm;                /* 1 = CDC-NCM, 0 = CDC-ECM */
    int config_index;
    int comm_iface;
    int data_iface;
    int data_alt;
    int in_ep, out_ep;
    int in_max, out_max;       /* endpoint max packet size (512 HS / 1024 SS) */
    uint8_t mac[6];
    uint16_t mtu;              /* Ethernet payload MTU (typically 1500) */
    /* NCM parameters from GET_NTB_PARAMETERS */
    uint32_t ntb_in_max;
    uint32_t ntb_out_max;
    uint16_t ndp_out_div;
    uint16_t ndp_out_rem;
    uint16_t ndp_out_align;
    uint16_t ntb_out_max_dgrams;
    uint16_t tx_seq;
    /* USB_FS state */
    unsigned rx_n, tx_n;
    unsigned rx_sz, tx_sz;
    int wake_pipe[2];
} ncm_dev_t;

static ncm_dev_t ncm_dev;
static struct usb_fs_endpoint ncm_fs_ep[NCM_RX_MAX + NCM_TX_MAX];
static void *ncm_fs_ptr[NCM_RX_MAX + NCM_TX_MAX][1];
static uint32_t ncm_fs_len[NCM_RX_MAX + NCM_TX_MAX][1];
static uint8_t *ncm_rx_buf[NCM_RX_MAX];
static unsigned ncm_rx_buf_cap[NCM_RX_MAX];
static uint8_t ncm_tx_buf[NCM_TX_MAX][NCM_TX_BUF_MAX];
static uint8_t ncm_rx_busy[NCM_RX_MAX];
static uint8_t ncm_tx_busy[NCM_TX_MAX];
static volatile int ncm_dev_lost;

/* Native grace tracking: wait NCM_NATIVE_GRACE_MS for unknown VID:PIDs */
static struct {
    uint32_t key;
    uint64_t first_ms, last_ms;
} ncm_grace[16];

static int ncm_is_native_vidpid(uint16_t vid, uint16_t pid) {
    if (vid == 0x0bda) return 1;                                   /* Realtek -> rtl_link.c */
    if (vid == 0x0b95 && (pid == 0x1790 || pid == 0x179a)) return 1; /* AX88179 -> ax_link.c */
    if (vid == 0x067b && (pid == 0x27a1 || pid == 0x25a1)) return 1; /* Prolific -> usb_link.c */
    return 0;
}

static int ncm_grace_elapsed(uint32_t key) {
    uint64_t now = ncm_now_ms();
    int at = -1, free_at = -1, oldest = 0;
    for (int i = 0; i < 16; i++) {
        if (ncm_grace[i].key == key && ncm_grace[i].first_ms) at = i;
        if (!ncm_grace[i].first_ms && free_at < 0) free_at = i;
        if (ncm_grace[i].last_ms < ncm_grace[oldest].last_ms) oldest = i;
    }
    if (at < 0) {
        at = free_at >= 0 ? free_at : oldest;
        ncm_grace[at].key = key;
        ncm_grace[at].first_ms = now;
    } else if (now - ncm_grace[at].last_ms > 12000ull) {
        ncm_grace[at].first_ms = now;
    }
    ncm_grace[at].last_ms = now;
    return (now - ncm_grace[at].first_ms) >= NCM_NATIVE_GRACE_MS;
}

/* ---- USB control helpers ------------------------------------------------ */

static int ncm_ctrl_req(int fd, uint8_t bmReq, uint8_t bReq, uint16_t wVal,
                        uint16_t wIdx, void *data, uint16_t len) {
    struct usb_ctl_request req;
    memset(&req, 0, sizeof(req));
    req.ucr_request.bmRequestType = bmReq;
    req.ucr_request.bRequest = bReq;
    USETW(req.ucr_request.wValue, wVal);
    USETW(req.ucr_request.wIndex, wIdx);
    USETW(req.ucr_request.wLength, len);
    req.ucr_data = data;
    req.ucr_flags = USB_SHORT_XFER_OK;
    if (ioctl(fd, USB_DO_REQUEST, &req) < 0) return -1;
    return req.ucr_actlen;
}

static int ncm_hex_nibble(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int ncm_read_mac_string(int fd, uint8_t str_idx, uint8_t out[6]) {
    if (!str_idx) return -1;
    uint8_t raw[64];
    memset(raw, 0, sizeof(raw));
    int n = ncm_ctrl_req(fd, 0x80, 0x06, (uint16_t)(0x0300u | str_idx), 0x0409, raw, sizeof(raw));
    if (n < 26 || raw[1] != 0x03) return -1;
    /* UTF-16LE hex string: 12 hex chars at raw[2], raw[4], ..., raw[24] */
    for (int i = 0; i < 6; i++) {
        int hi = ncm_hex_nibble(raw[2 + i * 4]);
        int lo = ncm_hex_nibble(raw[4 + i * 4]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    if ((out[0] & 1) || !(out[0] | out[1] | out[2] | out[3] | out[4] | out[5])) return -1;
    return 0;
}

/* Parse one USB configuration descriptor looking for CDC-NCM or CDC-ECM.
 * Returns 1 if found (populating out fields), 0 otherwise. */
static int ncm_parse_config(const uint8_t *desc, size_t len, int want_ncm,
                            int *comm_if, int *data_if, int *data_alt,
                            int *in_ep, int *out_ep, int *in_max, int *out_max,
                            uint8_t *mac_idx, uint16_t *max_seg) {
    int found_comm = -1, slave_if = -1;
    uint8_t m_idx = 0;
    uint16_t seg = 1514;
    int cur_if = -1, cur_class = -1, cur_sub = -1;

    /* Pass 1: find CDC-NCM (0x0D) or CDC-ECM (0x06) comm interface & functional descriptors */
    for (size_t at = 0; at + 2 <= len && desc[at] >= 2; at += desc[at]) {
        uint8_t dlen = desc[at], dtype = desc[at + 1];
        if (at + dlen > len) break;
        if (dtype == UDESC_INTERFACE && dlen >= 9) {
            cur_if = desc[at + 2];
            cur_class = desc[at + 5];
            cur_sub = desc[at + 6];
            if (found_comm < 0 && cur_class == NCM_CLASS_COMM &&
                cur_sub == (want_ncm ? NCM_SUBCLASS_NCM : NCM_SUBCLASS_ECM)) {
                found_comm = cur_if;
            }
        } else if (dtype == NCM_DESC_CS_IFACE && cur_if == found_comm && dlen >= 3) {
            uint8_t sub = desc[at + 2];
            if (sub == NCM_CS_UNION && dlen >= 5) {
                slave_if = desc[at + 4];
            } else if (sub == NCM_CS_ETHERNET && dlen >= 13) {
                m_idx = desc[at + 3];
                seg = ncm_le16(desc + at + 8);
            }
        }
    }
    if (found_comm < 0) return 0;

    /* Pass 2: find matching CDC Data interface alt-setting with bulk IN + bulk OUT */
    int best_alt = -1, best_in = -1, best_out = -1, best_imax = 0, best_omax = 0;
    int cand_in = -1, cand_out = -1, cand_imax = 0, cand_omax = 0;
    int in_data = 0, cand_if = -1, cand_alt = 0;
    for (size_t at = 0; at + 2 <= len && desc[at] >= 2; at += desc[at]) {
        uint8_t dlen = desc[at], dtype = desc[at + 1];
        if (at + dlen > len) break;
        if (dtype == UDESC_INTERFACE && dlen >= 9) {
            if (in_data && cand_in >= 0 && cand_out >= 0) {
                best_alt = cand_alt; best_in = cand_in; best_out = cand_out;
                best_imax = cand_imax; best_omax = cand_omax;
                slave_if = cand_if;
            }
            int ifn = desc[at + 2], alt = desc[at + 3], cls = desc[at + 5];
            in_data = (cls == NCM_CLASS_DATA && (slave_if < 0 || ifn == slave_if));
            cand_if = ifn; cand_alt = alt;
            cand_in = cand_out = -1; cand_imax = cand_omax = 0;
        } else if (in_data && dtype == UDESC_ENDPOINT && dlen >= 7) {
            int ep = desc[at + 2], attr = desc[at + 3], mps = ncm_le16(desc + at + 4);
            if ((attr & 3) == UE_BULK) {
                if ((ep & UE_DIR_IN) && cand_in < 0) { cand_in = ep; cand_imax = mps; }
                if (!(ep & UE_DIR_IN) && cand_out < 0) { cand_out = ep; cand_omax = mps; }
            }
        }
    }
    if (in_data && cand_in >= 0 && cand_out >= 0) {
        best_alt = cand_alt; best_in = cand_in; best_out = cand_out;
        best_imax = cand_imax; best_omax = cand_omax;
        slave_if = cand_if;
    }
    if (best_alt < 0 || best_in < 0 || best_out < 0) return 0;
    *comm_if = found_comm;
    *data_if = slave_if;
    *data_alt = best_alt;
    *in_ep = best_in;
    *out_ep = best_out;
    *in_max = best_imax;
    *out_max = best_omax;
    *mac_idx = m_idx;
    *max_seg = seg;
    return 1;
}

/* ---- NCM NTB16 / NTB32 framing ------------------------------------------ */

static void ncm_rx_eth(const uint8_t *frame, size_t len); /* forward */

/* Parse an incoming NCM NTB (supports both NTB16 and NTB32 + chained NDPs) */
static unsigned ncm_parse_ntb(const uint8_t *buf, size_t len) {
    if (len < 12) return 0;
    uint32_t sig = ncm_le32(buf);
    unsigned frames = 0;

    if (sig == NCM_NTH16_SIG) {
        uint16_t hdr_len = ncm_le16(buf + 4);
        uint16_t blk_len = ncm_le16(buf + 8);
        uint16_t ndp_idx = ncm_le16(buf + 10);
        if (hdr_len < 12 || blk_len > len) blk_len = (uint16_t)len;
        for (int chain = 0; chain < 32 && ndp_idx >= 12 && (size_t)ndp_idx + 8 <= blk_len; chain++) {
            const uint8_t *ndp = buf + ndp_idx;
            uint32_t nsig = ncm_le32(ndp);
            if (nsig != NCM_NDP16_SIG0 && nsig != NCM_NDP16_SIG1) break;
            uint16_t nlen = ncm_le16(ndp + 4);
            uint16_t next = ncm_le16(ndp + 6);
            if (nlen < 12 || (size_t)ndp_idx + nlen > blk_len) break;
            for (size_t off = 8; off + 4 <= nlen; off += 4) {
                uint16_t di = ncm_le16(ndp + off);
                uint16_t dl = ncm_le16(ndp + off + 2);
                if (di == 0 && dl == 0) break;
                if (dl >= 14 && dl <= NCM_FRAME_MAX && (size_t)di + dl <= blk_len) {
                    ncm_rx_eth(buf + di, dl);
                    frames++;
                }
            }
            if (!next || next == ndp_idx) break;
            ndp_idx = next;
        }
    } else if (sig == NCM_NTH32_SIG && len >= 16) {
        uint16_t hdr_len = ncm_le16(buf + 4);
        uint32_t blk_len = ncm_le32(buf + 8);
        uint32_t ndp_idx = ncm_le32(buf + 12);
        if (hdr_len < 16 || blk_len > len) blk_len = (uint32_t)len;
        for (int chain = 0; chain < 32 && ndp_idx >= 16 && (size_t)ndp_idx + 16 <= blk_len; chain++) {
            const uint8_t *ndp = buf + ndp_idx;
            uint32_t nsig = ncm_le32(ndp);
            if (nsig != NCM_NDP32_SIG0 && nsig != NCM_NDP32_SIG1) break;
            uint16_t nlen = ncm_le16(ndp + 4);
            uint32_t next = ncm_le32(ndp + 8);
            if (nlen < 24 || (size_t)ndp_idx + nlen > blk_len) break;
            for (size_t off = 16; off + 8 <= nlen; off += 8) {
                uint32_t di = ncm_le32(ndp + off);
                uint32_t dl = ncm_le32(ndp + off + 4);
                if (di == 0 && dl == 0) break;
                if (dl >= 14 && dl <= NCM_FRAME_MAX && (size_t)di + dl <= blk_len) {
                    ncm_rx_eth(buf + di, dl);
                    frames++;
                }
            }
            if (!next || next == ndp_idx) break;
            ndp_idx = next;
        }
    }
    return frames;
}

/* Pack 1..N Ethernet frames into a spec-compliant NTB16 buffer */
static size_t ncm_build_ntb16(ncm_dev_t *d, uint8_t *out, size_t cap,
                              uint8_t *const *frames, const uint16_t *lens,
                              int avail, int *consumed) {
    uint16_t align = d->ndp_out_align ? d->ndp_out_align : 4;
    uint16_t div   = d->ndp_out_div   ? d->ndp_out_div   : 4;
    uint16_t rem   = d->ndp_out_rem % div;
    int max_dg     = d->ntb_out_max_dgrams ? (int)d->ntb_out_max_dgrams : 32;
    if (max_dg > 64) max_dg = 64;
    if (avail > max_dg) avail = max_dg;
    if (cap > d->ntb_out_max && d->ntb_out_max >= 2048) cap = d->ntb_out_max;
    if (cap > 65535) cap = 65535;

    uint16_t dg_idx[64], dg_len[64];
    size_t pos = 12; /* NTH16 header */
    int n = 0;

    for (int i = 0; i < avail; i++) {
        size_t flen = lens[i];
        /* Align payload offset to (k * div + rem) */
        size_t p = pos;
        size_t r = p % div;
        if (r != rem) p += (rem + div - r) % div;
        /* Space needed for this datagram + aligned NDP16 at the end */
        size_t after = p + flen;
        size_t ndp_at = (after + align - 1) & ~(size_t)(align - 1);
        size_t ndp_sz = 8 + (size_t)(n + 2) * 4; /* header + (n+1) entries + terminator */
        if (ndp_at + ndp_sz > cap) break;
        if (p > pos) memset(out + pos, 0, p - pos);
        memcpy(out + p, frames[i], flen);
        dg_idx[n] = (uint16_t)p;
        dg_len[n] = (uint16_t)flen;
        n++;
        pos = after;
    }
    if (!n) { *consumed = 0; return 0; }

    size_t ndp_at = (pos + align - 1) & ~(size_t)(align - 1);
    if (ndp_at > pos) memset(out + pos, 0, ndp_at - pos);
    size_t ndp_sz = 8 + (size_t)(n + 1) * 4;
    size_t total = ndp_at + ndp_sz;

    /* Avoid exact USB max-packet boundary by padding 1 byte if room permits */
    if (d->out_max > 0 && (total % (size_t)d->out_max) == 0 && total + 1 <= cap) {
        out[total++] = 0;
    }

    /* NTH16 (12 bytes) */
    ncm_put_le32(out + 0, NCM_NTH16_SIG);
    ncm_put_le16(out + 4, 12);
    ncm_put_le16(out + 6, d->tx_seq++);
    ncm_put_le16(out + 8, (uint16_t)total);
    ncm_put_le16(out + 10, (uint16_t)ndp_at);

    /* NDP16 */
    uint8_t *ndp = out + ndp_at;
    ncm_put_le32(ndp + 0, NCM_NDP16_SIG0);
    ncm_put_le16(ndp + 4, (uint16_t)ndp_sz);
    ncm_put_le16(ndp + 6, 0);
    for (int i = 0; i < n; i++) {
        ncm_put_le16(ndp + 8 + i * 4, dg_idx[i]);
        ncm_put_le16(ndp + 10 + i * 4, dg_len[i]);
    }
    ncm_put_le16(ndp + 8 + n * 4, 0);
    ncm_put_le16(ndp + 10 + n * 4, 0);

    *consumed = n;
    return total;
}

/* ---- USB_FS setup & I/O ------------------------------------------------- */

static int ncm_fs_setup(ncm_dev_t *d) {
    struct usb_fs_init init;
    memset(&init, 0, sizeof(init));
    memset(ncm_fs_ep, 0, sizeof(ncm_fs_ep));
    memset(ncm_rx_busy, 0, sizeof(ncm_rx_busy));
    memset(ncm_tx_busy, 0, sizeof(ncm_tx_busy));
    init.pEndpoints = ncm_fs_ep;
    init.ep_index_max = (uint8_t)(d->rx_n + d->tx_n);
    if (ioctl(d->ctrl_fd, USB_FS_INIT, &init) < 0) {
        ncm_log("USB_FS_INIT failed: errno %d", errno);
        return -1;
    }
    unsigned rx_ok = 0, tx_ok = 0;
    for (unsigned i = 0; i < d->rx_n + d->tx_n; i++) {
        int rx = i < d->rx_n;
        struct usb_fs_open op;
        memset(&op, 0, sizeof(op));
        op.max_bufsize = rx ? d->rx_sz : d->tx_sz;
        op.max_frames = 1;
        op.ep_index = (uint8_t)i;
        op.ep_no = (uint8_t)(rx ? d->in_ep : d->out_ep);
        if (ioctl(d->ctrl_fd, USB_FS_OPEN, &op) < 0) {
            int oerr = errno;
            ncm_log("USB_FS_OPEN %s slot %u (%u KB) failed: errno %d",
                    rx ? "RX" : "TX", i, (rx ? d->rx_sz : d->tx_sz) >> 10, oerr);
            struct usb_fs_uninit un = {0};
            ioctl(d->ctrl_fd, USB_FS_UNINIT, &un);
            errno = oerr;
            return -1;
        }
        if (rx) rx_ok++;
        else tx_ok++;
    }
    if (rx_ok < d->rx_n || !tx_ok) {
        struct usb_fs_uninit un = {0};
        ioctl(d->ctrl_fd, USB_FS_UNINIT, &un);
        return -1;
    }
    for (unsigned i = 0; i < d->rx_n; i++) {
        if (ncm_rx_buf[i] && ncm_rx_buf_cap[i] < d->rx_sz) {
            free(ncm_rx_buf[i]);
            ncm_rx_buf[i] = NULL;
            ncm_rx_buf_cap[i] = 0;
        }
        if (!ncm_rx_buf[i]) {
            ncm_rx_buf[i] = malloc(d->rx_sz);
            ncm_rx_buf_cap[i] = ncm_rx_buf[i] ? d->rx_sz : 0;
        }
        if (!ncm_rx_buf[i]) return -1;
    }
    ncm_log("USB_FS ready: %s, %u RX x %u KB, %u TX x %u KB (maxpkt %d/%d)",
            d->is_ncm ? "CDC-NCM" : "CDC-ECM", d->rx_n, d->rx_sz >> 10,
            d->tx_n, d->tx_sz >> 10, d->in_max, d->out_max);
    return 0;
}

static int ncm_rx_submit(ncm_dev_t *d, unsigned slot, int clear_stall) {
    struct usb_fs_endpoint *ep = &ncm_fs_ep[slot];
    ncm_fs_ptr[slot][0] = ncm_rx_buf[slot];
    ncm_fs_len[slot][0] = d->rx_sz;
    ep->ppBuffer = ncm_fs_ptr[slot];
    ep->pLength = ncm_fs_len[slot];
    ep->nFrames = 1;
    ep->aFrames = 0;
    ep->flags = USB_FS_FLAG_SINGLE_SHORT_OK | (clear_stall ? USB_FS_FLAG_CLEAR_STALL : 0);
    ep->timeout = 0;
    ep->status = 0;
    struct usb_fs_start st = {(uint8_t)slot};
    if (ioctl(d->ctrl_fd, USB_FS_START, &st) < 0) {
        int e = errno;
        if (e == EINVAL || e == ENXIO || e == ENODEV || e == EBADF || e == EIO) ncm_dev_lost = 1;
        return -1;
    }
    ncm_rx_busy[slot] = 1;
    return 0;
}

static int ncm_tx_submit(ncm_dev_t *d, unsigned tx_slot, size_t len) {
    unsigned idx = d->rx_n + tx_slot;
    struct usb_fs_endpoint *ep = &ncm_fs_ep[idx];
    ncm_fs_ptr[idx][0] = ncm_tx_buf[tx_slot];
    ncm_fs_len[idx][0] = (uint32_t)len;
    ep->ppBuffer = ncm_fs_ptr[idx];
    ep->pLength = ncm_fs_len[idx];
    ep->nFrames = 1;
    ep->aFrames = 0;
    ep->flags = 0;
    ep->timeout = NCM_TX_TIMEOUT_MS;
    ep->status = 0;
    struct usb_fs_start st = {(uint8_t)idx};
    if (ioctl(d->ctrl_fd, USB_FS_START, &st) < 0) {
        int e = errno;
        if (e == EINVAL || e == ENXIO || e == ENODEV || e == EBADF || e == EIO) ncm_dev_lost = 1;
        return -1;
    }
    ncm_tx_busy[tx_slot] = 1;
    return 0;
}

static void ncm_wake_io(ncm_dev_t *d) {
    if (d->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        (void)write(d->wake_pipe[1], &b, 1);
    }
}

/* ---- device open / close ------------------------------------------------ */

static void ncm_dev_close(ncm_dev_t *d) {
    if (d->ctrl_fd >= 0) {
        for (unsigned i = 0; i < d->rx_n + d->tx_n; i++) {
            struct usb_fs_stop st = {(uint8_t)i};
            ioctl(d->ctrl_fd, USB_FS_STOP, &st);
        }
        struct usb_fs_uninit un = {0};
        ioctl(d->ctrl_fd, USB_FS_UNINIT, &un);
        close(d->ctrl_fd);
        d->ctrl_fd = -1;
        lane_release(d->port_key, &ncm_claim_owner);
        lane_let_go();
    }
    if (d->wake_pipe[0] >= 0) { close(d->wake_pipe[0]); d->wake_pipe[0] = -1; }
    if (d->wake_pipe[1] >= 0) { close(d->wake_pipe[1]); d->wake_pipe[1] = -1; }
    snprintf(ncm_status_text, sizeof(ncm_status_text), "CDC-NCM: unplugged");
}

static int ncm_dev_open(ncm_dev_t *d) {
    if (lanes_parked()) return -1;
    DIR *dir = opendir("/dev");
    if (!dir) return -1;
    struct dirent *de;
    int opened = 0;

    while (!opened && (de = readdir(dir)) != NULL) {
        int bus, addr;
        if (sscanf(de->d_name, "ugen%d.%d", &bus, &addr) != 2) continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/ugen%d.%d", bus, addr);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;

        uint32_t key = lane_port_key(fd, bus, addr);
        if (lane_key_claimed(key)) { close(fd); continue; }

        struct usb_device_descriptor dd;
        memset(&dd, 0, sizeof(dd));
        if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) < 0) { close(fd); continue; }
        uint16_t vid = UGETW(dd.idVendor), pid = UGETW(dd.idProduct);
        if (ncm_is_native_vidpid(vid, pid)) { close(fd); continue; }

        /* Scan configs: prefer CDC-NCM over CDC-ECM */
        int found = 0, is_ncm = 0, cfg_i = -1;
        int comm_if = -1, data_if = -1, data_alt = -1;
        int in_ep = -1, out_ep = -1, in_max = 0, out_max = 0;
        uint8_t mac_idx = 0;
        uint16_t max_seg = 1514;
        uint8_t desc[2048];

        for (int pass = 0; pass < 2 && !found; pass++) {
            int want_ncm = (pass == 0);
            for (int ci = 0; ci < dd.bNumConfigurations && !found; ci++) {
                struct usb_gen_descriptor ugd;
                memset(&ugd, 0, sizeof(ugd));
                ugd.ugd_data = desc;
                ugd.ugd_maxlen = sizeof(desc);
                ugd.ugd_config_index = (uint16_t)ci;
                if (ioctl(fd, USB_GET_FULL_DESC, &ugd) < 0) continue;
                size_t dlen = ugd.ugd_actlen ? ugd.ugd_actlen : sizeof(desc);
                if (ncm_parse_config(desc, dlen, want_ncm, &comm_if, &data_if, &data_alt,
                                     &in_ep, &out_ep, &in_max, &out_max, &mac_idx, &max_seg)) {
                    found = 1;
                    is_ncm = want_ncm;
                    cfg_i = ci;
                }
            }
        }
        if (!found) { close(fd); continue; }

        /* Wait NCM_NATIVE_GRACE_MS so native drivers can claim OEM VID:PIDs first */
        if (!ncm_grace_elapsed(key)) { close(fd); continue; }
        if (!lane_claim(key, LANE_KIND_NCM, LANE_N, &ncm_claim_owner)) { close(fd); continue; }

        /* Configure device */
        int cur_cfg = -1;
        if (ioctl(fd, USB_GET_CONFIG, &cur_cfg) < 0 || cur_cfg != cfg_i) {
            if (ioctl(fd, USB_SET_CONFIG, &cfg_i) < 0) {
                ncm_log("ugen%d.%d USB_SET_CONFIG(%d) failed: errno %d", bus, addr, cfg_i, errno);
                lane_release(key, &ncm_claim_owner);
                close(fd);
                continue;
            }
        }
        ioctl(fd, USB_IFACE_DRIVER_DETACH, &comm_if);
        ioctl(fd, USB_IFACE_DRIVER_DETACH, &data_if);
        struct usb_alt_interface ai;
        memset(&ai, 0, sizeof(ai));
        ai.uai_interface_index = (uint8_t)data_if;
        ai.uai_alt_index = (uint8_t)data_alt;
        if (ioctl(fd, USB_SET_ALTINTERFACE, &ai) < 0) {
            ncm_log("ugen%d.%d USB_SET_ALTINTERFACE(%d,%d) failed: errno %d", bus, addr, data_if, data_alt, errno);
            lane_release(key, &ncm_claim_owner);
            close(fd);
            continue;
        }

        memset(d, 0, sizeof(*d));
        d->ctrl_fd = fd;
        d->bus = bus;
        d->addr = addr;
        d->port_key = key;
        d->vid = vid;
        d->pid = pid;
        d->is_ncm = is_ncm;
        d->config_index = cfg_i;
        d->comm_iface = comm_if;
        d->data_iface = data_if;
        d->data_alt = data_alt;
        d->in_ep = in_ep;
        d->out_ep = out_ep;
        d->in_max = in_max;
        d->out_max = out_max;
        d->mtu = (max_seg >= 1514 && max_seg <= NCM_FRAME_MAX) ? (uint16_t)(max_seg - 14) : 1500;
        d->wake_pipe[0] = d->wake_pipe[1] = -1;

        if (ncm_read_mac_string(fd, mac_idx, d->mac) < 0) {
            d->mac[0] = 0x02; d->mac[1] = 0x50; d->mac[2] = 0x53;
            d->mac[3] = 0x35; d->mac[4] = 0x4E; d->mac[5] = (uint8_t)(0x10 + LANE_N);
        }

        /* Enable RX packets on the adapter (DIRECTED | BROADCAST) */
        ncm_ctrl_req(fd, 0x21, NCM_REQ_SET_PKT_FILTER, NCM_PKT_FILTER_DEFAULT, (uint16_t)comm_if, NULL, 0);

        d->rx_n = NCM_RX_MAX;
        d->tx_n = NCM_TX_MAX;

        if (is_ncm) {
            uint8_t p[28];
            memset(p, 0, sizeof(p));
            if (ncm_ctrl_req(fd, 0xA1, NCM_REQ_GET_NTB_PARAMS, 0, (uint16_t)comm_if, p, 28) >= 28) {
                d->ntb_in_max = ncm_le32(p + 4);
                d->ntb_out_max = ncm_le32(p + 16);
                d->ndp_out_div = ncm_le16(p + 20);
                d->ndp_out_rem = ncm_le16(p + 22);
                d->ndp_out_align = ncm_le16(p + 24);
                d->ntb_out_max_dgrams = ncm_le16(p + 26);
            } else {
                d->ntb_in_max = 32768;
                d->ntb_out_max = 16384;
                d->ndp_out_div = 4;
                d->ndp_out_rem = 0;
                d->ndp_out_align = 4;
                d->ntb_out_max_dgrams = 16;
            }
            unsigned target = (in_max >= 1024) ? NCM_RX_SS_DEFAULT : NCM_RX_HS_DEFAULT;
            if (d->ntb_in_max >= NCM_RX_MIN && d->ntb_in_max < target) target = d->ntb_in_max;
            /* Round down to power-of-two KB (128, 64, 32, 16) */
            if (target >= (128u << 10)) target = 128u << 10;
            else if (target >= (64u << 10)) target = 64u << 10;
            else if (target >= (32u << 10)) target = 32u << 10;
            else target = NCM_RX_MIN;

            d->tx_sz = (d->ntb_out_max >= 2048 && d->ntb_out_max < NCM_TX_BUF_MAX)
                       ? d->ntb_out_max : NCM_TX_BUF_MAX;

            /* ENOMEM step-down loop: 128 -> 64 -> 32 -> 16 KB */
            int fs_ok = 0;
            for (unsigned sz = target; sz >= NCM_RX_MIN; sz >>= 1) {
                d->rx_sz = sz;
                uint8_t sz_le[4];
                ncm_put_le32(sz_le, sz);
                ncm_ctrl_req(fd, 0x21, NCM_REQ_SET_NTB_INPUT_SIZE, 0, (uint16_t)comm_if, sz_le, 4);
                if (ncm_fs_setup(d) == 0) { fs_ok = 1; break; }
                if (errno != ENOMEM) break;
                ncm_log("USB_FS_OPEN ENOMEM at %u KB: stepping down", sz >> 10);
            }
            if (!fs_ok) {
                lane_release(key, &ncm_claim_owner);
                close(fd);
                d->ctrl_fd = -1;
                continue;
            }
        } else {
            /* CDC-ECM: raw Ethernet frames */
            d->rx_sz = NCM_ECM_RX_BUF;
            d->tx_sz = NCM_FRAME_MAX;
            if (ncm_fs_setup(d) < 0) {
                lane_release(key, &ncm_claim_owner);
                close(fd);
                d->ctrl_fd = -1;
                continue;
            }
        }

        if (pipe(d->wake_pipe) == 0) {
            fcntl(d->wake_pipe[0], F_SETFL, O_NONBLOCK);
            fcntl(d->wake_pipe[1], F_SETFL, O_NONBLOCK);
        }
        lane_holds_adapter();
        ncm_dev_lost = 0;
        opened = 1;
        ncm_log("opened ugen%d.%d (%04x:%04x) %s %s MAC %02x:%02x:%02x:%02x:%02x:%02x IP 10.0.%u.2",
                bus, addr, vid, pid, is_ncm ? "CDC-NCM" : "CDC-ECM",
                in_max >= 1024 ? "SS" : "HS",
                d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5], NCM_NET);
        snprintf(ncm_status_text, sizeof(ncm_status_text),
                 "%s (%04x:%04x %s) at 10.0.%u.2",
                 is_ncm ? "CDC-NCM" : "CDC-ECM", vid, pid,
                 in_max >= 1024 ? "SS" : "HS", NCM_NET);
    }
    closedir(dir);
    return opened ? 0 : -1;
}

/* ---- IPv4 / ARP / DHCP / TCP stack ------------------------------------- */

enum { NCM_TCB_FREE, NCM_TCB_SYN_RCVD, NCM_TCB_ESTABLISHED, NCM_TCB_CLOSED };

typedef struct {
    uint32_t seq;
    uint32_t len;
} ncm_ooo_t;

typedef struct ncm_tcb {
    pthread_cond_t cv;
    int state;
    uint8_t peer_mac[6];
    uint32_t peer_ip, local_ip;
    uint16_t peer_port, local_port;
    uint32_t rcv_nxt, snd_una, snd_nxt, iss;
    uint8_t wscale_ok, snd_wscale;
    uint8_t *ring;
    uint64_t ring_head, ring_tail, ring_size;
    size_t want;
    int fin_rcvd, reset, closed, worker_started;
    ncm_ooo_t ooo[NCM_MAX_OOO];
    int ooo_n;
    uint32_t unacked_bytes;
    uint64_t ack_due_ms;
    uint8_t tx_data[2048];
    size_t tx_len;
    uint64_t rto_at;
    unsigned rto_ms;
    /* reply_big state */
    const uint8_t *big_buf;
    size_t big_len, big_sent;
    int big_done, big_err;
    conn_t conn;
} ncm_tcb_t;

static pthread_mutex_t ncm_lock = PTHREAD_MUTEX_INITIALIZER;
static ncm_tcb_t ncm_tcbs[NCM_MAX_TCB];
static uint16_t ncm_ip_id;

/* Outgoing Ethernet frame queue (drained by I/O thread into NCM NTB16 / ECM TX) */
static uint8_t ncm_txq_buf[NCM_TXQ_SLOTS][NCM_FRAME_MAX];
static uint16_t ncm_txq_len[NCM_TXQ_SLOTS];
static unsigned ncm_txq_head, ncm_txq_tail;

/* Stats */
static uint64_t ncm_rx_bytes, ncm_rx_frames, ncm_rx_xfers, ncm_tx_xfers;

static void ncm_queue_eth(const uint8_t *frame, size_t len) {
    if (len < 14 || len > NCM_FRAME_MAX) return;
    unsigned next = (ncm_txq_head + 1) % NCM_TXQ_SLOTS;
    if (next == ncm_txq_tail) return; /* drop if full */
    memcpy(ncm_txq_buf[ncm_txq_head], frame, len);
    ncm_txq_len[ncm_txq_head] = (uint16_t)len;
    ncm_txq_head = next;
    ncm_wake_io(&ncm_dev);
}

static void ncm_send_ipv4(const uint8_t dst_mac[6], uint32_t src_ip, uint32_t dst_ip,
                          uint8_t proto, const uint8_t *payload, size_t plen) {
    if (14 + 20 + plen > NCM_FRAME_MAX) return;
    uint8_t f[NCM_FRAME_MAX];
    memcpy(f, dst_mac, 6);
    memcpy(f + 6, ncm_dev.mac, 6);
    f[12] = 0x08; f[13] = 0x00;
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ncm_put16(ip + 2, (uint16_t)(20 + plen));
    ncm_put16(ip + 4, ++ncm_ip_id);
    ip[6] = 0x40;
    ip[8] = 64;
    ip[9] = proto;
    ncm_put32(ip + 12, src_ip);
    ncm_put32(ip + 16, dst_ip);
    ncm_put16(ip + 10, ncm_csum_fold(ncm_csum_add(ip, 20)));
    memcpy(ip + 20, payload, plen);
    ncm_queue_eth(f, 14 + 20 + plen);
}

static uint16_t ncm_rcv_wnd(ncm_tcb_t *t) {
    uint64_t used = t->ring_head - t->ring_tail;
    uint64_t avail = (used < t->ring_size) ? (t->ring_size - used) : 0;
    if (t->wscale_ok) avail >>= NCM_WSCALE;
    return avail > 65535 ? 65535 : (uint16_t)avail;
}

static void ncm_tcp_send(ncm_tcb_t *t, uint8_t flags, uint32_t seq, const uint8_t *data, size_t len) {
    uint8_t seg[NCM_FRAME_MAX - 34];
    size_t hlen = 20;
    memset(seg, 0, 28);
    ncm_put16(seg + 0, t->local_port);
    ncm_put16(seg + 2, t->peer_port);
    ncm_put32(seg + 4, seq);
    ncm_put32(seg + 8, t->rcv_nxt);
    if (flags & NCM_SYN) {
        /* MSS + WSCALE */
        seg[20] = 2; seg[21] = 4; ncm_put16(seg + 22, (uint16_t)(ncm_dev.mtu - 40));
        seg[24] = 3; seg[25] = 3; seg[26] = NCM_WSCALE;
        seg[27] = 1; /* NOP */
        hlen = 28;
    }
    seg[12] = (uint8_t)((hlen / 4) << 4);
    seg[13] = flags;
    ncm_put16(seg + 14, (flags & NCM_SYN) ? 65535 : ncm_rcv_wnd(t));
    if (len && hlen + len <= sizeof(seg)) memcpy(seg + hlen, data, len);
    ncm_put16(seg + 16, ncm_l4_csum(t->local_ip, t->peer_ip, 6, seg, hlen + len));
    ncm_send_ipv4(t->peer_mac, t->local_ip, t->peer_ip, 6, seg, hlen + len);
}

static void ncm_send_ack_now(ncm_tcb_t *t) {
    t->unacked_bytes = 0;
    t->ack_due_ms = 0;
    ncm_tcp_send(t, NCM_ACK, t->snd_nxt, NULL, 0);
}

static void ncm_tcb_free(ncm_tcb_t *t) {
    if (t->ring) { free(t->ring); t->ring = NULL; }
    t->state = NCM_TCB_FREE;
}

static void ncm_ring_put(ncm_tcb_t *t, uint64_t off, const uint8_t *src, size_t len) {
    uint64_t mask = t->ring_size - 1;
    uint64_t pos = off & mask;
    size_t first = (size_t)(t->ring_size - pos);
    if (first > len) first = len;
    memcpy(t->ring + pos, src, first);
    if (len > first) memcpy(t->ring, src + first, len - first);
}

static void ncm_ring_get(ncm_tcb_t *t, uint8_t *dst, size_t len) {
    uint64_t mask = t->ring_size - 1;
    uint64_t pos = t->ring_tail & mask;
    size_t first = (size_t)(t->ring_size - pos);
    if (first > len) first = len;
    memcpy(dst, t->ring + pos, first);
    if (len > first) memcpy(dst + first, t->ring, len - first);
    t->ring_tail += len;
}

/* ---- conn_t callbacks for serve() / svc_serve_lane() -------------------- */

static int ncm_read_all(conn_t *c, void *buf, size_t len) {
    ncm_tcb_t *t = (ncm_tcb_t *)c->usb;
    uint8_t *dst = (uint8_t *)buf;
    size_t got = 0;
    pthread_mutex_lock(&ncm_lock);
    while (got < len) {
        uint64_t have = t->ring_head - t->ring_tail;
        if (have > 0) {
            size_t take = (len - got < have) ? (len - got) : (size_t)have;
            ncm_ring_get(t, dst + got, take);
            got += take;
            continue;
        }
        if (t->fin_rcvd || t->reset || t->state == NCM_TCB_CLOSED) {
            pthread_mutex_unlock(&ncm_lock);
            return -1;
        }
        size_t rem = len - got;
        t->want = (rem < (NCM_WAKE_KB << 10)) ? rem : (NCM_WAKE_KB << 10);
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&t->cv, &ncm_lock, &ts);
        t->want = 0;
    }
    pthread_mutex_unlock(&ncm_lock);
    return 0;
}

static void ncm_reply(conn_t *c, const void *buf, size_t len) {
    ncm_tcb_t *t = (ncm_tcb_t *)c->usb;
    pthread_mutex_lock(&ncm_lock);
    if (t->state == NCM_TCB_ESTABLISHED && len > 0 && len <= sizeof(t->tx_data)) {
        memcpy(t->tx_data, buf, len);
        t->tx_len = len;
        ncm_tcp_send(t, NCM_ACK | NCM_PSH, t->snd_nxt, t->tx_data, len);
        t->snd_nxt += (uint32_t)len;
        t->rto_ms = NCM_RTO_MIN_MS;
        t->rto_at = ncm_now_ms() + t->rto_ms;
    }
    pthread_mutex_unlock(&ncm_lock);
}

static void ncm_ack(conn_t *c, int ok) {
    uint8_t b = ok ? 1 : 0;
    ncm_reply(c, &b, 1);
}

static int ncm_reply_big(conn_t *c, const void *buf, size_t len) {
    ncm_tcb_t *t = (ncm_tcb_t *)c->usb;
    const uint8_t *p = (const uint8_t *)buf;
    size_t mss = (ncm_dev.mtu > 40) ? (size_t)(ncm_dev.mtu - 40) : 1460;
    pthread_mutex_lock(&ncm_lock);
    t->big_buf = p;
    t->big_len = len;
    t->big_sent = 0;
    t->big_done = 0;
    t->big_err = 0;
    while (!t->big_done && !t->big_err && t->state == NCM_TCB_ESTABLISHED) {
        size_t in_flight = (size_t)(t->snd_nxt - t->snd_una);
        while (t->big_sent < t->big_len && in_flight < 65536) {
            size_t chunk = t->big_len - t->big_sent;
            if (chunk > mss) chunk = mss;
            ncm_tcp_send(t, NCM_ACK | (t->big_sent + chunk == t->big_len ? NCM_PSH : 0),
                         t->snd_nxt, t->big_buf + t->big_sent, chunk);
            t->snd_nxt += (uint32_t)chunk;
            t->big_sent += chunk;
            in_flight += chunk;
        }
        if (t->big_sent == t->big_len && t->snd_una == t->snd_nxt) {
            t->big_done = 1;
            break;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 50000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&t->cv, &ncm_lock, &ts);
        if (t->reset || t->state != NCM_TCB_ESTABLISHED) t->big_err = 1;
    }
    int rc = t->big_done ? 0 : -1;
    t->big_buf = NULL;
    pthread_mutex_unlock(&ncm_lock);
    return rc;
}

static void *ncm_worker(void *arg) {
    ncm_tcb_t *t = (ncm_tcb_t *)arg;
    if (t->local_port == SVC_PORT) svc_serve_lane(&t->conn);
    else serve(&t->conn);
    pthread_mutex_lock(&ncm_lock);
    if (t->state == NCM_TCB_ESTABLISHED) {
        ncm_tcp_send(t, NCM_FIN | NCM_ACK, t->snd_nxt, NULL, 0);
        t->snd_nxt++;
    }
    ncm_tcb_free(t);
    pthread_mutex_unlock(&ncm_lock);
    return NULL;
}

/* ---- ARP, ICMP, DHCP, TCP input ----------------------------------------- */

static int ncm_is_our_ip(uint32_t ip) { return ip == NCM_IP || ip == NCM_LL_IP; }

static void ncm_arp_input(const uint8_t *p, size_t len) {
    if (len < 28) return;
    if (ncm_get16(p) != 1 || ncm_get16(p + 2) != 0x0800 || p[4] != 6 || p[5] != 4) return;
    if (ncm_get16(p + 6) != 1) return; /* request only */
    uint32_t tpa = ncm_get32(p + 24);
    if (!ncm_is_our_ip(tpa)) return;
    uint8_t f[42];
    memcpy(f, p + 8, 6);
    memcpy(f + 6, ncm_dev.mac, 6);
    f[12] = 0x08; f[13] = 0x06;
    uint8_t *a = f + 14;
    ncm_put16(a + 0, 1); ncm_put16(a + 2, 0x0800);
    a[4] = 6; a[5] = 4; ncm_put16(a + 6, 2);
    memcpy(a + 8, ncm_dev.mac, 6);
    ncm_put32(a + 14, tpa);
    memcpy(a + 18, p + 8, 6);
    memcpy(a + 24, p + 14, 4);
    ncm_queue_eth(f, 42);
}

static void ncm_dhcp_input(const uint8_t src_mac[6], const uint8_t *udp, size_t len) {
    if (len < 8 + 240) return;
    const uint8_t *d = udp + 8;
    size_t dlen = len - 8;
    if (d[0] != 1 || ncm_get32(d + 236) != 0x63825363u) return;
    uint8_t msg_type = 0;
    for (size_t at = 240; at < dlen && d[at] != 255;) {
        if (d[at] == 0) { at++; continue; }
        if (at + 1 >= dlen) break;
        uint8_t opt = d[at], olen = d[at + 1];
        if (at + 2 + olen > dlen) break;
        if (opt == 53 && olen >= 1) msg_type = d[at + 2];
        at += 2 + olen;
    }
    if (msg_type != 1 && msg_type != 3) return; /* DISCOVER or REQUEST */
    uint8_t rep[8 + 300];
    memset(rep, 0, sizeof(rep));
    uint8_t *b = rep + 8;
    b[0] = 2; b[1] = 1; b[2] = 6;
    memcpy(b + 4, d + 4, 4);        /* xid */
    ncm_put32(b + 16, NCM_PC_IP);   /* yiaddr */
    ncm_put32(b + 20, NCM_IP);      /* siaddr */
    memcpy(b + 28, d + 28, 16);     /* chaddr */
    ncm_put32(b + 236, 0x63825363u);
    size_t o = 240;
    b[o++] = 53; b[o++] = 1; b[o++] = (msg_type == 1) ? 2 : 5; /* OFFER / ACK */
    b[o++] = 54; b[o++] = 4; ncm_put32(b + o, NCM_IP); o += 4;
    b[o++] = 51; b[o++] = 4; ncm_put32(b + o, 86400);  o += 4;
    b[o++] = 1;  b[o++] = 4; ncm_put32(b + o, NCM_MASK); o += 4;
    b[o++] = 255;
    size_t ulen = 8 + o;
    ncm_put16(rep + 0, 67);
    ncm_put16(rep + 2, 68);
    ncm_put16(rep + 4, (uint16_t)ulen);
    ncm_put16(rep + 6, 0);
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    ncm_send_ipv4((ncm_get16(d + 10) & 0x8000u) ? bcast : src_mac, NCM_IP, 0xffffffffu, 17, rep, ulen);
}

static void ncm_tcp_input(const uint8_t src_mac[6], uint32_t src_ip, uint32_t dst_ip,
                          const uint8_t *tcp, size_t len) {
    if (len < 20) return;
    size_t off = (size_t)(tcp[12] >> 4) * 4;
    if (off < 20 || off > len) return;
    uint16_t sport = ncm_get16(tcp), dport = ncm_get16(tcp + 2);
    uint32_t seq = ncm_get32(tcp + 4), ack = ncm_get32(tcp + 8);
    uint8_t flags = tcp[13];
    const uint8_t *data = tcp + off;
    size_t dlen = len - off;

    ncm_tcb_t *t = NULL, *spare = NULL;
    for (int i = 0; i < NCM_MAX_TCB; i++) {
        if (ncm_tcbs[i].state == NCM_TCB_FREE) {
            if (!spare) spare = &ncm_tcbs[i];
        } else if (ncm_tcbs[i].peer_ip == src_ip && ncm_tcbs[i].peer_port == sport &&
                   ncm_tcbs[i].local_port == dport) {
            t = &ncm_tcbs[i];
            break;
        }
    }

    if (!t) {
        if ((flags & (NCM_SYN | NCM_ACK | NCM_RST)) != NCM_SYN) return;
        if ((dport != LISTEN_PORT && dport != SVC_PORT) || !spare) return;
        uint8_t *ring = malloc(NCM_RING_SIZE);
        if (!ring) return;
        t = spare;
        memset((uint8_t *)t + offsetof(ncm_tcb_t, state), 0, sizeof(*t) - offsetof(ncm_tcb_t, state));
        t->ring = ring;
        t->ring_size = NCM_RING_SIZE;
        t->state = NCM_TCB_SYN_RCVD;
        memcpy(t->peer_mac, src_mac, 6);
        t->peer_ip = src_ip;
        t->local_ip = dst_ip;
        t->peer_port = sport;
        t->local_port = dport;
        t->rcv_nxt = seq + 1;
        for (size_t at = 20; at < off;) {
            uint8_t k = tcp[at];
            if (k == 0) break;
            if (k == 1) { at++; continue; }
            if (at + 1 >= off || tcp[at + 1] < 2) break;
            if (k == 3 && at + 2 < off) { t->wscale_ok = 1; t->snd_wscale = tcp[at + 2]; }
            at += tcp[at + 1];
        }
        t->iss = (uint32_t)ncm_now_ms() * 2654435761u ^ ((uint32_t)sport << 16);
        t->snd_una = t->iss;
        t->snd_nxt = t->iss + 1;
        t->conn.read_all = ncm_read_all;
        t->conn.ack = ncm_ack;
        t->conn.sock = -1;
        t->conn.usb = t;
        t->conn.reply = ncm_reply;
        t->conn.reply_big = ncm_reply_big;
        ncm_tcp_send(t, NCM_SYN | NCM_ACK, t->iss, NULL, 0);
        return;
    }

    if (flags & NCM_RST) {
        t->reset = 1;
        t->state = NCM_TCB_CLOSED;
        pthread_cond_broadcast(&t->cv);
        if (!t->worker_started) ncm_tcb_free(t);
        return;
    }
    if (!(flags & NCM_ACK)) return;
    memcpy(t->peer_mac, src_mac, 6);

    if (t->state == NCM_TCB_SYN_RCVD) {
        if (ack != t->iss + 1) return;
        t->state = NCM_TCB_ESTABLISHED;
        t->snd_una = ack;
        pthread_t tid;
        if (pthread_create(&tid, NULL, ncm_worker, t) == 0) {
            pthread_detach(tid);
            t->worker_started = 1;
        } else {
            ncm_tcb_free(t);
            return;
        }
    }

    if ((int32_t)(ack - t->snd_una) > 0 && (int32_t)(t->snd_nxt - ack) >= 0) {
        t->snd_una = ack;
        if (t->snd_una == t->snd_nxt) { t->tx_len = 0; t->rto_at = 0; }
        if (t->big_buf) pthread_cond_signal(&t->cv);
    }

    if (dlen > 0) {
        int32_t diff = (int32_t)(seq - t->rcv_nxt);
        uint64_t used = t->ring_head - t->ring_tail;
        uint64_t space = (used < t->ring_size) ? (t->ring_size - used) : 0;

        if (diff <= 0) {
            size_t skip = (size_t)(-diff);
            if (skip < dlen) {
                size_t take = dlen - skip;
                if (take > space) take = (size_t)space;
                if (take > 0) {
                    ncm_ring_put(t, t->ring_head, data + skip, take);
                    t->ring_head += take;
                    t->rcv_nxt += (uint32_t)take;
                    t->unacked_bytes += (uint32_t)take;
                    ncm_rx_bytes += take;
                    /* Merge contiguous OOO ranges */
                    int merged = 1;
                    while (merged) {
                        merged = 0;
                        for (int i = 0; i < t->ooo_n; i++) {
                            int32_t d2 = (int32_t)(t->ooo[i].seq - t->rcv_nxt);
                            if (d2 <= 0) {
                                uint32_t end = t->ooo[i].seq + t->ooo[i].len;
                                if ((int32_t)(end - t->rcv_nxt) > 0) {
                                    uint32_t adv = end - t->rcv_nxt;
                                    t->ring_head += adv;
                                    t->rcv_nxt = end;
                                    t->unacked_bytes += adv;
                                    ncm_rx_bytes += adv;
                                }
                                t->ooo[i] = t->ooo[--t->ooo_n];
                                merged = 1;
                                break;
                            }
                        }
                    }
                    uint64_t have = t->ring_head - t->ring_tail;
                    if (t->want == 0 || have >= t->want) pthread_cond_signal(&t->cv);
                }
            }
            if (t->unacked_bytes >= (NCM_ACK_KB << 10)) ncm_send_ack_now(t);
            else if (!t->ack_due_ms) t->ack_due_ms = ncm_now_ms() + NCM_ACK_MS;
        } else {
            /* Out-of-order segment: store in ring if it fits, send dup-ACK */
            size_t udiff = (size_t)diff;
            if (udiff + dlen <= space && t->ooo_n < NCM_MAX_OOO) {
                ncm_ring_put(t, t->ring_head + udiff, data, dlen);
                t->ooo[t->ooo_n].seq = seq;
                t->ooo[t->ooo_n].len = (uint32_t)dlen;
                t->ooo_n++;
            }
            ncm_send_ack_now(t);
        }
    }

    if ((flags & NCM_FIN) && seq + (uint32_t)dlen == t->rcv_nxt) {
        t->rcv_nxt++;
        t->fin_rcvd = 1;
        ncm_send_ack_now(t);
        pthread_cond_broadcast(&t->cv);
    }
}

static void ncm_rx_eth(const uint8_t *frame, size_t len) {
    if (len < 14) return;
    ncm_rx_frames++;
    uint16_t et = ncm_get16(frame + 12);
    if (et == 0x0806) {
        ncm_arp_input(frame + 14, len - 14);
        return;
    }
    if (et != 0x0800 || len < 34) return;
    const uint8_t *ip = frame + 14;
    if ((ip[0] >> 4) != 4) return;
    size_t ihl = (size_t)(ip[0] & 0x0f) * 4;
    size_t tot = ncm_get16(ip + 2);
    if (ihl < 20 || tot < ihl || 14 + tot > len) return;
    uint32_t src = ncm_get32(ip + 12), dst = ncm_get32(ip + 16);
    uint8_t proto = ip[9];

    if (proto == 17 && tot >= ihl + 8) {
        uint16_t dport = ncm_get16(ip + ihl + 2);
        if (dport == 67) ncm_dhcp_input(frame + 6, ip + ihl, tot - ihl);
        return;
    }
    if (!ncm_is_our_ip(dst)) return;
    if (proto == 1 && tot >= ihl + 8 && ip[ihl] == 8) {
        /* ICMP echo reply */
        uint8_t icmp[1500];
        size_t ilen = tot - ihl;
        if (ilen <= sizeof(icmp)) {
            memcpy(icmp, ip + ihl, ilen);
            icmp[0] = 0; icmp[2] = 0; icmp[3] = 0;
            ncm_put16(icmp + 2, ncm_csum_fold(ncm_csum_add(icmp, ilen)));
            ncm_send_ipv4(frame + 6, dst, src, 1, icmp, ilen);
        }
        return;
    }
    if (proto == 6) ncm_tcp_input(frame + 6, src, dst, ip + ihl, tot - ihl);
}

/* ---- TX pump & I/O thread ---------------------------------------------- */

static void ncm_tx_pump(ncm_dev_t *d) {
    while (ncm_txq_head != ncm_txq_tail) {
        int slot = -1;
        for (unsigned i = 0; i < d->tx_n; i++)
            if (!ncm_tx_busy[i]) { slot = (int)i; break; }
        if (slot < 0) break;

        if (d->is_ncm) {
            uint8_t *ptrs[64];
            uint16_t lens[64];
            int avail = 0;
            for (unsigned idx = ncm_txq_tail; idx != ncm_txq_head && avail < 64;
                 idx = (idx + 1) % NCM_TXQ_SLOTS) {
                ptrs[avail] = ncm_txq_buf[idx];
                lens[avail] = ncm_txq_len[idx];
                avail++;
            }
            int consumed = 0;
            size_t ntb_len = ncm_build_ntb16(d, ncm_tx_buf[slot], d->tx_sz, ptrs, lens, avail, &consumed);
            if (!consumed || !ntb_len) break;
            ncm_txq_tail = (ncm_txq_tail + (unsigned)consumed) % NCM_TXQ_SLOTS;
            if (ncm_tx_submit(d, (unsigned)slot, ntb_len) == 0) ncm_tx_xfers++;
        } else {
            size_t flen = ncm_txq_len[ncm_txq_tail];
            memcpy(ncm_tx_buf[slot], ncm_txq_buf[ncm_txq_tail], flen);
            ncm_txq_tail = (ncm_txq_tail + 1) % NCM_TXQ_SLOTS;
            if (ncm_tx_submit(d, (unsigned)slot, flen) == 0) ncm_tx_xfers++;
        }
    }
}

static void ncm_flush_timers(void) {
    uint64_t now = ncm_now_ms();
    for (int i = 0; i < NCM_MAX_TCB; i++) {
        ncm_tcb_t *t = &ncm_tcbs[i];
        if (t->state != NCM_TCB_ESTABLISHED) continue;
        if (t->ack_due_ms && now >= t->ack_due_ms) ncm_send_ack_now(t);
        if (t->rto_at && now >= t->rto_at && t->tx_len > 0) {
            ncm_tcp_send(t, NCM_ACK | NCM_PSH, t->snd_una, t->tx_data, t->tx_len);
            t->rto_ms = (t->rto_ms * 2 > NCM_RTO_MAX_MS) ? NCM_RTO_MAX_MS : t->rto_ms * 2;
            t->rto_at = now + t->rto_ms;
        }
    }
}

static void *ncm_io_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < NCM_MAX_TCB; i++) pthread_cond_init(&ncm_tcbs[i].cv, NULL);
    ncm_dev.ctrl_fd = -1;
    ncm_dev.wake_pipe[0] = ncm_dev.wake_pipe[1] = -1;

    for (;;) {
        if (!lane_open_begin()) { usleep(500000); continue; }
        int opened = ncm_dev_open(&ncm_dev);
        lane_open_end();
        if (opened < 0) {
            usleep(500000);
            continue;
        }
        /* Submit all RX slots (16 max) */
        for (unsigned i = 0; i < ncm_dev.rx_n; i++) ncm_rx_submit(&ncm_dev, i, 0);

        uint64_t last_stats = ncm_now_ms();
        uint64_t prev_bytes = 0, prev_rx = 0, prev_tx = 0;

        while (!ncm_dev_lost && !lanes_parked()) {
            struct pollfd pfds[2];
            int nfds = 1;
            pfds[0].fd = ncm_dev.ctrl_fd;
            pfds[0].events = POLLIN | POLLOUT;
            pfds[0].revents = 0;
            if (ncm_dev.wake_pipe[0] >= 0) {
                pfds[1].fd = ncm_dev.wake_pipe[0];
                pfds[1].events = POLLIN;
                pfds[1].revents = 0;
                nfds = 2;
            }
            int pr = poll(pfds, (nfds_t)nfds, 2);
            if (pr < 0 && errno != EINTR) { ncm_dev_lost = 1; break; }
            if (nfds == 2 && (pfds[1].revents & POLLIN)) {
                uint8_t drain[64];
                while (read(ncm_dev.wake_pipe[0], drain, sizeof(drain)) > 0) {}
            }

            pthread_mutex_lock(&ncm_lock);
            for (;;) {
                struct usb_fs_complete done = {0};
                if (ioctl(ncm_dev.ctrl_fd, USB_FS_COMPLETE, &done) < 0) {
                    if (errno != EBUSY && errno != EINTR) ncm_dev_lost = 1;
                    break;
                }
                unsigned idx = done.ep_index;
                if (idx < ncm_dev.rx_n) {
                    ncm_rx_busy[idx] = 0;
                    struct usb_fs_endpoint *ep = &ncm_fs_ep[idx];
                    if (ep->status == 0 && ep->aFrames > 0) {
                        size_t got = ncm_fs_len[idx][0];
                        ncm_rx_xfers++;
                        if (ncm_dev.is_ncm) ncm_parse_ntb(ncm_rx_buf[idx], got);
                        else ncm_rx_eth(ncm_rx_buf[idx], got);
                        ncm_rx_submit(&ncm_dev, idx, 0);
                    } else if (ep->status == 22) { /* STALLED */
                        ncm_rx_submit(&ncm_dev, idx, 1);
                    } else if (ep->status == 5 || ep->status == 19) { /* CANCELLED / NOT_CONFIGURED */
                        ncm_dev_lost = 1;
                    } else {
                        ncm_rx_submit(&ncm_dev, idx, 0);
                    }
                } else if (idx < ncm_dev.rx_n + ncm_dev.tx_n) {
                    ncm_tx_busy[idx - ncm_dev.rx_n] = 0;
                }
            }
            ncm_flush_timers();
            ncm_tx_pump(&ncm_dev);
            pthread_mutex_unlock(&ncm_lock);

            uint64_t now = ncm_now_ms();
            if (now - last_stats >= NCM_STATS_MS) {
                uint64_t dt = now - last_stats;
                uint64_t db = ncm_rx_bytes - prev_bytes;
                if (db > 0) {
                    ncm_log("rate %.1f MB/s (rx_xfers %llu, tx_xfers %llu)",
                            (double)db / ((double)dt * 1000.0),
                            (unsigned long long)(ncm_rx_xfers - prev_rx),
                            (unsigned long long)(ncm_tx_xfers - prev_tx));
                }
                prev_bytes = ncm_rx_bytes;
                prev_rx = ncm_rx_xfers;
                prev_tx = ncm_tx_xfers;
                last_stats = now;
            }
        }

        /* Tear down open connections & close device */
        pthread_mutex_lock(&ncm_lock);
        for (int i = 0; i < NCM_MAX_TCB; i++) {
            if (ncm_tcbs[i].state != NCM_TCB_FREE) {
                ncm_tcbs[i].reset = 1;
                ncm_tcbs[i].state = NCM_TCB_CLOSED;
                pthread_cond_broadcast(&ncm_tcbs[i].cv);
            }
        }
        ncm_txq_head = ncm_txq_tail = 0;
        pthread_mutex_unlock(&ncm_lock);
        ncm_dev_close(&ncm_dev);
        usleep(500000);
    }
    return NULL;
}

void ncm_link_start(void) {
    pthread_t tid;
    if (pthread_create(&tid, NULL, ncm_io_thread, NULL) == 0) pthread_detach(tid);
}

const char *ncm_link_status(void) { return ncm_status_text; }

#else
void ncm_link_start(void) {}
const char *ncm_link_status(void) { return "CDC-NCM: not built in"; }
#endif
