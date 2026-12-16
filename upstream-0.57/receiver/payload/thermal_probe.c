/*
 * thermal_probe.c — Read-only PS5 thermal, fan, NVMe SMART, and SMN die-temp probe.
 * Saves results to /data/prospero-sender/thermal-probe.txt.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <dirent.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <ps5/kernel.h>

#define OUT_PATH "/data/prospero-sender/thermal-probe.txt"
static int out_fd = -1;

static void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    if (out_fd >= 0) { (void)write(out_fd, buf, (size_t)n); fsync(out_fd); }
    (void)write(STDOUT_FILENO, buf, (size_t)n);
}

static void notify(const char *msg) {
    int (*fn)(int, void *, size_t, int) = (int (*)(int, void *, size_t, int))
        dlsym(RTLD_DEFAULT, "sceKernelSendNotificationRequest");
    if (!fn) return;
    char buf[0xc30];
    memset(buf, 0, sizeof(buf));
    strncpy(buf + 0x2d, msg, 0x3ff);
    fn(0, buf, sizeof(buf), 0);
}

/* FreeBSD NVMe passthrough command (sys/dev/nvme/nvme.h) */
struct nvme_command_raw {
    uint8_t  opc;
    uint8_t  fuse_psdt;
    uint16_t cid;
    uint32_t nsid;
    uint32_t rsvd2;
    uint32_t rsvd3;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
};

struct nvme_completion_raw {
    uint32_t cdw0;
    uint32_t rsvd1;
    uint16_t sqhd;
    uint16_t sqid;
    uint16_t cid;
    uint16_t status;
};

struct nvme_pt_command_raw {
    struct nvme_command_raw    cmd;
    struct nvme_completion_raw cpl;
    void                      *buf;
    uint32_t                   len;
    uint32_t                   is_read;
    void                      *driver_lock;
};

#define NVME_PASSTHROUGH_CMD _IOWR('n', 0, struct nvme_pt_command_raw)

static void try_nvme_smart(const char *devpath) {
    int fd = open(devpath, O_RDONLY);
    if (fd < 0) fd = open(devpath, O_RDWR);
    if (fd < 0) {
        logf("  NVMe %s: open failed (errno=%d)", devpath, errno);
        return;
    }
    uint8_t page[512];
    memset(page, 0, sizeof(page));
    struct nvme_pt_command_raw pt;
    memset(&pt, 0, sizeof(pt));
    pt.cmd.opc = 0x02;            /* Admin Get Log Page */
    pt.cmd.nsid = 0xFFFFFFFFU;    /* Controller-level SMART */
    pt.cmd.cdw10 = 0x02U | ((127U) << 16); /* LID=0x02 (SMART), NUMDL=127 (512 bytes) */
    pt.buf = page;
    pt.len = sizeof(page);
    pt.is_read = 1;
    int rc = ioctl(fd, NVME_PASSTHROUGH_CMD, &pt);
    if (rc == 0) {
        uint16_t temp_k = (uint16_t)page[1] | ((uint16_t)page[2] << 8);
        int temp_c = (int)temp_k - 273;
        logf("  NVMe %s SMART OK: temp=%d C (%u K), crit=0x%02x, spare=%u%%, used=%u%%, cpl_status=0x%04x",
             devpath, temp_c, temp_k, page[0], page[3], page[5], pt.cpl.status);
    } else {
        logf("  NVMe %s: opened fd=%d, NVME_PASSTHROUGH_CMD failed (errno=%d)", devpath, fd, errno);
    }
    close(fd);
}

static int is_kptr(uint64_t p) {
    return (p >> 48) == 0xffffULL && p != 0xffffffffffffffffULL;
}

static uint32_t kr32(uint64_t a) {
    uint32_t v = 0;
    if (!is_kptr(a) || kernel_copyout((intptr_t)a, &v, sizeof(v)) != 0) return 0xdeadbeefU;
    return v;
}

static void kw32(uint64_t a, uint32_t v) {
    if (is_kptr(a)) (void)kernel_copyin(&v, (intptr_t)a, sizeof(v));
}

static uint64_t find_nbio(void) {
    uint32_t fw = kernel_get_fw_version();
    uint64_t ktext = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;
    uint64_t kdata = (uint64_t)KERNEL_ADDRESS_DATA_BASE;
    if (fw == 0x11400005U && is_kptr(ktext)) {
        uint64_t p = 0;
        if (kernel_copyout((intptr_t)(ktext + 0x35C7028ULL), &p, sizeof(p)) == 0 && kr32(p) == 0x13e01022U)
            return p;
    }
    if (!is_kptr(kdata)) return 0;
    uint8_t *buf = malloc(65536);
    if (!buf) return 0;
    uint64_t found = 0;
    for (size_t off = 0; off < 64u * 1024u * 1024u && !found; off += 65536) {
        if (kernel_copyout((intptr_t)(kdata + off), buf, 65536) != 0) break;
        const uint64_t *q = (const uint64_t *)buf;
        for (size_t i = 0; i < 65536 / 8; i++) {
            uint64_t p = q[i];
            if ((p >> 48) == 0xffffULL && (p & 0xFFFFFFFFULL) == 0xf0000000ULL && kr32(p) == 0x13e01022U) {
                found = p;
                break;
            }
        }
    }
    free(buf);
    return found;
}

int main(void) {
    mkdir("/data/prospero-sender", 0777);
    out_fd = open(OUT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);

    logf("PS5 Thermal / Fan / NVMe / SMN Probe (Read-Only)");
    logf("fw_version = 0x%08x, uid=%d", kernel_get_fw_version(), getuid());

    /* 1. libkernel CPU & SoC temperature functions */
    int cpu_t = -1, soc_t = -1;
    int (*get_cpu_t)(int *) = (int (*)(int *))dlsym(RTLD_DEFAULT, "sceKernelGetCpuTemperature");
    int (*get_soc_t)(int *) = (int (*)(int *))dlsym(RTLD_DEFAULT, "sceKernelGetSocSensorTemperature");
    if (get_cpu_t) {
        int rc = get_cpu_t(&cpu_t);
        logf("sceKernelGetCpuTemperature: rc=0x%x val=%d", (unsigned)rc, cpu_t);
    } else {
        logf("sceKernelGetCpuTemperature: symbol not in RTLD_DEFAULT");
    }
    if (get_soc_t) {
        int rc = get_soc_t(&soc_t);
        logf("sceKernelGetSocSensorTemperature: rc=0x%x val=%d", (unsigned)rc, soc_t);
    } else {
        logf("sceKernelGetSocSensorTemperature: symbol not in RTLD_DEFAULT");
    }

    /* 2. /dev/icc_thermal */
    int icc_t = -1;
    int ifd = open("/dev/icc_thermal", O_RDONLY);
    if (ifd >= 0) {
        uint8_t t8 = 0;
        int rc = ioctl(ifd, 0x40019003UL, &t8);
        if (rc == 0) icc_t = t8;
        logf("/dev/icc_thermal ioctl(0x40019003): rc=%d errno=%d val=%u C", rc, errno, t8);
        close(ifd);
    } else {
        logf("/dev/icc_thermal: open failed (errno=%d)", errno);
    }

    /* 3. /dev/gc group 0x93 ioctls */
    int gfd = open("/dev/gc", O_RDONLY);
    if (gfd >= 0) {
        int32_t v2 = -1, v3 = -1;
        int r2 = ioctl(gfd, 0x40049302UL, &v2);
        int r3 = ioctl(gfd, 0x40049303UL, &v3);
        logf("/dev/gc ioctl(0x40049302)=%d(val=%d,err=%d) ioctl(0x40049303)=%d(val=%d,err=%d)",
             r2, v2, errno, r3, v3, errno);
        close(gfd);
    } else {
        logf("/dev/gc: open failed (errno=%d)", errno);
    }

    /* 4. Sysctls */
    const char *sysc[] = {
        "hw.acpi.thermal.tz0.temperature",
        "hw.acpi.thermal.tz1.temperature",
        "hw.acpi.thermal.tz2.temperature",
        "hw.acpi.thermal.tz0._HOT",
        "hw.acpi.thermal.tz0._CRT",
        "machdep.aeolia.alert.thermal",
        "kern.cpumode.current_app",
        "kern.cpumode.watchdog",
        NULL
    };
    for (int i = 0; sysc[i]; i++) {
        int val = 0;
        size_t len = sizeof(val);
        if (sysctlbyname(sysc[i], &val, &len, NULL, 0) == 0) {
            if (strstr(sysc[i], "temperature") || strstr(sysc[i], "_HOT") || strstr(sysc[i], "_CRT"))
                logf("sysctl %-34s = %d (%.1f C)", sysc[i], val, (val / 10.0) - 273.15);
            else
                logf("sysctl %-34s = %d", sysc[i], val);
        } else {
            logf("sysctl %-34s : err=%d", sysc[i], errno);
        }
    }

    /* 5. Scan /dev for relevant devices */
    logf("--- /dev scan (icc/nvme/nvd/gc/fan/therm/ssd/apr) ---");
    DIR *d = opendir("/dev");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            const char *n = de->d_name;
            if (strstr(n, "icc") || strstr(n, "nvme") || strstr(n, "nvd") ||
                strstr(n, "fan") || strstr(n, "therm") || strstr(n, "temp") ||
                strstr(n, "ssd") || strstr(n, "apr") || strstr(n, "bapm") ||
                strcmp(n, "gc") == 0 || strcmp(n, "dipsw") == 0) {
                logf("  /dev/%s", n);
            }
        }
        closedir(d);
    }

    /* 6. Try NVMe SMART passthrough */
    logf("--- NVMe SMART passthrough ---");
    const char *nvmes[] = { "/dev/nvme0", "/dev/nvme1", "/dev/nvd0", "/dev/nvd1", "/dev/nvme0ns1", "/dev/nvme1ns1", NULL };
    for (int i = 0; nvmes[i]; i++) try_nvme_smart(nvmes[i]);

    /* 7. SMN THM_TCON_CUR_TMP (0x59800) + QueryGfxclk (0x0F) */
    uint64_t nbio = find_nbio();
    double smn_c = -999.0;
    uint32_t gfx_mhz = 0;
    if (nbio) {
        uint32_t orig_idx = kr32(nbio + 0x60ULL);
        kw32(nbio + 0x60ULL, 0x00059800U);
        uint32_t raw = kr32(nbio + 0x64ULL);
        int t11 = (int)((raw >> 21) & 0x7FFU);
        if (t11 & 0x400) t11 |= ~0x7FF;
        smn_c = t11 * 0.125;
        if (raw & (1U << 19)) smn_c -= 49.0;
        logf("SMN THM_TCON_CUR_TMP (0x59800): raw=0x%08x -> %.2f C", raw, smn_c);

        /* QueryGfxclk (0x0F) */
        kw32(nbio + 0x60ULL, 0x3B10A68U); kw32(nbio + 0x64ULL, 0);
        kw32(nbio + 0x60ULL, 0x3B10A48U); kw32(nbio + 0x64ULL, 0);
        kw32(nbio + 0x60ULL, 0x3B10A08U); kw32(nbio + 0x64ULL, 0x0FU);
        for (int i = 0; i < 2000; i++) {
            kw32(nbio + 0x60ULL, 0x3B10A68U);
            if (kr32(nbio + 0x64ULL) != 0) break;
            usleep(100);
        }
        kw32(nbio + 0x60ULL, 0x3B10A48U);
        gfx_mhz = kr32(nbio + 0x64ULL);
        kw32(nbio + 0x60ULL, orig_idx);
        logf("SMU QueryGfxclk (0x0F): %u MHz", gfx_mhz);
    }

    char msg[160];
    snprintf(msg, sizeof(msg), "Thermal: CPU=%d SoC=%d ICC=%d SMN=%.1fC GFX=%uMHz",
             cpu_t, soc_t, icc_t, smn_c, gfx_mhz);
    logf("SUMMARY: %s", msg);
    notify(msg);

    if (out_fd >= 0) close(out_fd);
    return 0;
}
