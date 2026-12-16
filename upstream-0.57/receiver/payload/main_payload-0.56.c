/*
 * main_payload.c — Entry point for the standalone receiver payload.
 * Replaces main.cpp / elevation.cpp / viz_ps5.cpp / app_memory.cpp / audio_stems.c.
 * The receiver_unit.c, playgo_fill.c, etc. are compiled alongside this.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <stdint.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <sys/thr.h>
#include <ps5/kernel.h>
#include "lane_park.h"

static void set_elf_identity(const char *name) {
    int (*set_pname)(const char *) = (int (*)(const char *))dlsym(RTLD_DEFAULT, "sceKernelSetProcessName");
    if (set_pname) set_pname(name);
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ARGS, (int)getpid() };
    sysctl(mib, 4, NULL, NULL, name, strlen(name) + 1);
    thr_set_name(-1, name);
}

#define REPORT_PATH "/data/prospero-sender/receiver-payload-report.txt"

/* ---- functions the receiver/playgo_fill link against ---- */
int app_direct_type = -1;

void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak, uint64_t *failed) {
    *direct_now = *mapped_now = *peak = *failed = 0;
}

void app_memory_release_all(void) {}

/* ---- viz stubs (receiver_viz_counters and receiver_viz_links are in receiver_unit.c) ---- */
void viz_start(void) {}
void viz_stop(void) {}
void viz_note_file(const char *path, uint64_t size) { (void)path; (void)size; }
void viz_note_written(const char *path, uint64_t total, uint64_t bytes) { (void)path; (void)total; (void)bytes; }

/* ---- logging ---- */
static int report_fd = -1;

void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void say(const char *format, ...) {
    char line[700];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);
    if (length < 0) return;
    if (length > (int)sizeof(line) - 2) length = (int)sizeof(line) - 2;
    line[length++] = '\n';
    if (report_fd >= 0) {
        if (write(report_fd, line, (size_t)length) == length) fsync(report_fd);
    }
}

void receiver_app_log_line(const char *line) { say("%s", line); }

/* ---- notification ---- */
static void notify(const char *msg) {
    int (*fn)(int, void *, size_t, int) = (int (*)(int, void *, size_t, int))
        dlsym(RTLD_DEFAULT, "sceKernelSendNotificationRequest");
    if (!fn) return;
    char buf[0xc30];
    memset(buf, 0, sizeof(buf));
    strncpy(buf + 0x2d, msg, 0x3ff);   /* 45-byte header (0x2d), matches NotificationRequest in main.cpp */
    fn(0, buf, sizeof(buf), 0);
}

#ifdef RECEIVER_DEBUG_CODES
void payload_debug_code(const char *msg) {
    say("DBG: %s", msg);
    char nbuf[160];
    snprintf(nbuf, sizeof(nbuf), "DBG %s", msg);
    notify(nbuf);
    usleep(350000);
}
#endif

/* ---- from other modules ---- */
extern int receiver_main(void);
extern void drive_bench_start(void);
extern void playgo_start(void);
extern void suspend_watch_start(void);
extern unsigned playgo_dstream_default_mb;      /* playgo_fill.c: how much of a pkg stream is held in memory */

/* ---- 0.57 Cross-FW Home-Screen SMU Mode-1 boost (auto-discovers NBIO, TestMessage-gated, auto-reverts to Mode 0) ---- */
static int smu_boosted = 0;
static int smu_probe_done = 0;
static uint64_t smu_nbio_va = 0;
static uint64_t smu_cpumode_va = 0;

static int smu_is_kptr(uint64_t p) {
    return (p >> 48) == 0xffffULL && p != 0xffffffffffffffffULL;
}

static uint32_t smu_kr32(uint64_t addr) {
    uint32_t v = 0;
    if (!smu_is_kptr(addr) || kernel_copyout((intptr_t)addr, &v, sizeof(v)) != 0) return 0xdeadbeefU;
    return v;
}

static void smu_kw32(uint64_t addr, uint32_t v) {
    if (smu_is_kptr(addr)) (void)kernel_copyin(&v, (intptr_t)addr, sizeof(v));
}

static uint32_t smu_smn_read(uint32_t reg) {
    smu_kw32(smu_nbio_va + 0x60ULL, reg);
    return smu_kr32(smu_nbio_va + 0x64ULL);
}

static void smu_smn_write(uint32_t reg, uint32_t val) {
    smu_kw32(smu_nbio_va + 0x60ULL, reg);
    smu_kw32(smu_nbio_va + 0x64ULL, val);
}

static int smu_send_msg(uint32_t msg_id, uint32_t param) {
    uint32_t r = 0;
    for (int i = 0; i < 500; i++) {
        r = smu_smn_read(0x3B10A68U);
        if (r != 0) break;
        usleep(100);
    }
    if (r == 0 || r == 0xdeadbeefU) return -1;
    smu_smn_write(0x3B10A68U, 0);
    smu_smn_write(0x3B10A48U, param);
    smu_smn_write(0x3B10A08U, msg_id);
    r = 0;
    for (int i = 0; i < 5000; i++) {
        r = smu_smn_read(0x3B10A68U);
        if (r != 0) break;
        usleep(100);
    }
    return r == 1U ? 0 : -1;
}

static uint64_t smu_find_nbio_va(uint32_t fw, uint64_t ktext, uint64_t kdata) {
    /* Fast path for verified firmwares */
    uint64_t known_off = 0;
    if (fw == 0x11400005U) known_off = 0x35C7028ULL;
    else if (fw == 0x13200006U) known_off = 0x35970C8ULL;

    if (known_off && smu_is_kptr(ktext)) {
        uint64_t nbio = 0;
        if (kernel_copyout((intptr_t)(ktext + known_off), &nbio, sizeof(nbio)) == 0 &&
            smu_is_kptr(nbio) && smu_kr32(nbio + 0x00ULL) == 0x13e01022U) {
            return nbio;
        }
    }

    /* Cross-FW read-only kdata scan for AMD NBIO ECAM root (0xffff....f0000000 -> VID/DID 0x13e01022) */
    if (!smu_is_kptr(kdata)) return 0;
    const size_t CHUNK = 65536;
    const size_t MAX_SCAN = 64u * 1024u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(CHUNK);
    if (!buf) return 0;

    uint64_t found = 0;
    for (size_t off = 0; off < MAX_SCAN && !found; off += CHUNK) {
        if (kernel_copyout((intptr_t)(kdata + off), buf, CHUNK) != 0) break;
        const uint64_t *q = (const uint64_t *)buf;
        for (size_t i = 0; i < CHUNK / 8; i++) {
            uint64_t p = q[i];
            if ((p >> 48) == 0xffffULL && (p & 0xFFFFFFFFULL) == 0xf0000000ULL) {
                uint32_t vid = smu_kr32(p + 0x00ULL);
                if (vid == 0x13e01022U) {
                    found = p;
                    break;
                }
            }
        }
    }
    free(buf);
    return found;
}

static void smu_init_once(void) {
    if (smu_probe_done) return;
    smu_probe_done = 1;
    uint32_t fw = kernel_get_fw_version();
    uint64_t ktext = (uint64_t)KERNEL_ADDRESS_TEXT_BASE;
    uint64_t kdata = (uint64_t)KERNEL_ADDRESS_DATA_BASE;
    if (!smu_is_kptr(ktext) && smu_is_kptr(kdata) && fw == 0x11400005U) ktext = kdata - 0xD30000ULL;

    uint64_t nbio = smu_find_nbio_va(fw, ktext, kdata);
    if (!nbio) {
        say("smu boost: NBIO not found on fw=0x%08x (boost disabled)", fw);
        return;
    }

    /* Verify SMU mailbox responds cleanly to read-only QueryGfxclk(0x0F) before arming */
    smu_nbio_va = nbio;
    uint32_t orig_idx = smu_kr32(smu_nbio_va + 0x60ULL);
    uint32_t pre_resp = smu_smn_read(0x3B10A68U);
    int test_ok = (pre_resp != 0 && pre_resp != 0xdeadbeefU && smu_send_msg(0x0FU, 0U) == 0);
    uint32_t gfxclk = test_ok ? smu_smn_read(0x3B10A48U) : 0;
    smu_kw32(smu_nbio_va + 0x60ULL, orig_idx);
    if (!test_ok) {
        say("smu boost: mailbox QueryGfxclk failed on fw=0x%08x (pre=0x%x, boost disabled)", fw, pre_resp);
        smu_nbio_va = 0;
        return;
    }

    if (fw == 0x11400005U && smu_is_kptr(ktext)) smu_cpumode_va = ktext + 0x2256374ULL;
    say("smu boost: armed for fw=0x%08x (NBIO=0x%016llx, QueryGfxclk=%u MHz)",
        fw, (unsigned long long)smu_nbio_va, gfxclk);
}

static int smu_game_running(void) {
    int cur_app = 0;
    size_t slen = sizeof(cur_app);
    if (sysctlbyname("kern.cpumode.current_app", &cur_app, &slen, NULL, 0) == 0)
        return cur_app != 0;
    if (smu_cpumode_va) return smu_kr32(smu_cpumode_va) != 0;
    return 0;
}

void payload_smu_boost(int on) {
    smu_init_once();
    if (!smu_nbio_va) return;
    int game_active = smu_game_running();
    if (on) {
        if (smu_boosted || game_active) return;   /* only boost on Home Screen (no game running) */
        uint32_t orig_idx = smu_kr32(smu_nbio_va + 0x60ULL);
        smu_send_msg(0x13U, 0U);   /* RequestCorePstate(0) */
        smu_send_msg(0x12U, 0U);   /* RequestDfPstate(0) */
        int mode = 0;
        if (smu_send_msg(0x08U, 2U) == 0) mode = 2;       /* Mode 2: High CPU Frequency */
        else if (smu_send_msg(0x08U, 1U) == 0) mode = 1;  /* Mode 1: Standard Game Clocks */
        if (mode > 0) {
            smu_boosted = 1;
            say("smu boost: ON (Mode %d Game Clocks for Home Screen send)", mode);
        }
        smu_kw32(smu_nbio_va + 0x60ULL, orig_idx);
    } else {
        if (!smu_boosted) return;
        smu_boosted = 0;
        if (game_active) return;   /* a game launched mid-send: leave Mode 1 alone */
        uint32_t orig_idx = smu_kr32(smu_nbio_va + 0x60ULL);
        smu_send_msg(0x08U, 0U);   /* RequestModeSwitch(0) — revert to idle */
        smu_kw32(smu_nbio_va + 0x60ULL, orig_idx);
        say("smu boost: OFF (reverted to Mode 0 idle)");
    }
}

extern volatile uint64_t receiver_data_chunks;
extern void receiver_set_game_friendly_cpus(int game_running);

/* ---- 0.56 harmony: yield to Receiver App (PPSA99999) when in foreground, take over when minimized/closed ---- */
static void *harmony_watch_thread(void *arg) {
    (void)arg;
    uint64_t last_chunks = __atomic_load_n(&receiver_data_chunks, __ATOMIC_RELAXED);
    int idle_ticks = 0;
    int last_game = -1;
    for (;;) {
        int app_up = app_fg_alive();
        if (app_up && !receiver_lanes_parked_flag) {
            receiver_lanes_parked_flag = 1;
            say("harmony: Receiver App is in foreground — parking payload (yielding ports & USB)");
        } else if (!app_up && receiver_lanes_parked_flag) {
            receiver_lanes_parked_flag = 0;
            say("harmony: Receiver App minimized or closed — payload taking over");
        }
        /* 0.57: conditional CPU affinity — 0xea00 (5 OS CPUs) while a game runs, 0xffff (16 CPUs) on Home Screen */
        int game_now = smu_game_running();
        if (game_now != last_game) {
            last_game = game_now;
            receiver_set_game_friendly_cpus(game_now);
            say("cpu affinity: %s (mask %s)",
                game_now ? "game running — yielding game cores" : "Home Screen — full 16 CPUs",
                game_now ? "0xea00" : "0xffff");
            if (game_now && smu_boosted) smu_boosted = 0;   /* game owns clocks now */
        }
        /* 0.57: boost Home-Screen SMU clocks on ANY incoming file/bundle traffic (PKGs & folder sends) */
        uint64_t cur_chunks = __atomic_load_n(&receiver_data_chunks, __ATOMIC_RELAXED);
        if (cur_chunks != last_chunks) {
            last_chunks = cur_chunks;
            idle_ticks = 0;
            if (!app_up && !game_now && !smu_boosted) payload_smu_boost(1);
        } else if (smu_boosted && ++idle_ticks >= 150) {
            payload_smu_boost(0);   /* 15 s idle -> revert to Mode 0 (never drop mid-send during an M.2 flush) */
        }
        usleep(100000);
    }
    return NULL;
}

int main(void) {
#if defined(RECEIVER_DEBUG_CODES)
    set_elf_identity("prospero-recv-dbg");
#elif defined(RECEIVER_KEEP_CPUS)
    set_elf_identity("prospero-recv-cpu");
#else
    set_elf_identity("prospero-receiver");
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/data/prospero-sender", 0777);
    report_fd = open(REPORT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);

    say("Prospero Receiver Payload 0.57");
    say("rights: uid %d gid %d pid %d", getuid(), getgid(), getpid());
#ifdef RECEIVER_DEBUG_CODES
    {
        char d1[128];
        snprintf(d1, sizeof(d1), "D1: main uid=%d pid=%d", getuid(), getpid());
        payload_debug_code(d1);
    }
#else
    notify("Receiver Payload 0.57 starting");
#endif

    /* a payload has ~600 MB of heap (not the app's 12 GB direct memory): 192 MB keeps gather = 0
     * (no 2x40 MB gather buffers, no heap thrashing) and leaves ample headroom for lanes + CRC. */
    playgo_dstream_default_mb = 192;

    if (app_fg_alive()) {
        receiver_lanes_parked_flag = 1;
        say("harmony: Receiver App already in foreground — starting parked");
    }
#ifdef RECEIVER_DEBUG_CODES
    payload_debug_code(receiver_lanes_parked_flag ? "D2: parked (app fg)" : "D2: active (no app fg)");
#endif
    pthread_t htid;
    if (pthread_create(&htid, NULL, harmony_watch_thread, NULL) == 0) pthread_detach(htid);

    suspend_watch_start();
    drive_bench_start();
    playgo_start();
    smu_init_once();
#ifdef RECEIVER_DEBUG_CODES
    payload_debug_code("D3: helpers started");
#endif

    say("starting receiver");
    int code = receiver_main();
    say("receiver returned %d", code);
    char bye[64];
    snprintf(bye, sizeof(bye), "Receiver Payload: stopped (%d)", code);
    notify(bye);

    if (report_fd >= 0) close(report_fd);
    return code;
}
