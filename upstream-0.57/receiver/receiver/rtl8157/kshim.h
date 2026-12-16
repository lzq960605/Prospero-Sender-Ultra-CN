/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Just enough of the Linux kernel's names for the RTL8157 parts of Linux's
 * drivers/net/usb/r8152.c to compile unchanged in a PS5 payload: register
 * access goes to rtk_ctrl() (a vendor control transfer over ugen), sleeps
 * are usleep(), logs go to rtk_logf(). Nothing here runs on a data path.
 */
#ifndef RTK_KSHIM_H
#define RTK_KSHIM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#ifndef ETIME
#define ETIME ETIMEDOUT
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef unsigned int gfp_t;
typedef u64 netdev_features_t;

/* the PS5 is little-endian, as the chip */
#define __le32_to_cpu(x) ((u32)(x))
#define __cpu_to_le32(x) ((u32)(x))
#define __le16_to_cpu(x) ((u16)(x))
#define __cpu_to_le16(x) ((u16)(x))
#define le32_to_cpu(x) ((u32)(x))
#define cpu_to_le32(x) ((u32)(x))
#define le16_to_cpu(x) ((u16)(x))
#define le64_to_cpu(x) ((u64)(x))
#define cpu_to_le16(x) ((u16)(x))

#define BIT(n) (1UL << (n))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (sizeof(long) * 8 - 1 - (h))))
#define ALIGN(x, a) (((x) + (a) - 1) & ~((__typeof__(x))(a) - 1))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#ifndef __packed
#define __packed __attribute__((packed))
#endif
#define fallthrough __attribute__((fallthrough))
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#define IS_ENABLED(x) 0
#define IS_REACHABLE(x) 0
#define HZ 1000

#define GFP_KERNEL 0
#define GFP_ATOMIC 0
#define kmalloc(size, flags) malloc(size)
#define kzalloc(size, flags) calloc(1, size)
#define kfree(p) free(p)
static inline void *kmemdup(const void *p, size_t n, gfp_t f) {
    (void)f;
    void *q = malloc(n);
    if (q) memcpy(q, p, n);
    return q;
}

/* atomic bit helpers: the port is driven from one thread at a time */
static inline int test_bit(int nr, const unsigned long *addr) { return (*addr >> nr) & 1; }
static inline void set_bit(int nr, unsigned long *addr) { *addr |= 1UL << nr; }
static inline void clear_bit(int nr, unsigned long *addr) { *addr &= ~(1UL << nr); }
static inline int test_and_clear_bit(int nr, unsigned long *addr) {
    int old = test_bit(nr, addr);
    clear_bit(nr, addr);
    return old;
}
#define smp_mb__after_atomic() __sync_synchronize()

static inline void msleep(unsigned ms) { usleep(ms * 1000); }
static inline void usleep_range(unsigned long lo, unsigned long hi) { (void)hi; usleep((useconds_t)lo); }
static inline void udelay(unsigned long us) { usleep((useconds_t)us); }
static inline void mdelay(unsigned long ms) { usleep((useconds_t)(ms * 1000)); }
static inline unsigned long rtk_jiffies(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)ts.tv_sec * 1000 + (unsigned long)ts.tv_nsec / 1000000;
}
#define jiffies rtk_jiffies()
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define time_after(a, b) ((long)((b) - (a)) < 0)

/* include/linux/iopoll.h: poll_timeout_us(op, cond, sleep_us, timeout_us, sleep_before_read) */
#define poll_timeout_us(op, cond, sleep_us, timeout_us, sleep_before)                    \
    ({                                                                               \
        int __ret = 0;                                                               \
        unsigned long __left = (timeout_us);                                         \
        if (sleep_before) usleep(sleep_us);                                          \
        for (;;) {                                                                   \
            op;                                                                      \
            if (cond) break;                                                         \
            if (__left < (unsigned long)(sleep_us)) {                                \
                op;                                                                  \
                if (!(cond)) __ret = -ETIMEDOUT;                                     \
                break;                                                               \
            }                                                                        \
            usleep(sleep_us);                                                        \
            __left -= (sleep_us);                                                    \
        }                                                                            \
        __ret;                                                                       \
    })
#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, sleep_before, args...)     \
    poll_timeout_us((val) = op(args), cond, sleep_us, timeout_us, sleep_before)

/* logging */
void rtk_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
struct device { int unused; };
#define dev_err(dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define dev_info(dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define dev_dbg(dev, fmt, ...) do { } while (0)
#define netif_err(tp, type, dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define netif_warn(tp, type, dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define netif_info(tp, type, dev, fmt, ...) rtk_logf("r8152: " fmt, ##__VA_ARGS__)
#define netif_dbg(tp, type, dev, fmt, ...) do { } while (0)
#define WARN_ON(x) ({ int __w = !!(x); if (__w) rtk_logf("r8152: warning in %s (line %d)", __func__, __LINE__); __w; })
#define WARN_ON_ONCE(x) WARN_ON(x)

/* the kernel objects r8152's struct holds; only a few fields are read */
enum usb_device_speed { USB_SPEED_UNKNOWN = 0, USB_SPEED_LOW, USB_SPEED_FULL, USB_SPEED_HIGH,
                        USB_SPEED_WIRELESS, USB_SPEED_SUPER, USB_SPEED_SUPER_PLUS };
enum usb_device_state { USB_STATE_NOTATTACHED = 0, USB_STATE_CONFIGURED = 7 };
struct usb_device { enum usb_device_speed speed; enum usb_device_state state; struct device dev; void *ctx; };
struct usb_interface { struct device dev; };
struct net_device_stats { unsigned long tx_dropped, rx_dropped; };
struct net_device { struct net_device_stats stats; unsigned int mtu; netdev_features_t features; unsigned char dev_addr[6]; unsigned flags; };
struct napi_struct { int unused; };
struct urb { int unused; };
struct list_head { struct list_head *next, *prev; };
struct sk_buff { int unused; };
struct sk_buff_head { int unused; };
typedef struct { int unused; } spinlock_t;
struct delayed_work { int unused; };
struct work_struct { int unused; };
struct mutex { int unused; };
struct notifier_block { int unused; };
struct tasklet_struct { int unused; };
struct ethtool_keee { int unused; };
struct firmware { size_t size; const u8 *data; };
struct page { int unused; };
typedef struct { int counter; } atomic_t;
struct mii_if_info {
    int phy_id, advertising, phy_id_mask, reg_num_mask;
    unsigned full_duplex : 1, force_media : 1, supports_gmii : 1;
    struct net_device *dev;
    int (*mdio_read)(struct net_device *, int, int);
    void (*mdio_write)(struct net_device *, int, int, int);
};
#define NETIF_F_HW_VLAN_CTAG_RX BIT_ULL(8)
#define IFF_PROMISC 0x100
#define IFF_ALLMULTI 0x200

/* include/uapi/linux/mii.h */
#define MII_BMCR 0x00
#define MII_BMSR 0x01
#define MII_PHYSID1 0x02
#define MII_PHYSID2 0x03
#define MII_ADVERTISE 0x04
#define MII_LPA 0x05
#define MII_EXPANSION 0x06
#define MII_CTRL1000 0x09
#define MII_STAT1000 0x0a
#define BMCR_RESV 0x003f
#define BMCR_SPEED1000 0x0040
#define BMCR_CTST 0x0080
#define BMCR_FULLDPLX 0x0100
#define BMCR_ANRESTART 0x0200
#define BMCR_ISOLATE 0x0400
#define BMCR_PDOWN 0x0800
#define BMCR_ANENABLE 0x1000
#define BMCR_SPEED100 0x2000
#define BMCR_LOOPBACK 0x4000
#define BMCR_RESET 0x8000
#define BMCR_SPEED10 0x0000
#define ADVERTISE_10HALF 0x0020
#define ADVERTISE_10FULL 0x0040
#define ADVERTISE_100HALF 0x0080
#define ADVERTISE_100FULL 0x0100
#define ADVERTISE_PAUSE_CAP 0x0400
#define ADVERTISE_PAUSE_ASYM 0x0800
#define ADVERTISE_1000FULL 0x0200
#define ADVERTISE_1000HALF 0x0100
/* include/uapi/linux/mdio.h */
#define MDIO_AN_10GBT_CTRL_ADV10G 0x1000
#define MDIO_AN_10GBT_CTRL_ADV5G 0x0100
#define MDIO_AN_10GBT_CTRL_ADV2_5G 0x0080
#define MDIO_EEE_100TX 0x0002
#define MDIO_EEE_1000T 0x0004
#define MDIO_EEE_10GT 0x0008
#define MDIO_EEE_2_5GT 0x0001
#define MDIO_EEE_5GT 0x0002
/* ethtool */
#define AUTONEG_DISABLE 0x00
#define AUTONEG_ENABLE 0x01
#define DUPLEX_HALF 0x00
#define DUPLEX_FULL 0x01
#define SPEED_10 10
#define SPEED_100 100
#define SPEED_1000 1000
#define SPEED_2500 2500
#define SPEED_5000 5000
#define SPEED_10000 10000
#define WAKE_PHY BIT(0)
#define WAKE_UCAST BIT(1)
#define WAKE_MCAST BIT(2)
#define WAKE_BCAST BIT(3)
#define WAKE_MAGIC BIT(5)
#define WAKE_ANY (WAKE_PHY | WAKE_MAGIC | WAKE_UCAST | WAKE_BCAST | WAKE_MCAST)
#define device_set_wakeup_enable(dev, on) do { } while (0)
#define MDIO_MMD_AN 7
#define MDIO_AN_EEE_ADV 60
#define MDIO_AN_EEE_LPABLE 61
/* if_ether.h / if_vlan.h */
#define ETH_ALEN 6
#define ETH_HLEN 14
#define ETH_FCS_LEN 4
#define ETH_ZLEN 60
#define ETH_DATA_LEN 1500
#define ETH_FRAME_LEN 1514
#define VLAN_HLEN 4
#define VLAN_ETH_HLEN 18
#define VLAN_ETH_FRAME_LEN 1518
#define RTL8153_MAX_PACKET 9216
#define RTL8153_MAX_MTU (RTL8153_MAX_PACKET - VLAN_ETH_HLEN - ETH_FCS_LEN)

/* USB control transfers go here (rtl8157_hw.c's caller supplies it) */
#define USB_CTRL_GET_TIMEOUT 5000
#define USB_CTRL_SET_TIMEOUT 5000
int rtk_ctrl(struct usb_device *udev, u8 request, u8 requesttype, u16 value, u16 index, void *data,
             u16 size, int timeout);
#define usb_control_msg(udev, pipe, request, requesttype, value, index, data, size, timeout) \
    rtk_ctrl(udev, request, requesttype, value, index, data, size, timeout)
#define usb_queue_reset_device(intf) do { } while (0)
#define usb_kill_urb(urb) do { } while (0)
#define usb_enable_lpm(udev) do { } while (0)
#define usb_disable_lpm(udev) do { } while (0)

#endif
