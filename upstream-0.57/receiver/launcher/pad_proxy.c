/*
 * pad_proxy.c — Unsandboxed controller-state server for the receiver app.
 *
 * The PPSA99999 app sandbox blocks dlopen("libScePad.sprx"). This small daemon
 * runs OUTSIDE the sandbox (as an elfldr payload), loads the pad library, polls
 * the controller, and serves the latest state over a local UDP socket
 * (127.0.0.1:9045). The receiver app reads from that socket instead of calling
 * pad functions directly.
 *
 * Protocol (all little-endian):
 *   App → proxy:  4 bytes "PADQ" (query)
 *   Proxy → app:  PadProxyState struct (or nothing if no controller)
 *
 * Compile as a standalone PS5 ELF payload:
 *   $PS5_PAYLOAD_SDK/bin/prospero-clang -O2 -Wall -o pad-proxy-0.39.elf pad_proxy.c -lpthread
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ---- pad state structure sent over the wire ---- */

typedef struct {
    uint32_t magic;             /* 'PADS' = 0x53444150 */
    uint32_t buttons;           /* bitmask of pressed buttons */
    uint8_t  lx, ly, rx, ry;   /* stick axes 0-255, 128 = center */
    uint8_t  l2, r2;           /* analog triggers 0-255 */
    uint8_t  connected;        /* 1 = controller connected */
    uint8_t  _pad;
} PadProxyState;

/* ---- PS5 SDK function types ---- */

typedef int (*sceUserServiceInitialize_t)(const void *);
typedef int (*sceUserServiceGetInitialUser_t)(int32_t *);
typedef int (*sceUserServiceGetForegroundUser_t)(int32_t *);
typedef int (*sceUserServiceGetLoginUserIdList_t)(int32_t *);
typedef int (*scePadInit_t)(void);
typedef int (*scePadOpen_t)(int32_t userId, int32_t type, int32_t index, const void *param);
typedef int (*scePadReadState_t)(int32_t handle, void *data);
typedef int (*scePadGetHandle_t)(int32_t userId, int32_t type, int32_t index);

/* ---- logging: UDP to 127.0.0.1:9041 (probe print log) ---- */

static int log_sock = -1;
static struct sockaddr_in log_addr;

static void log_init(void)
{
    log_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (log_sock < 0) return;
    memset(&log_addr, 0, sizeof(log_addr));
    log_addr.sin_family = AF_INET;
    log_addr.sin_port = htons(9041);
    log_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
}

static void plog(const char *fmt, ...)
{
    if (log_sock < 0) return;
    char buf[300];
    int n = snprintf(buf, sizeof(buf), "@pad-proxy ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    sendto(log_sock, buf, n, 0, (struct sockaddr *)&log_addr, sizeof(log_addr));
}

/* ---- notification helper ---- */

typedef int (*notify_fn)(int, const void *, size_t, int);

static void ps5_notify(const char *msg)
{
    notify_fn fn = (notify_fn)dlsym(RTLD_DEFAULT, "sceKernelSendNotificationRequest");
    if (!fn) return;
    char buf[0xc30];
    memset(buf, 0, sizeof(buf));
    *(int *)buf = 0;
    strncpy(buf + 0x2c, msg, 0x3ff);
    fn(0, buf, sizeof(buf), 0);
}

/* ---- main ---- */

int main()
{
    log_init();
    plog("starting");

    /* 1. Load libScePad and libSceUserService (we're unsandboxed, so dlopen works) */
    void *pad_lib = dlopen("libScePad.sprx", RTLD_LAZY);
    void *usr_lib = dlopen("libSceUserService.sprx", RTLD_LAZY);

    plog("dlopen: pad=%p usr=%p", pad_lib, usr_lib);

    if (!pad_lib) {
        plog("FATAL: can't load libScePad.sprx: %s", dlerror());
        ps5_notify("pad-proxy: can't load libScePad.sprx");
        return 1;
    }

    scePadInit_t         fn_padInit     = (scePadInit_t)dlsym(pad_lib, "scePadInit");
    scePadOpen_t         fn_padOpen     = (scePadOpen_t)dlsym(pad_lib, "scePadOpen");
    scePadReadState_t    fn_padRead     = (scePadReadState_t)dlsym(pad_lib, "scePadReadState");
    scePadGetHandle_t    fn_padGetHandle = (scePadGetHandle_t)dlsym(pad_lib, "scePadGetHandle");

    sceUserServiceInitialize_t      fn_userInit = NULL;
    sceUserServiceGetInitialUser_t  fn_userInitial = NULL;
    sceUserServiceGetForegroundUser_t fn_userFG = NULL;
    sceUserServiceGetLoginUserIdList_t fn_userList = NULL;
    if (usr_lib) {
        fn_userInit    = (sceUserServiceInitialize_t)dlsym(usr_lib, "sceUserServiceInitialize");
        fn_userInitial = (sceUserServiceGetInitialUser_t)dlsym(usr_lib, "sceUserServiceGetInitialUser");
        fn_userFG      = (sceUserServiceGetForegroundUser_t)dlsym(usr_lib, "sceUserServiceGetForegroundUser");
        fn_userList    = (sceUserServiceGetLoginUserIdList_t)dlsym(usr_lib, "sceUserServiceGetLoginUserIdList");
    }

    if (!fn_padInit || !fn_padOpen || !fn_padRead) {
        plog("FATAL: pad functions not found (init=%p open=%p read=%p)", fn_padInit, fn_padOpen, fn_padRead);
        ps5_notify("pad-proxy: pad functions not found");
        return 1;
    }

    /* 2. Initialize pad + user service */
    int userInitRc = -1;
    if (fn_userInit) {
        int32_t prio = 700;
        userInitRc = fn_userInit(&prio);
    }
    int padInitRc = fn_padInit();
    plog("init: userService=0x%08x padInit=0x%08x", (unsigned)userInitRc, (unsigned)padInitRc);

    /* Get the user ID — try multiple approaches */
    int32_t userId = -1;
    if (fn_userInitial) {
        int rc = fn_userInitial(&userId);
        plog("getInitialUser: rc=0x%08x userId=0x%08x", (unsigned)rc, userId);
    }
    if (userId < 0 && fn_userFG) {
        int rc = fn_userFG(&userId);
        plog("getForegroundUser: rc=0x%08x userId=0x%08x", (unsigned)rc, userId);
    }
    if (userId < 0 && fn_userList) {
        int32_t users[4] = {-1, -1, -1, -1};
        int rc = fn_userList(users);
        plog("getLoginUserIdList: rc=0x%08x users=[%d,%d,%d,%d]", (unsigned)rc, users[0], users[1], users[2], users[3]);
        for (int i = 0; i < 4; i++)
            if (users[i] >= 0) { userId = users[i]; break; }
    }

    /* Open pad: type 0 = standard controller, index 0 */
    int padHandle = -1;
    if (userId >= 0) {
        padHandle = fn_padOpen(userId, 0, 0, NULL);
        plog("padOpen(user=%d, type=0): handle=%d (0x%08x)", userId, padHandle, (unsigned)padHandle);
    }
    /* Also try scePadGetHandle in case something already opened it */
    if (padHandle < 0 && fn_padGetHandle && userId >= 0) {
        padHandle = fn_padGetHandle(userId, 0, 0);
        plog("padGetHandle(user=%d, type=0): handle=%d (0x%08x)", userId, padHandle, (unsigned)padHandle);
    }
    /* Last resort: try type 1 */
    if (padHandle < 0 && userId >= 0) {
        padHandle = fn_padOpen(userId, 1, 0, NULL);
        plog("padOpen(user=%d, type=1): handle=%d (0x%08x)", userId, padHandle, (unsigned)padHandle);
    }

    /* 3. Set up UDP server on 127.0.0.1:9045 */
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        plog("FATAL: socket failed errno=%d", errno);
        ps5_notify("pad-proxy: socket failed");
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9045);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        plog("port 9045 in use — another proxy is running, exiting");
        close(sock);
        return 0;
    }

    /* Set receive timeout to 1 second so we can check for inactivity */
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    plog("ready on port 9045, padHandle=%d userId=%d", padHandle, userId);
    ps5_notify("Datapede controller ready");

    /* 4. Main loop: wait for queries, respond with pad state */
    time_t last_query = time(NULL);
    int logged_read = 0;
    char buf[16];

    for (;;) {
        struct sockaddr_in client;
        socklen_t client_len = sizeof(client);
        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&client, &client_len);

        if (n >= 4 && memcmp(buf, "PADQ", 4) == 0) {
            last_query = time(NULL);

            PadProxyState state;
            memset(&state, 0, sizeof(state));
            state.magic = 0x53444150; /* 'PADS' */

            /* Try to reopen if the handle was bad */
            if (padHandle < 0) {
                if (fn_userInitial) fn_userInitial(&userId);
                if (userId < 0 && fn_userFG) fn_userFG(&userId);
                if (userId >= 0) {
                    padHandle = fn_padOpen(userId, 0, 0, NULL);
                    if (padHandle < 0) padHandle = fn_padOpen(userId, 1, 0, NULL);
                    if (padHandle >= 0)
                        plog("reopened pad: handle=%d userId=%d", padHandle, userId);
                }
            }

            if (padHandle >= 0) {
                /* scePadReadState returns a structure; first 4 bytes = buttons,
                   then lx, ly, rx, ry, l2, r2 at offsets 4-9 */
                uint8_t padData[256];
                memset(padData, 0, sizeof(padData));
                int rc = fn_padRead(padHandle, padData);
                if (!logged_read) {
                    uint32_t btns;
                    memcpy(&btns, padData, 4);
                    plog("first padReadState: rc=0x%08x buttons=0x%08x sticks=%d,%d,%d,%d",
                         (unsigned)rc, btns, padData[4], padData[5], padData[6], padData[7]);
                    logged_read = 1;
                }
                if (rc == 0) {
                    uint32_t btns;
                    memcpy(&btns, padData, 4);
                    /* At rest, sticks read 128. If everything is 0 including sticks,
                       the controller probably isn't connected */
                    if (btns || padData[4] || padData[5] || padData[6] || padData[7]) {
                        state.connected = 1;
                        state.buttons = btns;
                        state.lx = padData[4];
                        state.ly = padData[5];
                        state.rx = padData[6];
                        state.ry = padData[7];
                        state.l2 = padData[8];
                        state.r2 = padData[9];
                    } else {
                        /* rc==0 but all zeroes — controller attached but idle;
                           report connected so the prompt shows */
                        state.connected = 1;
                        state.lx = 128;
                        state.ly = 128;
                        state.rx = 128;
                        state.ry = 128;
                    }
                }
            }

            sendto(sock, &state, sizeof(state), 0, (struct sockaddr *)&client, client_len);
        }

        /* Exit after 60 seconds of no queries */
        if (time(NULL) - last_query > 60) {
            plog("no queries for 60s, exiting");
            break;
        }
    }

    close(sock);
    return 0;
}
