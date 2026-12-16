/* ---- The lane's entry points (rtl8157_hw.h), in r8152.c's order ----
 *
 * Linux, for an RTL8157 (RTL_VER_16):
 *   probe:  rtl_ops_init (RTL_VER_16 case) + r8157_desc_init, the probe's
 *           speed/advertising defaults, rtl_ops.init = r8156_init
 *   hw_phy_work: hw_phy_cfg = r8157_hw_phy_cfg, then rtl8152_set_speed
 *   probe:  set_ethernet_addr (PLA_BACKUP -> PLA_IDR)
 *   open:   rtl_ops.up = rtl8156_up
 *   carrier on (set_carrier): rtl_ops.enable = rtl8156_enable,
 *           _rtl8152_set_rx_mode
 *   carrier off: rtl_ops.disable = rtl8153_disable
 * rtk_attach() runs the first four, rtk_link_up()/rtk_link_down() the last.
 *
 * The RTL8156 family (receiver 36) the same way, from rtl_ops_init()'s cases:
 *   RTL_VER_10/11 (0x7020/0x7030, RTL8156A): hw_phy_cfg r8156_hw_phy_cfg,
 *           disable rtl8156_disable, r8152_desc_init
 *   RTL_VER_12/13 (0x7400/0x7410, RTL8156B; the BG package reads 0x7410
 *           too): hw_phy_cfg r8156b_hw_phy_cfg, disable rtl8153_disable,
 *           r8152_desc_init
 * all with init r8156_init, enable rtl8156_enable, up rtl8156_up, 2.5G.
 * r8152_desc_init's descriptors: rx_desc (24 bytes, 8-byte aligned) and
 * tx_desc (8 bytes, 4-byte aligned), not the RTL8157's v2 (16 and 16).
 * The optional PHY firmware (rtl_nic/rtl8156a-2.fw, rtl8156b-2.fw) is not
 * loaded, as Linux runs without it when the file is missing.
 *
 * The RTL8159 10 GbE (receiver 44), from rtl_ops_init()'s RTL_VER_17 case
 * (0x2020): the RTL8157's functions (r8156_init, r8157_hw_phy_cfg,
 * rtl8156_enable/up, rtl8153_disable, r8157_desc_init: v2 descriptors),
 * whose RTL_VER_17 branches came verbatim with them, plus 10 Gbit/s
 * support, EEE 10GBASE-T and a 48 KB RX buffer. Receiver 45: its PHY RAM
 * code is uploaded (glue_pre.h's rtl8152_apply_firmware, rtl8159_ram17.h),
 * which Linux takes from rtl_nic/rtl8159-1.fw; without it the chip is
 * reported to stop at 5 Gbit/s. Never run on a PS5: the lane says so.
 */
#include "rtl8157_hw.h"

/* ---- The RTL8159 PHY RAM code upload (glue_pre.h says why) ---- */
#include "rtl8159_ram17.h"

static bool rtk_gphy_flash_used(struct r8152 *tp) {      /* out-of-tree r8156b_flash_used() */
    if (!(ocp_read_word(tp, MCU_TYPE_PLA, PLA_GPHY_CTRL) & GPHY_FLASH)) return false;
    return !(ocp_read_word(tp, MCU_TYPE_USB, USB_GPHY_CTRL) & BYPASS_FLASH);
}

/* receiver 79+rtl8159 hardening: defined here (was further down) so that
 * rtl8152_apply_firmware() can reach the lane's choice and leave its result.
 * tp is the first member: r8152.c's functions get &r->tp, and (struct rtk *)tp
 * is r again. */
struct rtk {
    struct r8152 tp;
    struct usb_device udev;
    struct usb_interface intf;
    struct net_device netdev;
    rtk_ctrl_fn ctrl;
    void *ctx;
    int no_phy_fw;                 /* rtk_params_t.no_phy_fw */
    int phy_fw;                    /* RTK_PHY_FW_* */
    u16 phy_fw_before, phy_fw_after;
};

/* receiver 79+rtl8159 hardening: Linux's rtl_ram_code_speed_up() polls
 * POL_GPHY_PATCH 1000 times back to back after each block (Realtek's
 * out-of-tree driver the same), about 0.1-0.2 s of control transfers on a
 * PC. A host whose control transfers are quicker gives the PHY less time
 * than Linux does; so, once those 1000 are spent, up to this many more
 * reads 1 ms apart. Bounded: at most ~0.25 s more a block. */
#define RTK_RAM_EXTRA_POLLS 250

/* One pass of rtl_ram_code_speed_up()'s upload of rtl8159_ram17: the patch
 * request, each 2048-byte block to USB 0x9A00 behind GPHY_PATCH_DONE |
 * BACKUP_RESTRORE, POL_GPHY_PATCH set and polled until the PHY clears it,
 * then the request released (always, as Linux does; Realtek's driver leaves
 * it set after a timeout). 0: every block went and finished; -1: the PHY
 * refused the request; -2: a block never finished; -3: the adapter stopped
 * answering. *blocks: the blocks sent. */
static int rtk_ram17_pass(struct r8152 *tp, bool wait, unsigned *blocks) {
    *blocks = 0;
    if (rtl_phy_patch_request(tp, true, wait)) return -1;
    const u8 *data = rtl8159_ram17;
    u32 len = sizeof(rtl8159_ram17);
    int ret = 0;
    while (len) {
        u32 size = len < 2048 ? len : 2048;
        ocp_word_set_bits(tp, MCU_TYPE_USB, USB_GPHY_CTRL, GPHY_PATCH_DONE | BACKUP_RESTRORE);
        generic_ocp_write(tp, 0x9A00, 0xff, (u16)size, (void *)data, MCU_TYPE_USB);
        data += size;
        len -= size;
        (*blocks)++;
        ocp_word_set_bits(tp, MCU_TYPE_PLA, PLA_POL_GPIO_CTRL, POL_GPHY_PATCH);
        int done = 0;
        for (int i = 0; i < 1000 && !done; i++)
            done = !(ocp_read_word(tp, MCU_TYPE_PLA, PLA_POL_GPIO_CTRL) & POL_GPHY_PATCH);
        for (int i = 0; i < RTK_RAM_EXTRA_POLLS && !done && !test_bit(RTL8152_INACCESSIBLE, &tp->flags); i++) {
            usleep(1000);
            done = !(ocp_read_word(tp, MCU_TYPE_PLA, PLA_POL_GPIO_CTRL) & POL_GPHY_PATCH);
        }
        if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) {
            ret = -3;
            break;
        }
        if (!done) {
            ret = -2;
            break;
        }
    }
    rtl_reset_ocp_base(tp);
    rtl_phy_patch_request(tp, false, wait);
    return ret;
}

static void rtl8152_apply_firmware(struct r8152 *tp, bool power_cut) {
    struct rtk *r = (struct rtk *)tp;
    if (tp->version != RTL_VER_17) return;
    bool wait = !power_cut;
    rtl_reset_ocp_base(tp);
    u16 before = sram_read(tp, SRAM_GPHY_FW_VER);
    r->phy_fw_before = r->phy_fw_after = before;
    /* receiver 79+rtl8159 hardening: a failed read is 0xffff (get_registers),
     * which looked like firmware "in place already" */
    if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) {
        r->phy_fw = RTK_PHY_FW_UNREADABLE;
        rtk_logf("RTL8159: its PHY firmware version could not be read (the adapter stopped answering): no upload");
        return;
    }
    if (before >= RTL8159_RAM_CODE_VER) {
        r->phy_fw = RTK_PHY_FW_PRESENT;
        rtk_logf("RTL8159: PHY firmware 0x%04x is in place already (0x%04x or newer wanted): no upload",
                 before, RTL8159_RAM_CODE_VER);
        return;
    }
    if (r->no_phy_fw) {          /* receiver 79+rtl8159 hardening: rtl-link.conf fw_8159 = 0 */
        r->phy_fw = RTK_PHY_FW_SKIPPED;
        rtk_logf("RTL8159: PHY firmware 0x%04x, older than 0x%04x: NOT uploaded (rtl-link.conf fw_8159 = 0), "
                 "expect at most 5 Gbit/s", before, RTL8159_RAM_CODE_VER);
        return;
    }
    rtk_logf("RTL8159: PHY firmware 0x%04x, older than 0x%04x: uploading the PHY RAM code (%u bytes)",
             before, RTL8159_RAM_CODE_VER, (unsigned)sizeof(rtl8159_ram17));
    if (rtk_gphy_flash_used(tp)) ocp_word_set_bits(tp, MCU_TYPE_USB, USB_GPHY_CTRL, BYPASS_FLASH);
    unsigned blocks = 0, all = (unsigned)((sizeof(rtl8159_ram17) + 2047) / 2048);
    int ret = rtk_ram17_pass(tp, wait, &blocks);
    if (ret == -1) {
        r->phy_fw = RTK_PHY_FW_REFUSED;
        rtk_logf("RTL8159: the PHY refused the patch request: no upload, expect at most 5 Gbit/s");
        return;
    }
    /* receiver 79+rtl8159 hardening: one more pass after a block that never
     * finished. Every block of ram17 starts by selecting its own OCP base and
     * its first sets the patch key and lock again, so a pass from the start is
     * what Linux does when it probes the adapter again after a reset (the PHY
     * keeps its RAM over a USB reset: that's why the version is checked). */
    if (ret == -2) {
        rtk_logf("RTL8159: PHY RAM code block %u of %u TIMED OUT (the PHY never took it); patch request released, "
                 "uploading it all once more", blocks, all);
        ret = rtk_ram17_pass(tp, wait, &blocks);
        if (ret == -1) {
            r->phy_fw = RTK_PHY_FW_REFUSED;
            rtk_logf("RTL8159: the PHY refused the second patch request: no upload, expect at most 5 Gbit/s");
            return;
        }
    }
    u16 after = sram_read(tp, SRAM_GPHY_FW_VER);
    if (ret == -3 || test_bit(RTL8152_INACCESSIBLE, &tp->flags)) {
        r->phy_fw = RTK_PHY_FW_UNREADABLE;
        rtk_logf("RTL8159: the adapter stopped answering during the PHY RAM code upload (block %u of %u)", blocks,
                 all);
        return;
    }
    r->phy_fw_after = after;
    r->phy_fw = ret == -2 ? RTK_PHY_FW_TIMEOUT : after >= RTL8159_RAM_CODE_VER ? RTK_PHY_FW_APPLIED
                                                                                : RTK_PHY_FW_NOT_TAKEN;
    rtk_logf("RTL8159: PHY firmware 0x%04x -> 0x%04x, %u of %u blocks sent%s%s", before, after, blocks, all,
             ret == -2 ? ", a block TIMED OUT again" : "",
             r->phy_fw == RTK_PHY_FW_APPLIED ? ": applied"
                                             : ": the upload did NOT take, expect at most 5 Gbit/s (fw_8159 = 0 in "
                                               "rtl-link.conf skips it)");
}

/* The descriptor format of the adapter this thread works with (receiver 46:
 * up to three RTL lanes at once, each sets its own on its threads) */
static __thread int rtk_v2 = 1;

void rtk_use_format(int v2) { rtk_v2 = v2; }
int rtk_format(void) { return rtk_v2; }

typedef struct {
    int raw, version, v2, mbit;
    const char *name;
} rtk_chip_t;

static const rtk_chip_t rtk_chips[] = {
    {0x2020, RTL_VER_17, 1, 10000, "RTL8159"},
    {0x1030, RTL_VER_16, 1, 5000, "RTL8157"},
    {0x7410, RTL_VER_13, 0, 2500, "RTL8156B"},
    {0x7400, RTL_VER_12, 0, 2500, "RTL8156B"},
    {0x7030, RTL_VER_11, 0, 2500, "RTL8156A"},
    {0x7020, RTL_VER_10, 0, 2500, "RTL8156A"},
};

static const rtk_chip_t *rtk_chip(int raw) {
    for (unsigned i = 0; i < sizeof(rtk_chips) / sizeof(rtk_chips[0]); i++)
        if (rtk_chips[i].raw == raw) return &rtk_chips[i];
    return NULL;
}

const char *rtk_chip_name(int raw) {
    const rtk_chip_t *c = rtk_chip(raw);
    return c ? c->name : NULL;
}

int rtk_chip_mbit(int raw) {
    const rtk_chip_t *c = rtk_chip(raw);
    return c ? c->mbit : 0;
}

void rtk_select_format(int raw) {
    const rtk_chip_t *c = rtk_chip(raw);
    rtk_v2 = c ? c->v2 : 1;
}

int rtk_ctrl(struct usb_device *udev, u8 request, u8 requesttype, u16 value, u16 index, void *data,
             u16 size, int timeout) {
    (void)timeout;
    struct rtk *r = udev->ctx;
    return r->ctrl(r->ctx, (requesttype & 0x80) != 0, request, value, index, data, size);
}

static int rtk_read_tcr_version(struct rtk *r) {
    u32 tcr = 0;
    for (int i = 0; i < 3; i++) {
        if (r->ctrl(r->ctx, 1, RTL8152_REQ_GET_REGS, PLA_TCR0, MCU_TYPE_PLA, &tcr, sizeof(tcr)) > 0)
            return (int)((le32_to_cpu(tcr) >> 16) & VERSION_MASK);
    }
    return -1;
}

int rtk_chip_version(rtk_ctrl_fn ctrl, void *ctx) {
    struct rtk probe;
    memset(&probe, 0, sizeof(probe));
    probe.ctrl = ctrl;
    probe.ctx = ctx;
    return rtk_read_tcr_version(&probe);
}

static int valid_mac(const u8 *m) {
    static const u8 zero[6];
    return !(m[0] & 1) && memcmp(m, zero, 6) != 0;
}

/* r8152.c's __rtl8152_set_mac_address(), its register part */
static void rtk_write_mac(struct r8152 *tp, const u8 *mac) {
    u8 buf[8] = {0};
    memcpy(buf, mac, 6);
    memcpy(tp->netdev->dev_addr, mac, 6);
    ocp_write_byte(tp, MCU_TYPE_PLA, PLA_CRWECR, CRWECR_CONFIG);
    pla_ocp_write(tp, PLA_IDR, BYTE_EN_SIX_BYTES, 8, buf);
    ocp_write_byte(tp, MCU_TYPE_PLA, PLA_CRWECR, CRWECR_NORAML);
}

/* r8152.c's _rtl8152_set_rx_mode() for a netdev that is neither
 * promiscuous nor in any multicast group: its own address and broadcast */
static void rtk_set_rx_mode(struct r8152 *tp) {
    __le32 tmp[2] = {0, 0};
    u32 ocp_data = ocp_read_dword(tp, MCU_TYPE_PLA, PLA_RCR);
    ocp_data &= ~RCR_ACPT_ALL;
    ocp_data |= RCR_AB | RCR_APM;
    pla_ocp_write(tp, PLA_MAR, BYTE_EN_DWORD, sizeof(tmp), tmp);
    ocp_write_dword(tp, MCU_TYPE_PLA, PLA_RCR, ocp_data);
}

rtk_t *rtk_attach(rtk_ctrl_fn ctrl, void *ctx, const rtk_params_t *p, rtk_info_t *info) {
    struct rtk *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    struct r8152 *tp = &r->tp;
    r->ctrl = ctrl;
    r->ctx = ctx;
    r->udev.ctx = r;
    r->udev.speed = p->usb_super ? USB_SPEED_SUPER : USB_SPEED_HIGH;
    r->udev.state = USB_STATE_CONFIGURED;
    tp->udev = &r->udev;
    tp->intf = &r->intf;
    tp->netdev = &r->netdev;
    memset(info, 0, sizeof(*info));

    int raw = rtk_read_tcr_version(r);
    info->chip = raw;
    const rtk_chip_t *chip = rtk_chip(raw);   /* __rtl_get_hw_ver() */
    if (!chip) {
        rtk_logf("rtl815x: chip version 0x%04x is not one this lane drives (RTL8159 0x2020, RTL8157 0x1030, "
                 "RTL8156B 0x7410/0x7400, RTL8156A 0x7030/0x7020)", raw);
        free(r);
        return NULL;
    }
    tp->version = chip->version;
    rtk_v2 = chip->v2;
    r->no_phy_fw = p->no_phy_fw;
    info->pkg = -1;
    if (tp->version == RTL_VER_17) {
        /* receiver 79+rtl8159 hardening: Realtek's out-of-tree driver reads
         * PLA_PKG_DET (__rtl_get_pkg_det(), 3 tries, PKG_MASK 0x1e) to tell its
         * RTL_VER_17_QFN68 from RTL_VER_17_QFN100; Linux doesn't. Read and
         * logged only, so that a log says which package this adapter has */
        u32 pkg = 0;
        for (int i = 0; i < 3; i++)
            if (r->ctrl(r->ctx, 1, RTL8152_REQ_GET_REGS, 0xdc48, MCU_TYPE_PLA, &pkg, sizeof(pkg)) == 4) {
                info->pkg = (int)(le32_to_cpu(pkg) & 0x1e);
                break;
            }
    }

    /* rtl_ops_init(), the chip's case */
    tp->eee_en = true;
    tp->eee_adv = MDIO_EEE_1000T | MDIO_EEE_100TX;
    switch (tp->version) {
    case RTL_VER_17:              /* RTL8159: rtl_ops_init's RTL_VER_17 case */
        tp->eee_adv |= MDIO_EEE_10GT;
        tp->eee_adv2 = MDIO_EEE_2_5GT | MDIO_EEE_5GT;
        tp->support_2500full = 1;
        tp->support_5000full = 1;
        tp->support_10000full = 1;
        tp->rx_buf_sz = 48 * 1024;
        tp->rx_desc.size = sizeof(struct rx_desc_v2);      /* r8157_desc_init() */
        tp->rx_desc.align = 16;
        tp->tx_desc.size = sizeof(struct tx_desc_v2);
        tp->tx_desc.align = 16;
        break;
    case RTL_VER_16:
        tp->eee_adv2 = MDIO_EEE_2_5GT | MDIO_EEE_5GT;
        tp->support_2500full = 1;
        tp->support_5000full = 1;
        tp->rx_buf_sz = 32 * 1024;
        tp->rx_desc.size = sizeof(struct rx_desc_v2);      /* r8157_desc_init() */
        tp->rx_desc.align = 16;
        tp->tx_desc.size = sizeof(struct tx_desc_v2);
        tp->tx_desc.align = 16;
        break;
    default:                      /* RTL_VER_10..13: RTL8156A and RTL8156B */
        if (tp->version == RTL_VER_10) {
            tp->eee_en = false;   /* rtl_ops_init sets no EEE defaults for RTL_VER_10 */
            tp->eee_adv = 0;
        } else {
            tp->eee_adv2 = MDIO_EEE_2_5GT;
        }
        tp->support_2500full = 1;
        tp->rx_buf_sz = 48 * 1024;
        tp->rx_desc.size = sizeof(struct rx_desc);         /* r8152_desc_init() */
        tp->rx_desc.align = 8;
        tp->tx_desc.size = sizeof(struct tx_desc);
        tp->tx_desc.align = 4;
        break;
    }
    if (p->rx_buf_sz) tp->rx_buf_sz = p->rx_buf_sz;
    /* receiver 53: the RTL8156 family no bigger than Linux's 48 KB. rtl-link.conf's
     * rx_kb (128, tuned on the RTL8157) went into this chip's USB_RX_EARLY_SIZE as
     * ~3x what any Linux driver gives it, and the PS5 powered off moments after an
     * RTL8156B came up with it (2026-10-26 17:29, 18:16, 18:21) */
    /* receiver 62: rtl-link.conf rx_kb_8156 raises it (to test: 48 KB caps the
     * RTL8156B near 190 MB/s, 40 KB a USB transfer, its I/O thread at 99%; the
     * PS5's power-offs of 17:29-18:21 were U2P3, fixed in receiver 55) */
    /* receiver 64: back to 48 KB whatever rx_kb_8156 says: at 64 KB an RTL8156B
     * reached 230 MB/s and the PS5 powered off (2026-10-27 02:13) */
    unsigned cap_8156 = 48 * 1024;
    (void)p->rx_cap_8156;
    if (tp->version >= RTL_VER_10 && tp->version <= RTL_VER_13 && tp->rx_buf_sz > cap_8156) {
        rtk_logf("RTL8156: rx_kb %u from rtl-link.conf is more than this chip's limit: %u KB used (rx_kb_8156)",
                 tp->rx_buf_sz >> 10, cap_8156 >> 10);
        tp->rx_buf_sz = cap_8156;
    }
    if (p->no_eee) tp->eee_en = false;   /* rtl-link.conf eee=0 */

    /* rtl8152_probe_once() */
    tp->mii.supports_gmii = 1;
    tp->mii.phy_id = R8152_PHY_ID;
    r->netdev.features = NETIF_F_HW_VLAN_CTAG_RX;
    r->netdev.mtu = p->mtu ? p->mtu : ETH_DATA_LEN;
    if (r->netdev.mtu > size_to_mtu(16 * 1024)) r->netdev.mtu = size_to_mtu(16 * 1024);
    /* receiver 79+rtl8159 hardening: r8153_set_rx_early_size() writes
     * (rx_buf_sz - rx_reserved_size(mtu)) / 16 to USB_RX_EARLY_SIZE, a u32 that
     * wraps if the buffer can't hold one frame. Room for a frame and 4 KB more,
     * whatever rtl-link.conf says (the lane sizes its RX transfers from
     * info->rx_buf_sz, so they follow) */
    if (tp->version == RTL_VER_17) {
        u32 least = (rx_reserved_size(tp, r->netdev.mtu) + 4096 + 1023) & ~1023u;
        if (tp->rx_buf_sz < least) {
            rtk_logf("RTL8159: an RX buffer of %u KB can't hold a %u-byte frame: %u KB used", tp->rx_buf_sz >> 10,
                     r->netdev.mtu, least >> 10);
            tp->rx_buf_sz = least;
        }
    }
    tp->autoneg = AUTONEG_ENABLE;
    tp->speed = SPEED_100;
    tp->advertising = RTL_ADVERTISED_10_HALF | RTL_ADVERTISED_10_FULL |
                      RTL_ADVERTISED_100_HALF | RTL_ADVERTISED_100_FULL;
    if (r->udev.speed >= USB_SPEED_SUPER) {
        if (tp->support_2500full) {
            tp->speed = SPEED_2500;
            tp->advertising |= RTL_ADVERTISED_2500_FULL;
        }
        if (tp->support_5000full) {
            tp->speed = SPEED_5000;
            tp->advertising |= RTL_ADVERTISED_5000_FULL;
        }
        if (tp->support_10000full) {
            tp->speed = SPEED_10000;
            tp->advertising |= RTL_ADVERTISED_10000_FULL;
        }
    } else {
        tp->speed = SPEED_1000;
    }
    tp->advertising |= RTL_ADVERTISED_1000_FULL;
    tp->duplex = DUPLEX_FULL;
    tp->saved_wolopts = 0;          /* no wake-on-LAN: rtl8156_up turns it off */

    r8156_init(tp);                 /* rtl_ops.init */
    if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) goto failed;
    /* receiver 79+rtl8159 hardening: Linux's r8156_init() ends with
     * r8156_mac_clk_spd(tp, true), the MAC's clock slowed while the link idles
     * (EEE, ALDPS); Realtek's own r8159_init() (out-of-tree r8152 2.22.1) calls
     * r8156_mac_clk_spd(tp, false) instead, the clock never slowed. Theirs for
     * the 10 Gbit/s chip; the RTL8157 and RTL8156 keep Linux's */
    if (tp->version == RTL_VER_17) r8156_mac_clk_spd(tp, false);
    if (tp->version >= RTL_VER_16)  /* rtl_hw_phy_work_func_t: rtl_ops.hw_phy_cfg (RTL8157 and RTL8159) */
        r8157_hw_phy_cfg(tp);
    else if (tp->version >= RTL_VER_12)
        r8156b_hw_phy_cfg(tp);
    else
        r8156_hw_phy_cfg(tp);
    rtl8152_set_speed(tp, tp->autoneg, tp->speed, tp->duplex, tp->advertising);
    if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) goto failed;

    /* determine_ethernet_addr(): PLA_BACKUP for every version but 01 */
    u8 mac[8] = {0};
    if (pla_ocp_read(tp, PLA_BACKUP, 8, mac) < 0 || !valid_mac(mac)) {
        if (p->fallback_mac) memcpy(mac, p->fallback_mac, 6);
        info->mac_fallback = 1;
    }
    rtk_write_mac(tp, mac);
    memcpy(info->mac, mac, 6);

    rtl8156_up(tp);                 /* rtl8152_open -> rtl_ops.up */
    if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) goto failed;
    info->mtu = r->netdev.mtu;
    info->rx_buf_sz = tp->rx_buf_sz;
    info->phy_fw = r->phy_fw;       /* receiver 79+rtl8159 hardening: the PHY RAM code's outcome */
    info->phy_fw_before = r->phy_fw_before;
    info->phy_fw_after = r->phy_fw_after;
    return r;

failed:
    rtk_logf("%s: a register access failed during bring-up", chip->name);
    free(r);
    return NULL;
}

int rtk_link_status(rtk_t *r, int *mbit, int *full, int *flow) {
    struct r8152 *tp = &r->tp;
    u16 speed = rtl8152_get_speed(tp);
    if (test_bit(RTL8152_INACCESSIBLE, &tp->flags)) return -1;
    *full = (speed & FULL_DUP) != 0;
    *flow = is_flow_control(speed);
    if (!(speed & LINK_STATUS)) {
        *mbit = 0;
        return 0;
    }
    *mbit = (speed & _10000bps) ? 10000 : (speed & _5000bps) ? 5000 : (speed & _2500bps) ? 2500
          : (speed & _1000bps) ? 1000 : (speed & _100bps) ? 100 : (speed & _10bps) ? 10 : -1;
    return 1;
}

int rtk_link_up(rtk_t *r) {
    struct r8152 *tp = &r->tp;
    rtl8156_enable(tp);             /* set_carrier: rtl_ops.enable */
    rtk_set_rx_mode(tp);            /* _rtl8152_set_rx_mode */
    return test_bit(RTL8152_INACCESSIBLE, &tp->flags) ? -1 : 0;
}

void rtk_link_down(rtk_t *r) {
    if (r->tp.version == RTL_VER_10 || r->tp.version == RTL_VER_11)
        rtl8156_disable(&r->tp);    /* set_carrier: rtl_ops.disable */
    else
        rtl8153_disable(&r->tp);
}

int rtk_failed(rtk_t *r) {
    return test_bit(RTL8152_INACCESSIBLE, &r->tp.flags);
}

unsigned rtk_rx_desc_size(void) { return rtk_v2 ? sizeof(struct rx_desc_v2) : sizeof(struct rx_desc); }
unsigned rtk_tx_desc_size(void) { return rtk_v2 ? sizeof(struct tx_desc_v2) : sizeof(struct tx_desc); }
unsigned rtk_rx_align(void) { return rtk_v2 ? 16 : 8; }    /* rx_desc.align */
unsigned rtk_tx_align(void) { return rtk_v2 ? 16 : 4; }    /* tx_desc.align */

/* No offload. RTL8157: r8157_tx_csum() + r8157_tx_len(): opts1 len | TX_FS
 * | TX_LS, opts2 0, opts3 len << 4, opts4 TX_SIG. RTL8156: r8152_tx_csum()
 * + r8152_tx_len(): opts1 len | TX_FS | TX_LS, opts2 0. */
void rtk_tx_desc(void *desc, unsigned len) {
    if (!rtk_v2) {
        struct tx_desc *d = desc;
        d->opts1 = cpu_to_le32(len | TX_FS | TX_LS);
        d->opts2 = 0;
        return;
    }
    struct tx_desc_v2 *d = desc;
    d->opts1 = cpu_to_le32(len | TX_FS | TX_LS);
    d->opts2 = 0;
    d->opts3 = cpu_to_le32(tx_v2_set_len(len));
    d->opts4 = cpu_to_le32(TX_SIG);
}

/* r8157_rx_len() / r8152_rx_len(): the frame's length with its FCS */
unsigned rtk_rx_len(const void *desc) {
    if (!rtk_v2) {
        const struct rx_desc *d = desc;
        return le32_to_cpu(d->opts1) & RX_LEN_MASK;
    }
    const struct rx_desc_v2 *d = desc;
    return rx_v2_get_len(le32_to_cpu(d->opts1));
}

/* r8157_rx_csum() / r8152_rx_csum(), IPv4 only (the lane's): 1 when the chip
 * checked the IPv4 header and the TCP/UDP checksum and found both right */
int rtk_rx_csum_ok(const void *desc) {
    if (!rtk_v2) {
        const struct rx_desc *d = desc;
        u32 opts2 = le32_to_cpu(d->opts2), opts3 = le32_to_cpu(d->opts3);
        if (!(opts2 & RD_IPV4_CS) || (opts3 & IPF)) return 0;
        if ((opts2 & RD_UDP_CS) && !(opts3 & UDPF)) return 1;
        if ((opts2 & RD_TCP_CS) && !(opts3 & TCPF)) return 1;
        return 0;
    }
    const struct rx_desc_v2 *d = desc;
    u32 opts3 = le32_to_cpu(d->opts3);
    if ((opts3 & (RD_IPV4_CS_2 | IPF_2)) == (RD_IPV4_CS_2 | IPF_2)) return 0;
    if (!(opts3 & RD_IPV4_CS_2)) return 0;
    if ((opts3 & (RD_TCP_CS_2 | TCPF_2)) == RD_TCP_CS_2) return 1;
    if ((opts3 & (RD_UDP_CS_2 | UDPF_2)) == RD_UDP_CS_2) return 1;
    return 0;
}

/* The tap test's chip: the descriptors the real one writes */
void rtk_rx_desc_fill(void *desc, unsigned len_with_fcs, int csum_ok_tcp) {
    if (!rtk_v2) {
        struct rx_desc *d = desc;
        memset(d, 0, sizeof(*d));
        d->opts1 = cpu_to_le32(len_with_fcs & RX_LEN_MASK);
        if (csum_ok_tcp) d->opts2 = cpu_to_le32(RD_IPV4_CS | RD_TCP_CS);
        return;
    }
    struct rx_desc_v2 *d = desc;
    memset(d, 0, sizeof(*d));
    d->opts1 = cpu_to_le32((u32)len_with_fcs << 17);
    if (csum_ok_tcp) d->opts3 = cpu_to_le32(RD_IPV4_CS_2 | RD_TCP_CS_2);
}

int rtk_tx_desc_parse(const void *desc, unsigned *len) {
    if (!rtk_v2) {
        const struct tx_desc *d = desc;
        u32 opts1 = le32_to_cpu(d->opts1);
        if ((opts1 & (TX_FS | TX_LS)) != (TX_FS | TX_LS)) return -1;
        *len = opts1 & TX_LEN_MAX;
        return 0;
    }
    const struct tx_desc_v2 *d = desc;
    if ((le32_to_cpu(d->opts4) & (0x1fu << 27)) != TX_SIG) return -1;
    if ((le32_to_cpu(d->opts1) & (TX_FS | TX_LS)) != (TX_FS | TX_LS)) return -1;
    *len = le32_to_cpu(d->opts3) >> 4;
    return 0;
}

/* The chip's tally counters (PLA_TALLYCNT, as rtl8152_get_ethtool_stats) */
int rtk_counters(rtk_t *r, rtk_counters_t *c) {
    struct tally_counter t;
    if (pla_ocp_read(&r->tp, PLA_TALLYCNT, sizeof(t), &t) < 0) return -1;
    c->rx_packets = le64_to_cpu(t.rx_packets);
    c->tx_packets = le64_to_cpu(t.tx_packets);
    c->rx_errors = le32_to_cpu(t.rx_errors);
    c->rx_missed = le16_to_cpu(t.rx_missed);
    c->tx_errors = le64_to_cpu(t.tx_errors);
    return 0;
}

/* The chip starting U1/U2 itself (USB_LPM_CONFIG's LPM_U1U2_EN, which
 * r8156b_init sets at SuperSpeed): r8153b_u1u2en */
void rtk_u1u2(rtk_t *r, int enable) {
    r8153b_u1u2en(&r->tp, enable != 0);
}

int rtk_u1u2_state(rtk_t *r) {
    int v = ocp_read_word(&r->tp, MCU_TYPE_USB, USB_LPM_CONFIG);
    return test_bit(RTL8152_INACCESSIBLE, &r->tp.flags) ? -1 : (v & LPM_U1U2_EN) != 0;
}

void rtk_free(rtk_t *r) {
    free(r);
}
