/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * netprobe: can a PS5 have Wi-Fi and Ethernet up at once?
 *
 * Start the PS5 on Wi-Fi with the Ethernet cable plugged into the PC
 * (PC set to 10.0.0.1/24), then send this payload to the ELF loader.
 * It writes /data/prospero-sender/netprobe.txt (fetch it over FTP):
 *   1. every network interface, its flags and IPv4 address;
 *   2. for each interface that isn't loopback and has no IPv4 address yet
 *      (the idle Ethernet port), it sets IFF_UP and adds 10.0.0.2/24;
 *   3. the list again, 5 seconds later, to see whether the system kept it;
 *   4. each Wi-Fi interface's network, band and channel;
 *   5. the USB device nodes in /dev (ugen*, usb*): if a payload can open
 *      them, a USB device can be driven from user space, no kernel driver.
 * With a USB Ethernet dongle plugged in, a new interface in step 1 (axge0,
 * ue0, ure0, cdce0) means the kernel already has a driver for it.
 * Then ping 10.0.0.2 from the PC. A reboot undoes everything.
 *
 * Build: make (tools/mux_receiver/Makefile, PS5 payload SDK)
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#if defined(__FreeBSD__) && __has_include(<dev/usb/usb_ioctl.h>)
#define NETPROBE_USB 1
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#endif
#include <sys/sockio.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#if __has_include(<net80211/ieee80211_ioctl.h>)
#define NETPROBE_WIFI 1
#include <net80211/ieee80211.h>
#include <net80211/ieee80211_ioctl.h>
#endif

#define LOG_PATH "/data/prospero-sender/netprobe.txt"
#define PROBE_IP "10.0.0.2"
#define PROBE_MASK "255.255.255.0"

static FILE *out;

static void list(const char *title) {
    fprintf(out, "== %s\n", title);
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifaddrs *all = NULL;
    if (getifaddrs(&all) != 0) {
        fprintf(out, "getifaddrs failed: errno %d\n", errno);
        return;
    }
    for (struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr) continue;
        if (i->ifa_addr->sa_family == AF_LINK) {
            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, i->ifa_name, IFNAMSIZ - 1);
            int flags = ioctl(s, SIOCGIFFLAGS, &ifr) == 0 ? (ifr.ifr_flags & 0xffff) : -1;
            fprintf(out, "%-10s flags 0x%04x%s%s\n", i->ifa_name, flags,
                    flags >= 0 && (flags & IFF_UP) ? " UP" : " down",
                    flags >= 0 && (flags & IFF_RUNNING) ? " RUNNING(link)" : "");
        } else if (i->ifa_addr->sa_family == AF_INET) {
            char ip[32];
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof(ip));
            fprintf(out, "%-10s   inet %s\n", i->ifa_name, ip);
        }
    }
    freeifaddrs(all);
    close(s);
    fflush(out);
}

static int has_ipv4(struct ifaddrs *all, const char *name) {
    for (struct ifaddrs *i = all; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strcmp(i->ifa_name, name) == 0) return 1;
    return 0;
}

/* Whether some interface already has addr: then the direct link is set up. */
static int address_taken(struct ifaddrs *all, const char *addr) {
    struct in_addr want;
    inet_aton(addr, &want);
    for (struct ifaddrs *i = all; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
            ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr == want.s_addr) return 1;
    return 0;
}

static void usb_nodes(void) {
    fprintf(out, "== /dev USB nodes (open O_RDWR result)\n");
    DIR *dev = opendir("/dev");
    if (!dev) {
        fprintf(out, "opendir /dev failed: errno %d\n", errno);
        return;
    }
    struct dirent *e;
    while ((e = readdir(dev)) != NULL) {
        if (strncmp(e->d_name, "ugen", 4) && strncmp(e->d_name, "usb", 3)) continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/%s", e->d_name);
        int fd = open(path, O_RDWR);
        fprintf(out, "%-16s %s (errno %d)", path, fd >= 0 ? "opens" : "refused", fd >= 0 ? 0 : errno);
#ifdef NETPROBE_USB
        if (fd >= 0 && !strncmp(e->d_name, "ugen", 4)) {
            struct usb_device_descriptor dd;
            if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0) {
                fprintf(out, " device %04x:%04x class %d", UGETW(dd.idVendor), UGETW(dd.idProduct), dd.bDeviceClass);
                /* each interface: class/subclass/protocol and its endpoints */
                uint8_t desc[2048];
                struct usb_gen_descriptor ugd;
                memset(&ugd, 0, sizeof(ugd));
                ugd.ugd_data = desc;
                ugd.ugd_maxlen = sizeof(desc);
                ugd.ugd_config_index = USB_UNCONFIG_INDEX;
                if (ioctl(fd, USB_GET_FULL_DESC, &ugd) == 0) {
                    size_t len = ugd.ugd_actlen ? ugd.ugd_actlen : sizeof(desc);
                    for (size_t at = 0; at + 2 <= len && desc[at] >= 2; at += desc[at]) {
                        if (desc[at + 1] == UDESC_INTERFACE && at + 8 <= len)
                            fprintf(out, "\n    interface %d alt %d: class %d/%d/%d, %d endpoints", desc[at + 2],
                                    desc[at + 3], desc[at + 5], desc[at + 6], desc[at + 7], desc[at + 4]);
                        else if (desc[at + 1] == UDESC_ENDPOINT && at + 4 <= len)
                            fprintf(out, " ep%02x/%d", desc[at + 2], desc[at + 3] & 3);
                    }
                } else {
                    fprintf(out, " (full descriptor errno %d)", errno);
                }
            } else {
                fprintf(out, " no descriptor (errno %d)", errno);
            }
        }
#endif
        fputc('\n', out);
        if (fd >= 0) close(fd);
    }
    closedir(dev);
    DIR *usbdir = opendir("/dev/usb");
    if (usbdir) {
        while ((e = readdir(usbdir)) != NULL)
            if (e->d_name[0] != '.') fprintf(out, "/dev/usb/%s\n", e->d_name);
        closedir(usbdir);
    }
    fflush(out);
}

/* Each wlan interface's network and channel: which band each one is on. */
static void wifi(void) {
#ifdef NETPROBE_WIFI
    struct ifaddrs *all = NULL;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0 || getifaddrs(&all) != 0) {
        if (s >= 0) close(s);
        return;
    }
    fprintf(out, "== Wi-Fi interfaces\n");
    for (struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK || strncmp(i->ifa_name, "wlan", 4)) continue;
        struct ieee80211req req;
        char ssid[IEEE80211_NWID_LEN + 1] = "";
        struct ieee80211_channel chan;
        uint8_t bssid[6] = {0};
        memset(&chan, 0, sizeof(chan));

        memset(&req, 0, sizeof(req));
        strncpy(req.i_name, i->ifa_name, IFNAMSIZ - 1);
        req.i_type = IEEE80211_IOC_SSID;
        req.i_data = ssid;
        req.i_len = IEEE80211_NWID_LEN;
        int ok_ssid = ioctl(s, SIOCG80211, &req) == 0;
        if (ok_ssid && req.i_len >= 0 && req.i_len <= IEEE80211_NWID_LEN) ssid[req.i_len] = 0;

        memset(&req, 0, sizeof(req));
        strncpy(req.i_name, i->ifa_name, IFNAMSIZ - 1);
        req.i_type = IEEE80211_IOC_CURCHAN;
        req.i_data = &chan;
        req.i_len = sizeof(chan);
        int ok_chan = ioctl(s, SIOCG80211, &req) == 0;

        memset(&req, 0, sizeof(req));
        strncpy(req.i_name, i->ifa_name, IFNAMSIZ - 1);
        req.i_type = IEEE80211_IOC_BSSID;
        req.i_data = bssid;
        req.i_len = sizeof(bssid);
        int ok_bssid = ioctl(s, SIOCG80211, &req) == 0;

        fprintf(out, "%-10s network \"%s\"%s", i->ifa_name, ssid, ok_ssid ? "" : " (unknown)");
        if (ok_chan)
            fprintf(out, ", channel %u at %u MHz (%s)", chan.ic_ieee, chan.ic_freq,
                    chan.ic_freq >= 5925 ? "6 GHz" : chan.ic_freq >= 4900 ? "5 GHz" :
                    chan.ic_freq ? "2.4 GHz" : "no channel");
        else
            fprintf(out, ", channel unknown (errno %d)", errno);
        if (ok_bssid)
            fprintf(out, ", access point %02x:%02x:%02x:%02x:%02x:%02x",
                    bssid[0], bssid[1], bssid[2], bssid[3], bssid[4], bssid[5]);
        fprintf(out, "\n");
        fflush(out);
    }
    freeifaddrs(all);
    close(s);
#endif
}

int main(void) {
    out = fopen(LOG_PATH, "w");
    if (!out) out = stdout;
    list("before");

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifaddrs *all = NULL;
    if (s >= 0 && getifaddrs(&all) == 0) {
        fprintf(out, "== bringing up idle interfaces with %s\n", PROBE_IP);
        if (address_taken(all, PROBE_IP))
            fprintf(out, "%s is already on an interface: left as it is\n", PROBE_IP);
        for (struct ifaddrs *i = all; i && !address_taken(all, PROBE_IP); i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK) continue;
            /* wired ones only: wlan1 is the console's second radio */
            if (strncmp(i->ifa_name, "lo", 2) == 0 || strncmp(i->ifa_name, "wlan", 4) == 0 ||
                has_ipv4(all, i->ifa_name)) continue;

            struct ifreq ifr;
            memset(&ifr, 0, sizeof(ifr));
            strncpy(ifr.ifr_name, i->ifa_name, IFNAMSIZ - 1);
            int up = -1, add = -1, up_err = 0, add_err = 0;
            if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
                ifr.ifr_flags |= IFF_UP;
                up = ioctl(s, SIOCSIFFLAGS, &ifr);
                up_err = errno;
            }
            struct ifaliasreq req;
            memset(&req, 0, sizeof(req));
            strncpy(req.ifra_name, i->ifa_name, IFNAMSIZ - 1);
            struct sockaddr_in *addr = (struct sockaddr_in *)&req.ifra_addr;
            struct sockaddr_in *mask = (struct sockaddr_in *)&req.ifra_mask;
            addr->sin_family = mask->sin_family = AF_INET;
            addr->sin_len = mask->sin_len = sizeof(struct sockaddr_in);
            inet_aton(PROBE_IP, &addr->sin_addr);
            inet_aton(PROBE_MASK, &mask->sin_addr);
            add = ioctl(s, SIOCAIFADDR, &req);
            add_err = errno;
            fprintf(out, "%-10s up: %s (errno %d), address: %s (errno %d)\n", i->ifa_name,
                    up == 0 ? "ok" : "failed", up ? up_err : 0, add == 0 ? "ok" : "failed", add ? add_err : 0);
            fflush(out);
            break;   /* one interface only: the first idle one */
        }
        freeifaddrs(all);
    }
    if (s >= 0) close(s);

    sleep(5);
    list("5 seconds later");
    wifi();
    usb_nodes();
    if (out != stdout) fclose(out);
    return 0;
}
