/* lane_park.h (receiver app 0.44)
 *
 * Parking the USB lanes. While the flag is set, every USB lane (RTL8157/8156/8159,
 * AX88179, USB bridge cable) lets go of its adapter: transfers stopped, the USB_FS
 * session ended, the ugen device closed, each by the lane's own thread through its
 * ordinary close path. A parked lane does not look for adapters either. When the
 * flag clears, the lanes open their adapters again as after a replug.
 *
 * Who sets it: src/bug2_suspend_exit.cpp, when the app is minimised or covered by
 * the system's menu (see there). Nothing else may set it.
 *
 * The symbols are weak definitions so that every build that includes a lane
 * (app, payload, the PC tests) links without a new source file; they are one
 * object each in the linked program.
 */
#ifndef LANE_PARK_H
#define LANE_PARK_H

#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

__attribute__((weak)) volatile int receiver_lanes_parked_flag;   /* 1: lanes & ports must yield */
__attribute__((weak)) volatile int receiver_lanes_open_count;    /* lanes that hold an adapter now */

static inline int lanes_parked(void) { return receiver_lanes_parked_flag; }
static inline void lane_holds_adapter(void) { __atomic_add_fetch(&receiver_lanes_open_count, 1, __ATOMIC_SEQ_CST); }
static inline void lane_let_go(void) { __atomic_sub_fetch(&receiver_lanes_open_count, 1, __ATOMIC_SEQ_CST); }

/* 0.56 harmony: Receiver App (PPSA99999) is dominant when in foreground; standalone ELF payload
 * parks while app-fg.txt is fresh (<= 3 s old) and automatically takes over when the App is
 * minimized (parked) or closed. */
#define APP_FG_HEARTBEAT "/data/prospero-sender/app-fg.txt"
#define APP_FG_HEARTBEAT_LEGACY "/data/prospero-win/app-fg.txt"

static inline void app_fg_touch(void) {
    FILE *f = fopen(APP_FG_HEARTBEAT, "w");
    if (f) {
        fprintf(f, "%d\n", (int)getpid());
        fclose(f);
    }
}

static inline void app_fg_clear(void) {
    unlink(APP_FG_HEARTBEAT);
}

static inline int app_fg_alive_path(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    time_t now = time(NULL);
    return (now - st.st_mtime) <= 3 && (st.st_mtime - now) <= 3;
}

static inline int app_fg_alive(void) {
    return app_fg_alive_path(APP_FG_HEARTBEAT) || app_fg_alive_path(APP_FG_HEARTBEAT_LEGACY);
}

#endif
