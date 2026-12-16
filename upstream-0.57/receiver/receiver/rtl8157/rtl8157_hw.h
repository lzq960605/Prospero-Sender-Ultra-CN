/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The RTL8157 register work, taken from Linux's r8152.c (rtl8157_hw.c), as
 * the receiver's lane (rtl_link.c) calls it. Every call is a run of USB
 * vendor control transfers through ctrl(); none is on the data path.
 */
#ifndef RTL8157_HW_H
#define RTL8157_HW_H
#include <stdint.h>

typedef struct rtk rtk_t;

/* One vendor control transfer: dir_in 1 reads into buf. Returns the bytes
 * moved, or < 0. */
typedef int (*rtk_ctrl_fn)(void *ctx, int dir_in, uint8_t request, uint16_t value, uint16_t index,
                           void *buf, uint16_t len);

typedef struct {
    int usb_super;                 /* the adapter is on USB 3: 2.5G and 5G are advertised */
    unsigned mtu;                  /* 1500..16334 */
    unsigned rx_buf_sz;            /* one RX transfer's size: the chip's aggregation limit */
    int no_eee;                    /* EEE off (rtl-link.conf eee=0) */
    const uint8_t *fallback_mac;   /* when the adapter's own is missing */
    unsigned rx_cap_8156;          /* receiver 62: the RTL8156 family's rx_buf_sz limit (0: 48 KB) */
    int no_phy_fw;
    unsigned rx_coalesce_ns;       /* rtl8159 rx agg v1: the RTL8159's RX aggregation timer, ns (0: Linux's 15 us) */                 /* receiver 79+rtl8159 hardening: no RTL8159 PHY RAM code upload (rtl-link.conf fw_8159=0) */
} rtk_params_t;

/* receiver 79+rtl8159 hardening: what became of the RTL8159's PHY RAM code
 * (rtk_info_t.phy_fw). Without it the chip links at 5 Gbit/s at most. */
#define RTK_PHY_FW_STATUS 1
enum {
    RTK_PHY_FW_NONE = 0,           /* not an RTL8159: nothing to upload */
    RTK_PHY_FW_PRESENT = 1,        /* the chip had it already (0x0022 or newer) */
    RTK_PHY_FW_APPLIED = 2,        /* uploaded, and its version says it took */
    RTK_PHY_FW_SKIPPED = 3,        /* rtl-link.conf fw_8159 = 0 */
    RTK_PHY_FW_REFUSED = -1,       /* the PHY never granted the patch request */
    RTK_PHY_FW_TIMEOUT = -2,       /* a block never finished, the one retry too */
    RTK_PHY_FW_NOT_TAKEN = -3,     /* every block went, the version didn't change */
    RTK_PHY_FW_UNREADABLE = -4,    /* the adapter stopped answering (its version unread) */
};

typedef struct {
    int chip;                      /* PLA_TCR0 version bits: 0x1030 RTL8157, 0x7410 RTL8156B */
    uint8_t mac[6];
    int mac_fallback;
    unsigned mtu, rx_buf_sz;
    int phy_fw;                    /* receiver 79+rtl8159 hardening: RTK_PHY_FW_* */
    unsigned phy_fw_before, phy_fw_after;   /* SRAM_GPHY_FW_VER before and after the upload */
    int pkg;                       /* RTL8159: PLA_PKG_DET & 0x1e (0x1e/0x1c QFN68, 0x18/0x1a QFN100), -1 unread */
} rtk_info_t;

int rtk_chip_version(rtk_ctrl_fn ctrl, void *ctx);
const char *rtk_chip_name(int chip);   /* "RTL8157", "RTL8156B", "RTL8156A"; NULL: not driven here */
int rtk_chip_mbit(int chip);           /* its top speed: 5000 or 2500 */
void rtk_select_format(int chip);      /* its descriptors, without attaching (tap test) */
void rtk_use_format(int v2);           /* receiver 46: this thread's descriptor format (per RTL lane) */
int rtk_format(void);                  /* ... and which it is */
rtk_t *rtk_attach(rtk_ctrl_fn ctrl, void *ctx, const rtk_params_t *params, rtk_info_t *info);
int rtk_link_status(rtk_t *r, int *mbit, int *full, int *flow);   /* 1 up, 0 down, -1 failed */
int rtk_link_up(rtk_t *r);
void rtk_link_down(rtk_t *r);
int rtk_failed(rtk_t *r);

typedef struct {
    uint64_t rx_packets, tx_packets, tx_errors;
    uint32_t rx_errors;
    uint16_t rx_missed;            /* frames the chip dropped: no room in its RX FIFO */
} rtk_counters_t;
int rtk_counters(rtk_t *r, rtk_counters_t *c);
void rtk_u1u2(rtk_t *r, int enable);   /* the chip's own U1/U2 entry (r8153b_u1u2en) */
int rtk_u1u2_state(rtk_t *r);          /* 1 on, 0 off, -1 failed */
void rtk_free(rtk_t *r);

/* The descriptors of the chip attached last: RTL8157 16/16 (16-byte
 * aligned), RTL8156 24/8 (RX 8-byte, TX 4-byte aligned) */
unsigned rtk_rx_desc_size(void);
unsigned rtk_tx_desc_size(void);
unsigned rtk_rx_align(void);
unsigned rtk_tx_align(void);
void rtk_tx_desc(void *desc, unsigned len);
unsigned rtk_rx_len(const void *desc);       /* with the 4-byte FCS */
int rtk_rx_csum_ok(const void *desc);
void rtk_rx_desc_fill(void *desc, unsigned len_with_fcs, int csum_ok);   /* tap test */
int rtk_tx_desc_parse(const void *desc, unsigned *len);                    /* tap test */

void rtk_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#endif
