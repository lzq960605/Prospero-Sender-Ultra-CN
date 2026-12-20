/*
 * bug2_suspend_exit.cpp (v2 — addresses all 6 review-v1.md items)
 *
 * 0.44: LANE PARKING. 0.43's log on FW 11.40 showed the system's status flags do change when the app
 * is left (uiOverlaid=1 under the system's menu, then inBg=1 on the home screen) and that no event
 * arrives before a suspend. So the watch thread now acts on those flags: while the app is away and
 * idle, the USB lanes let go of their adapters (receiver/lane_park.h, src/park_policy.h), and take
 * them again when the app is back in front. The exit-on-event path below stays LOG-ONLY.
 * Drop-in fix for Bug 2 (receiver 0.41 -> 0.42)
 * "Kernel panic (A53MM_STATE_PROC_SUSPEND / MapperFromIo) when a big game launches"
 *
 * Review fixes incorporated:
 *   1. LOG-ONLY BY DEFAULT (SUSPEND_EXIT_ENABLED = 0) for the initial 0.42 small-game
 *      probe on 11.40: logs every sceSystemServiceReceiveEvent() eventType in hex and
 *      every sceSystemServiceGetStatus() flag change (fsync'd!) WITHOUT calling _exit().
 *      Only after the 11.40 test confirms the exact pre-suspend eventType should
 *      SUSPEND_EXIT_ENABLED be flipped to 1 with SUSPEND_EXIT_EVENT_TYPE set to that
 *      exact verified code.
 *   2. Never exits on isInBackgroundExecution (may simply be Home screen).
 *   3. Signal handler is strictly async-signal-safe: only sets g_pending_signal; the
 *      watch thread performs teardown.
 *   4. Race-free lane teardown: USB lane threads call receiver_usb_lane_enter() /
 *      receiver_usb_lane_leave(). Teardown waits for g_usb_lanes_active == 0 (up to 3s)
 *      BEFORE calling app_memory_release_all(). If any lane hasn't acknowledged exit,
 *      direct-memory unmap is skipped rather than unmapping out from under a live thread.
 *   5. Missing weak hooks (viz_stop, playgo_stream_abort, app_memory_release_all) are
 *      logged explicitly with WARN — never silently skipped.
 *   6. If the 11.40 test shows NO event arrives before "[Syscore App] Suspend App",
 *      this approach cannot preempt suspend and we switch to idle USB-link quiesce
 *      (shutting down USB DMA after N seconds of zero transfer activity).
 */

#include <atomic>
#include <cstdarg>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__FreeBSD__) && __has_include(<dev/usb/usb_ioctl.h>)
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>
#define HAVE_USB_FS_IOCTL 1
#endif

/* ---- 0.42 STEP 1: KEEP 0 FOR SMALL-GAME PROBE ON 11.40 ----
 * Once the small-game test logs the exact eventType right before
 * "[Syscore App] Suspend App", set SUSPEND_EXIT_ENABLED to 1 and
 * SUSPEND_EXIT_EVENT_TYPE to that verified hex value. */
#ifndef SUSPEND_EXIT_ENABLED
#define SUSPEND_EXIT_ENABLED 0
#endif

#ifndef SUSPEND_EXIT_EVENT_TYPE
#define SUSPEND_EXIT_EVENT_TYPE 0x00000000u /* replace with 11.40-verified code */
#endif

/* ---- Add this to src/app_memory.cpp (inside extern "C") ----
 *
 *   void app_memory_release_all(void)
 *   {
 *       Guard guard;
 *       for (size_t i = 0; i < blockCount; i++)
 *           unmapBlock(blocks[i]);
 *       blockCount = 0;
 *   }
 */

extern "C" {
#include "lane_park.h"        /* 0.44: receiver_lanes_parked_flag, receiver_lanes_open_count */
#include "park_policy.h"      /* 0.44: when the lanes are parked */
    void receiver_viz_counters(uint64_t *written, int *connections);   /* src/receiver_unit.c (app and payload) */
    int  playgo_stream_busy(void);                                     /* src/playgo_fill.c */

    volatile sig_atomic_t g_receiver_stopping = 0;

    __attribute__((weak)) void app_memory_release_all(void);
    __attribute__((weak)) void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now,
                                                uint64_t *peak, uint64_t *failed);
    __attribute__((weak)) int  playgo_stream_abort(void);
    __attribute__((weak)) void viz_stop(void);
    __attribute__((weak)) void receiver_app_log_line(const char *line); /* optional: route to say() + fsync */

    void receiver_exit_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

    int sceKernelUsleep(uint32_t microseconds);
}

static pthread_mutex_t g_trace_lock = PTHREAD_MUTEX_INITIALIZER;
extern "C" void receiver_exit_trace(const char *fmt, ...) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    char body[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    char line[640];
    int n = snprintf(line, sizeof(line), "[%lld.%03ld pid=%d] %s\n",
                     (long long)ts.tv_sec, (long)(ts.tv_nsec / 1000000L),
                     (int)getpid(), body);
    if (n <= 0) return;
    if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1;

    pthread_mutex_lock(&g_trace_lock);
    mkdir("/data/prospero-sender", 0777);
    int fd = open("/data/prospero-sender/exit-trace.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, line, (size_t)n);
        fsync(fd);
        close(fd);
    }
    pthread_mutex_unlock(&g_trace_lock);
}

namespace {

constexpr int kMaxUsbSlots = 16;
struct UsbSlot {
    int fd;
    int eps;
};

pthread_mutex_t g_usb_lock = PTHREAD_MUTEX_INITIALIZER;
UsbSlot g_usb_slots[kMaxUsbSlots];
int g_usb_count = 0;

std::atomic<int> g_usb_lanes_active{0};
std::atomic<int> g_exiting{0};
volatile sig_atomic_t g_pending_signal = 0; /* strictly async-signal-safe */

void log_suspend(const char *msg) {
    if (receiver_app_log_line) {
        receiver_app_log_line(msg);
    } else {
        fprintf(stderr, "[suspend] %s\n", msg);
        fflush(stderr);
    }
}

/* Strictly async-signal-safe signal handler (Review #5) */
void on_term_signal(int sig) {
    g_pending_signal = sig;
}

} // namespace

/* ---- USB lane lifecycle & ctrl_fd registry ----
 * Wire into usb_link.c / ax_link.c / rtl_link.c:
 *   - On lane thread entry:         receiver_usb_lane_enter();
 *   - After USB_FS_INIT succeeds:   receiver_register_usb_fd(ctrl_fd, n_eps);
 *   - In *_close():                 receiver_unregister_usb_fd(ctrl_fd);
 *   - In outer for(;;) loop:        if (g_receiver_stopping) break;
 *   - On lane thread exit (after *_close()): receiver_usb_lane_leave();
 */
extern "C" void receiver_usb_lane_enter(void) {
    g_usb_lanes_active.fetch_add(1, std::memory_order_acq_rel);
}

extern "C" void receiver_usb_lane_leave(void) {
    g_usb_lanes_active.fetch_sub(1, std::memory_order_acq_rel);
}

extern "C" void receiver_register_usb_fd(int ctrl_fd, int num_eps) {
    if (ctrl_fd < 0) return;
    pthread_mutex_lock(&g_usb_lock);
    for (int i = 0; i < g_usb_count; i++) {
        if (g_usb_slots[i].fd == ctrl_fd) {
            g_usb_slots[i].eps = num_eps;
            pthread_mutex_unlock(&g_usb_lock);
            return;
        }
    }
    if (g_usb_count < kMaxUsbSlots) {
        g_usb_slots[g_usb_count].fd = ctrl_fd;
        g_usb_slots[g_usb_count].eps = num_eps;
        g_usb_count++;
    }
    pthread_mutex_unlock(&g_usb_lock);
}

extern "C" void receiver_unregister_usb_fd(int ctrl_fd) {
    pthread_mutex_lock(&g_usb_lock);
    for (int i = 0; i < g_usb_count; i++) {
        if (g_usb_slots[i].fd == ctrl_fd) {
            g_usb_slots[i] = g_usb_slots[--g_usb_count];
            break;
        }
    }
    pthread_mutex_unlock(&g_usb_lock);
}

extern "C" void receiver_quiesce_usb_all(void) {
    UsbSlot copy[kMaxUsbSlots];
    int n = 0;
    pthread_mutex_lock(&g_usb_lock);
    n = g_usb_count;
    for (int i = 0; i < n; i++) copy[i] = g_usb_slots[i];
    g_usb_count = 0;
    pthread_mutex_unlock(&g_usb_lock);

    receiver_exit_trace("quiesce_usb_all: slots=%d open_lanes=%d active_lanes=%d",
                        n, (int)receiver_lanes_open_count,
                        g_usb_lanes_active.load(std::memory_order_acquire));

    for (int i = 0; i < n; i++) {
        int fd = copy[i].fd;
        if (fd < 0) continue;
#ifdef HAVE_USB_FS_IOCTL
        int eps = copy[i].eps > 0 ? copy[i].eps : 16;
        receiver_exit_trace("quiesce_usb_all: slot[%d] fd=%d eps=%d -> USB_FS_STOP", i, fd, eps);
        for (int ep = 0; ep < eps; ep++) {
            struct usb_fs_stop stop;
            memset(&stop, 0, sizeof(stop));
            stop.ep_index = (uint8_t)ep;
            (void)ioctl(fd, USB_FS_STOP, &stop);
        }
        receiver_exit_trace("quiesce_usb_all: slot[%d] fd=%d -> USB_FS_UNINIT", i, fd);
        struct usb_fs_uninit un;
        memset(&un, 0, sizeof(un));
        (void)ioctl(fd, USB_FS_UNINIT, &un);
#endif
        receiver_exit_trace("quiesce_usb_all: slot[%d] fd=%d -> close()", i, fd);
        close(fd);
        receiver_exit_trace("quiesce_usb_all: slot[%d] fd=%d CLOSED", i, fd);
    }
    receiver_exit_trace("quiesce_usb_all: DONE");
}

/* ---- Race-free quiesce & clean exit ---- */
extern "C" void receiver_quiesce_and_exit(const char *reason) {
    if (g_exiting.exchange(1) != 0) return;

    uint64_t direct_now = 0, mapped_now = 0, peak_now = 0, failed_now = 0;
    if (app_memory_stats) app_memory_stats(&direct_now, &mapped_now, &peak_now, &failed_now);
    uint64_t written = 0;
    int conns = 0;
    receiver_viz_counters(&written, &conns);
    receiver_exit_trace("EXIT STEP 0: reason='%s' parked=%d open_lanes=%d active_lanes=%d conns=%d written=%lluMB direct=%lluMB mapped=%lluMB peak=%lluMB",
                        reason ? reason : "system event",
                        (int)receiver_lanes_parked_flag,
                        (int)receiver_lanes_open_count,
                        g_usb_lanes_active.load(std::memory_order_acquire),
                        conns,
                        (unsigned long long)(written >> 20),
                        (unsigned long long)(direct_now >> 20),
                        (unsigned long long)(mapped_now >> 20),
                        (unsigned long long)(peak_now >> 20));

    char msg[256];
    snprintf(msg, sizeof(msg), "suspend: quiescing and exiting (%s)", reason ? reason : "system event");
    log_suspend(msg);

    /* 1. Tell all loops to stop and park USB lanes */
    g_receiver_stopping = 1;
    receiver_lanes_parked_flag = 1;
#ifndef RECEIVER_PAYLOAD
    app_fg_clear();
#endif
    receiver_exit_trace("EXIT STEP 1: stopping=1 parked=1 app_fg_cleared");

    /* 2. Drain/abort any active O_DIRECT stream */
    if (playgo_stream_abort) {
        receiver_exit_trace("EXIT STEP 2a: calling playgo_stream_abort()");
        (void)playgo_stream_abort();
        receiver_exit_trace("EXIT STEP 2b: playgo_stream_abort() returned");
        log_suspend("suspend: playgo stream drained/aborted");
    } else {
        receiver_exit_trace("EXIT STEP 2: playgo_stream_abort not linked");
        log_suspend("suspend: WARN hook 'playgo_stream_abort' not linked (skipped)");
    }

    /* 3. Stop all USB DMA transfers & close /dev/ugen* fds to wake blocked lane threads */
    receiver_exit_trace("EXIT STEP 3a: calling receiver_quiesce_usb_all()");
    receiver_quiesce_usb_all();
    receiver_exit_trace("EXIT STEP 3b: receiver_quiesce_usb_all() returned");
    log_suspend("suspend: USB_FS_STOP + USB_FS_UNINIT + close issued on active lanes");

    /* 4. Wait for every USB lane thread to acknowledge exit (up to 3s) before unmapping memory */
    int waited_ms = 0;
    while ((g_usb_lanes_active.load(std::memory_order_acquire) > 0 ||
            __atomic_load_n(&receiver_lanes_open_count, __ATOMIC_SEQ_CST) > 0) && waited_ms < 3000) {
        sceKernelUsleep(20000); /* 20 ms */
        waited_ms += 20;
    }
    int still_active = g_usb_lanes_active.load(std::memory_order_acquire);
    int still_open = __atomic_load_n(&receiver_lanes_open_count, __ATOMIC_SEQ_CST);
    receiver_exit_trace("EXIT STEP 4: lane wait done waited=%dms still_active=%d open_lanes=%d",
                        waited_ms, still_active, (int)receiver_lanes_open_count);
    if (still_active > 0 || still_open > 0) {
        snprintf(msg, sizeof(msg),
                 "suspend: WARN %d active and %d open USB lane(s) after %d ms — skipping direct-memory unmap",
                 still_active, still_open, waited_ms);
        log_suspend(msg);
    } else {
        snprintf(msg, sizeof(msg), "suspend: all USB lanes acknowledged exit in %d ms", waited_ms);
        log_suspend(msg);
    }

    /* 5. Stop VideoOut flips */
    if (viz_stop) {
        receiver_exit_trace("EXIT STEP 5a: calling viz_stop()");
        viz_stop();
        receiver_exit_trace("EXIT STEP 5b: viz_stop() returned");
        log_suspend("suspend: viz stopped");
    } else {
        receiver_exit_trace("EXIT STEP 5: viz_stop not linked");
        log_suspend("suspend: WARN hook 'viz_stop' not linked (skipped)");
    }

    /* 6. Release direct memory pool ONLY if all USB lanes exited cleanly */
    if (still_active == 0 && still_open == 0) {
        if (app_memory_release_all) {
            receiver_exit_trace("EXIT STEP 6a: calling app_memory_release_all()");
            app_memory_release_all();
            receiver_exit_trace("EXIT STEP 6b: app_memory_release_all() returned");
            log_suspend("suspend: direct memory pool released");
        } else {
            receiver_exit_trace("EXIT STEP 6: app_memory_release_all not linked");
            log_suspend("suspend: WARN hook 'app_memory_release_all' not linked (skipped)");
        }
    } else {
        receiver_exit_trace("EXIT STEP 6: SKIPPED app_memory_release_all (still_active=%d open_lanes=%d)", still_active, still_open);
    }

    receiver_exit_trace("EXIT STEP 7: calling _exit(0)");
    log_suspend("suspend: clean _exit(0)");
    _exit(0);
}

/* ---- PS5 SystemService event & status watcher ---- */
namespace {

struct SceSystemServiceEvent {
    uint32_t eventType;
    uint8_t  data[128];
};

struct SceSystemServiceStatus {
    int32_t  eventNum;
    bool     isSystemUiOverlaid;
    bool     isInBackgroundExecution;
    bool     isCpuMode7CpuNormal;
    bool     isGameLiveStreamingOnAir;
    bool     isOutOfVrPlayArea;
    uint8_t  reserved[32];
};

using fn_receive_event_t = int (*)(SceSystemServiceEvent *event);
using fn_get_status_t    = int (*)(SceSystemServiceStatus *status);

/* 0.43: 0.42 declared these weak, and in the title a weak import is left at 0: its report said
 * "ReceiveEvent=missing, GetStatus=missing" on every start, so the watch logged nothing at all. The app
 * imports them like any other call now (libSceSystemService is loaded: HideSplashScreen comes from it);
 * the payload receiver, which may not have the library, keeps them weak. */
extern "C" {
#ifdef RECEIVER_PAYLOAD
    __attribute__((weak)) int sceSystemServiceReceiveEvent(SceSystemServiceEvent *event);
    __attribute__((weak)) int sceSystemServiceGetStatus(SceSystemServiceStatus *status);
#else
    int sceSystemServiceReceiveEvent(SceSystemServiceEvent *event);
    int sceSystemServiceGetStatus(SceSystemServiceStatus *status);
#endif
}

/* The first calls are made with a marker on the drive; a start that finds the marker knows the last
 * one died inside them, and leaves the system service alone (delete the file to try again). */
const char *const k_watch_marker = "/data/prospero-sender/suspend-watch.trying";

/* ---- 0.44: parking the USB lanes while the app is minimised ----
 * receiver.conf (/data/prospero-sender/receiver.conf):
 *   park = idle | always | never     (idle by default: see park_policy.h)
 *   park_on_overlay = 1 | 0          (1: the system's menu over the app counts as away too)
 *   park_idle_ms = N                 (2000) */
void park_read_conf(park_conf_t *c) {
    park_conf_default(c);
    FILE *f = fopen("/data/prospero-sender/receiver.conf", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char word[32];
        unsigned v;
        if (sscanf(line, " park = %31s", word) == 1) {
            if (!strcmp(word, "never")) c->mode = PARK_NEVER;
            else if (!strcmp(word, "always")) c->mode = PARK_ALWAYS;
            else if (!strcmp(word, "idle")) c->mode = PARK_IDLE;
        } else if (sscanf(line, " park_on_overlay = %u", &v) == 1) {
            c->on_overlay = v != 0;
        } else if (sscanf(line, " park_idle_ms = %u", &v) == 1) {
            c->idle_ms = v < 200 ? 200 : v > 600000 ? 600000 : v;
        }
    }
    fclose(f);
}

uint64_t park_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void *suspend_watch_thread(void *) {
    fn_receive_event_t p_recv = sceSystemServiceReceiveEvent;
    fn_get_status_t    p_stat = sceSystemServiceGetStatus;

    if (!p_recv) p_recv = reinterpret_cast<fn_receive_event_t>(dlsym(RTLD_DEFAULT, "sceSystemServiceReceiveEvent"));
    if (!p_stat) p_stat = reinterpret_cast<fn_get_status_t>(dlsym(RTLD_DEFAULT, "sceSystemServiceGetStatus"));

    char msg[192];
    snprintf(msg, sizeof(msg),
             "suspend watch: started (mode=%s, exit_ev=0x%08x, ReceiveEvent=%s, GetStatus=%s)",
             SUSPEND_EXIT_ENABLED ? "ARMED" : "LOG-ONLY",
             (unsigned)SUSPEND_EXIT_EVENT_TYPE,
             p_recv ? "ok" : "missing", p_stat ? "ok" : "missing");
    log_suspend(msg);

    if (p_recv || p_stat) {
        if (access(k_watch_marker, F_OK) == 0) {
            snprintf(msg, sizeof(msg), "suspend watch: the last start ended inside its first system service call: "
                     "not polled now (delete %s to try again)", k_watch_marker);
            log_suspend(msg);
            p_recv = nullptr;
            p_stat = nullptr;
        } else {
            int fd = open(k_watch_marker, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (fd >= 0) {
                fsync(fd);
                close(fd);
            }
            SceSystemServiceStatus first_status;
            SceSystemServiceEvent first_event;
            memset(&first_status, 0, sizeof(first_status));
            memset(&first_event, 0, sizeof(first_event));
            int rs = p_stat ? p_stat(&first_status) : 0;
            int re = p_recv && first_status.eventNum > 0 ? p_recv(&first_event) : 0;
            unlink(k_watch_marker);
            snprintf(msg, sizeof(msg), "suspend watch: first GetStatus 0x%08x (events %d), first ReceiveEvent 0x%08x (type 0x%08x)",
                     (unsigned)rs, (int)first_status.eventNum, (unsigned)re, (unsigned)first_event.eventType);
            log_suspend(msg);
        }
    }

    bool have_prev = false;
    bool prev_ui = false, prev_bg = false, prev_cpu = false;

    /* 0.44: lane parking */
    park_conf_t park_conf;
    park_state_t park_state;
    memset(&park_state, 0, sizeof(park_state));
    park_read_conf(&park_conf);
    uint64_t park_asked_ms = 0;      /* a park is waiting for the lanes to let go */
    snprintf(msg, sizeof(msg), "lane parking: %s%s, idle after %u ms%s",
             park_conf.mode == PARK_NEVER ? "off (receiver.conf park = never)" :
             park_conf.mode == PARK_ALWAYS ? "always when minimised (a transfer is cut)" :
             "when minimised and idle",
             park_conf.mode != PARK_NEVER && park_conf.on_overlay ? ", or under the system's menu" : "",
             park_conf.idle_ms, p_stat ? "" : "; NOT AVAILABLE: no system status to go by");
    log_suspend(msg);

    while (!g_receiver_stopping) {
        /* Safe signal handling on normal thread (Review #5):
         * Options -> Close sends SIGTERM. Always run full race-free quiesce (stop USB DMA,
         * wait for lane threads, stop VideoOut, unmap 10 GB direct memory, _exit(0)) instead
         * of swallowing SIGTERM and letting Syscore SIGKILL the process with live mappings. */
        int sig = g_pending_signal;
        if (sig != 0) {
            g_pending_signal = 0;
            snprintf(msg, sizeof(msg), "suspend watch: received signal %d", sig);
            log_suspend(msg);
            receiver_quiesce_and_exit(msg);
            return nullptr;
        }

        if (p_recv) {
            /* 0.43: no more events are asked for than GetStatus counts (at most 16 a pass): a ReceiveEvent
             * that answered 0 with nothing to give would have logged, and fsync'd, without end */
            int waiting = 16;
            if (p_stat) {
                SceSystemServiceStatus count;
                memset(&count, 0, sizeof(count));
                waiting = p_stat(&count) == 0 ? (count.eventNum < 16 ? count.eventNum : 16) : 0;
            }
            SceSystemServiceEvent ev;
            memset(&ev, 0, sizeof(ev));
            while (waiting-- > 0 && p_recv(&ev) == 0) {
                snprintf(msg, sizeof(msg), "suspend watch: SystemService eventType=0x%08x", ev.eventType);
                log_suspend(msg);

#if SUSPEND_EXIT_ENABLED
                if (SUSPEND_EXIT_EVENT_TYPE != 0u && ev.eventType == SUSPEND_EXIT_EVENT_TYPE) {
                    snprintf(msg, sizeof(msg), "verified SystemService event 0x%08x", ev.eventType);
                    receiver_quiesce_and_exit(msg);
                    return nullptr;
                }
#endif
                memset(&ev, 0, sizeof(ev));
            }
        }

        /* Log status transitions ONLY — never auto-exit on isInBackgroundExecution (Review #3) */
        if (p_stat) {
            SceSystemServiceStatus st;
            memset(&st, 0, sizeof(st));
            if (p_stat(&st) == 0) {
                if (!have_prev ||
                    st.isSystemUiOverlaid != prev_ui ||
                    st.isInBackgroundExecution != prev_bg ||
                    st.isCpuMode7CpuNormal != prev_cpu) {
                    have_prev = true;
                    prev_ui  = st.isSystemUiOverlaid;
                    prev_bg  = st.isInBackgroundExecution;
                    prev_cpu = st.isCpuMode7CpuNormal;
                    snprintf(msg, sizeof(msg),
                             "suspend watch: status uiOverlaid=%d inBg=%d cpu7Normal=%d eventNum=%d",
                             (int)prev_ui, (int)prev_bg, (int)prev_cpu, (int)st.eventNum);
                    log_suspend(msg);
                    receiver_exit_trace("STATUS: uiOverlaid=%d inBg=%d cpu7Normal=%d eventNum=%d",
                                        (int)prev_ui, (int)prev_bg, (int)prev_cpu, (int)st.eventNum);
                }

                /* 0.44: park or unpark the USB lanes by where the app is and whether data moves */
                uint64_t written = 0;
                int conns = 0;
                receiver_viz_counters(&written, &conns);
                int busy = playgo_stream_busy();
                uint64_t now = park_now_ms();
                int ev = park_step(&park_state, &park_conf, now, st.isSystemUiOverlaid, st.isInBackgroundExecution,
                                   written, busy);
                if (ev == PARK_EV_PARKED) {
                    uint64_t dnow = 0, mnow = 0, pnow = 0, fnow = 0;
                    if (app_memory_stats) app_memory_stats(&dnow, &mnow, &pnow, &fnow);
                    receiver_exit_trace("PARK: triggered (inBg=%d uiOverlaid=%d open_lanes=%d active_lanes=%d conns=%d written=%lluMB direct=%lluMB mapped=%lluMB)",
                                        (int)st.isInBackgroundExecution, (int)st.isSystemUiOverlaid,
                                        (int)receiver_lanes_open_count,
                                        g_usb_lanes_active.load(std::memory_order_acquire),
                                        conns, (unsigned long long)(written >> 20),
                                        (unsigned long long)(dnow >> 20),
                                        (unsigned long long)(mnow >> 20));
                    receiver_lanes_parked_flag = 1;
#ifndef RECEIVER_PAYLOAD
                    app_fg_clear();   /* 0.56 harmony: let background ELF payload take over while minimized */
#endif
                    park_asked_ms = now;
                    snprintf(msg, sizeof(msg), "lane parking: PARKED (%s; %d lanes held an adapter)",
                             st.isInBackgroundExecution ? "the app is in the background" : "the system's menu is over the app",
                             (int)receiver_lanes_open_count);
                    log_suspend(msg);
                } else if (ev == PARK_EV_UNPARKED) {
                    receiver_exit_trace("UNPARK: triggered (open_lanes=%d active_lanes=%d)",
                                        (int)receiver_lanes_open_count,
                                        g_usb_lanes_active.load(std::memory_order_acquire));
#ifndef RECEIVER_PAYLOAD
                    app_fg_touch();   /* 0.56 harmony: tell background ELF payload to park before we reclaim */
                    sceKernelUsleep(600000);
#endif
                    receiver_lanes_parked_flag = 0;
                    park_asked_ms = 0;
                    log_suspend("lane parking: UNPARKED (the app is in front again; the lanes open their adapters)");
                } else if (ev == PARK_EV_HELD) {
                    snprintf(msg, sizeof(msg), "lane parking: the app left the front during a transfer%s: the lanes stay up "
                             "until it has been idle for %u ms (receiver.conf park = always would cut it)",
                             busy ? " (a stream install is open)" : "", park_conf.idle_ms);
                    log_suspend(msg);
                }
            }
        }
        /* 0.44: how long the lanes took to let go */
        if (park_asked_ms) {
            uint64_t took = park_now_ms() - park_asked_ms;
            int still = (int)receiver_lanes_open_count;
            if (still <= 0) {
                snprintf(msg, sizeof(msg), "lane parking: every lane had let go of USB %llu ms after the park",
                         (unsigned long long)took);
                log_suspend(msg);
                receiver_exit_trace("PARK: all USB lanes released in %llu ms", (unsigned long long)took);
                park_asked_ms = 0;
            } else if (took > 3000) {
                snprintf(msg, sizeof(msg), "lane parking: WARN %d lane(s) still hold an adapter 3 s after the park", still);
                log_suspend(msg);
                receiver_exit_trace("PARK: WARN %d lane(s) still hold USB after 3000 ms", still);
                park_asked_ms = 0;
            }
        }

#ifndef RECEIVER_PAYLOAD
        /* 0.56 harmony: refresh app-fg.txt every ~500 ms while the App is dominant (unparked) */
        static uint64_t last_fg_ms = 0;
        if (!receiver_lanes_parked_flag) {
            uint64_t tnow = park_now_ms();
            if (tnow - last_fg_ms >= 500) {
                app_fg_touch();
                last_fg_ms = tnow;
            }
        }
#endif
        sceKernelUsleep(20000); /* 20 ms (0.44; was 50) */
    }
#ifndef RECEIVER_PAYLOAD
    app_fg_clear();
#endif
    return nullptr;
}

} // namespace

extern "C" void suspend_watch_start(void) {
    receiver_exit_trace("=== SESSION START (Prospero Receiver App 0.57 diag) ===");
    signal(SIGTERM, on_term_signal);
    signal(SIGHUP,  on_term_signal);
    signal(SIGUSR1, on_term_signal);
#ifndef RECEIVER_PAYLOAD
    /* 0.56 harmony: announce App dominance immediately so any running ELF payload parks before bind() */
    app_fg_touch();
    sceKernelUsleep(600000);
#endif

    pthread_t th;
    if (pthread_create(&th, nullptr, suspend_watch_thread, nullptr) == 0)
        pthread_detach(th);
}
