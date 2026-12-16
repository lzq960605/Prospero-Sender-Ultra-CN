/* ---- Replacements for r8152.c parts that need the kernel ---- */

/* Firmware. The RTL8157 and RTL8156 run without theirs (rtl_nic/rtl8157-1.fw
 * and friends are optional in Linux too). The RTL8159 (receiver 45) gets its
 * PHY RAM code, which it needs to link above 5 Gbit/s: Realtek's
 * out-of-tree driver's ram17 array (rtl8159_ram17.h), uploaded as Linux's
 * rtl_ram_code_speed_up() uploads an RTL_FW_PHY_SPEED_UP block (and the
 * out-of-tree driver's, with its flash bypass). r8157_hw_phy_cfg() calls
 * this before the PHY parameters and before rtl8152_set_speed(), so before
 * the link is negotiated. Each step is logged. */
static void rtl8152_apply_firmware(struct r8152 *tp, bool power_cut);   /* in glue_post.c */

/* The lane owns its RX/TX transfers; r8152.c's URB lists don't exist here. */
static void rtl_drop_queued_tx(struct r8152 *tp) { (void)tp; }
static int rtl_stop_rx(struct r8152 *tp) { (void)tp; return 0; }
