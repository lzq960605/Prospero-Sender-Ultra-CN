/* ---- Receiver 77: Quantum Slipstream -------------------------------------
 * The PS5 writes its M.2 at one of three speeds (~480, ~780, ~1500 MB/s),
 * and a Sony install job is what switches it to the fast one (2026-10-30:
 * a pkg install, even to the internal drive, took the M.2 from 441 to 1350
 * MB/s; reading or writing the M.2 ourselves never did). So once a boot the
 * receiver asks Sony's installer to (re)install one tiny pkg of our own, the
 * "Quantum Slipstream Drive", and the sender then skips its drive check.
 *
 * The installer is only for that pkg: the file must be
 * /data/prospero-sender/slipstream/slipstream.pkg, at most
 * SLIP_PKG_MAX bytes, a pkg ("\x7fCNT") whose content id (offset 0x40) is
 * SLIP_CONTENT_ID. Anything else is refused, so it can't install games.
 *
 * The installer is loaded the way PKG Sender's pkg-receiver.elf does it
 * (public ps5-payload-dev route): libSceIpmi.sprx first, then
 * libSceAppInstUtil.sprx by dlopen; linking AppInstUtil, or loading it
 * without Ipmi, kills the payload at load (slip_test 1 and 2, 2026-10-30).
 * Receiver 77 did that in a child process; 78 does it in its own process
 * (see slip_thread below).
 *
 * Once a boot: the boot's start time (now - CLOCK_MONOTONIC) goes into
 * SLIP_BOOT after an accepted request; a receiver started again in the same
 * boot finds it there and asks nothing. Status: "slipstream: ..." in the
 * receiver's status answer, "slipstream: engaged" once a request was taken
 * this boot. */

#include <dlfcn.h>

#define SLIP_DIR_PS5     "/data/prospero-sender/slipstream"   /* MUX_SLIP_DIR in tests */
static char SLIP_DIR[200], SLIP_PKG[260], SLIP_PKG_URI[270], SLIP_BOOT[260];
#define SLIP_CONTENT_ID  "QS0000-QSSD00001_00-SLIPSTREAMDRIVE0"   /* make_pkg_project.py's CONTENT_ID */
#define SLIP_PKG_MAX     (32u << 20)

static char slip_state[160] = "slipstream: starting";
static int slip_asks;          /* receiver 79: requests made, in the status ("slipstream asks N") */
static pthread_mutex_t slip_lock = PTHREAD_MUTEX_INITIALIZER;

static void slip_set(const char *text) {
    pthread_mutex_lock(&slip_lock);
    snprintf(slip_state, sizeof(slip_state), "slipstream: %s", text);
    pthread_mutex_unlock(&slip_lock);
}

/* for status_answer */
__attribute__((unused)) static void slip_status(char *out, size_t size) {
    pthread_mutex_lock(&slip_lock);
    snprintf(out, size, "%s; slipstream asks %d", slip_state, slip_asks);
    pthread_mutex_unlock(&slip_lock);
}

static long slip_boot_epoch(void) {
    struct timespec up;
    clock_gettime(CLOCK_MONOTONIC, &up);
    return (long)time(NULL) - (long)up.tv_sec;
}

/* 1 when an accepted request was made earlier this boot */
static int slip_done_this_boot(void) {
    FILE *f = fopen(SLIP_BOOT, "r");
    if (!f) return 0;
    long then = 0;
    int got = fscanf(f, "%ld", &then);
    fclose(f);
    long diff = slip_boot_epoch() - then;
    return got == 1 && diff > -120 && diff < 120;   /* the clock may be set a little after boot */
}

/* 0 when path is our pkg; else what's wrong with it */
static const char *slip_check_pkg(const char *path) {
    struct stat st;
    if (stat(path, &st) < 0) return "not there";
    if (!S_ISREG(st.st_mode) || st.st_size < 0x100 || (uint64_t)st.st_size > SLIP_PKG_MAX) return "wrong size";
    int fd = open(path, O_RDONLY);
    if (fd < 0) return "can't be read";
    uint8_t head[0x80];
    ssize_t n = pread(fd, head, sizeof(head), 0);
    close(fd);
    if (n != (ssize_t)sizeof(head) || memcmp(head, "\x7f" "CNT", 4)) return "not a pkg";
    if (memcmp(head + 0x40, SLIP_CONTENT_ID, strlen(SLIP_CONTENT_ID))) return "not the Slipstream pkg";
    return NULL;
}

/* sceAppInstUtilInstallByPackage's arguments, as other PS5 pkg tools lay them out */
typedef struct {
    const char *uri, *ex_uri, *playgo_scenario_id, *content_id, *content_name, *icon_url;
    uint32_t slot, is_playgo_enabled;
} slip_meta_t;
typedef struct {
    char content_id[48];
    int type, platform;
} slip_info_t;
typedef struct {
    char languages[30][8];
    char scenario_ids[64][3];
    char content_ids[64][48];
    long unknown[810];
} slip_playgo_t;

/* Receiver 78: the installer is loaded in the receiver's own process, as
 * PKG Sender does. 77 loaded it in a child made by rfork, and there neither
 * library loads ("Ipmi missing", 2026-10-30 22:18: a payload's child can't
 * load Sony modules). The libraries are loaded in slip_start, before any
 * thread; a thread then waits for the pkg (as long as it takes: the sender
 * puts it there whenever the status says it's waiting) and asks once.
 *
 * Should Sony's code take the receiver down while loading or asking,
 * SLIP_TRYING (this boot's start time, written before and removed after)
 * keeps the next receiver of the same boot from trying again. */
typedef int (*slip_init_fn)(void);
typedef int (*slip_install_fn)(const slip_meta_t *, slip_info_t *, slip_playgo_t *);
static slip_init_fn slip_init;
static slip_install_fn slip_install;
static char SLIP_TRYING[260];

static void slip_mark(int on) {
    if (!on) {
        unlink(SLIP_TRYING);
        return;
    }
    FILE *f = fopen(SLIP_TRYING, "w");
    if (f) {
        fprintf(f, "%ld\n", slip_boot_epoch());
        fclose(f);
    }
}

static void slip_log(const char *text) {
    char log[300];
    slip_set(text);
    snprintf(log, sizeof(log), "slipstream: %s", text);
    lan_log(log, "", 0);
}

/* the pkg's identity: a new upload (the sender's .part + rename) changes it */
static int slip_pkg_id(char *out, size_t size) {
    struct stat st;
    if (stat(SLIP_PKG, &st) < 0) return -1;
    snprintf(out, size, "%llu %llu %lld %lld", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
             (long long)st.st_size, (long long)st.st_mtime);
    return 0;
}

static int slip_started;                 /* sceAppInstUtilInitialize answered 0 */
static pthread_mutex_t slip_call_lock = PTHREAD_MUTEX_INITIALIZER;   /* one installer call at a time */

/* Receiver 91 (Receiver App 0.15): MUX_SLIPSTREAM=games. The Quantum Slipstream pkg is never
 * installed (the app is a running game already), but Sony's installer is loaded the first time a
 * sender asks for a game install, so the app can install pkgs. Should loading it take the app down,
 * SLIP_TRYING keeps the next start of this boot from trying again (the status says so). */
static int slip_lazy;                    /* games only: load on the first install request */
static int slip_lazy_tried;              /* loaded or failed: not tried again */
static int slip_tried_this_boot(void);
static void slip_mark(int on);
static void slip_log(const char *text);
static void slip_load(void) {
    if (!slip_lazy || slip_lazy_tried) return;
    slip_lazy_tried = 1;
    if (slip_tried_this_boot()) {
        slip_log("off; games: not loading Sony's installer: the app ended while loading it earlier this boot "
                 "(restart the PS5 to try again)");
        return;
    }
    slip_log("off; games: loading Sony's installer");
    slip_mark(1);
    void *ipmi = dlopen("libSceIpmi.sprx", RTLD_LAZY);      /* first: AppInstUtil dies on load without it */
    if (!ipmi) ipmi = dlopen("/system/common/lib/libSceIpmi.sprx", RTLD_LAZY);
    void *app = dlopen("libSceAppInstUtil.sprx", RTLD_LAZY);
    if (!app) app = dlopen("/system/common/lib/libSceAppInstUtil.sprx", RTLD_LAZY);
    slip_init = app ? (slip_init_fn)dlsym(app, "sceAppInstUtilInitialize") : NULL;
    slip_install = app ? (slip_install_fn)dlsym(app, "sceAppInstUtilInstallByPackage") : NULL;
    slip_mark(0);
    char line[300];
    if (!slip_init || !slip_install)
        snprintf(line, sizeof(line), "off; games: the installer library isn't there (Ipmi %s, AppInstUtil %s)",
                 ipmi ? "loaded" : "missing", !app ? "missing" : "loaded, no install call");
    else
        snprintf(line, sizeof(line), "off; games: Sony's installer loaded");
    slip_log(line);
}

/* receiver 81 (pkg_stream.c): a pkg the receiver serves at uri, installed
 * as a game. ENOSYS when the installer isn't loaded; else 0 and *rc its answer. */
/* Receiver App 0.16 (src/playgo_fill.c): the install asked of the install helper payload, which the app
 * starts; a title can't load the installer itself (0.15). Weak: absent in the payload receiver. */
int playgo_helper_install(const char *uri, const char *name, int *rc) __attribute__((weak));

static int slip_install_uri(const char *uri, const char *name, int *rc) {
    if (slip_lazy && !slip_init && playgo_helper_install) {
        pthread_mutex_lock(&slip_call_lock);
        int error = playgo_helper_install(uri, name, rc);
        char line[300];
        if (error) snprintf(line, sizeof(line), "off; games: the install helper isn't there (playgo-report.txt says why)");
        else snprintf(line, sizeof(line), "off; games: installs through the install helper, last answer 0x%08x", (unsigned)*rc);
        slip_set(line);
        pthread_mutex_unlock(&slip_call_lock);
        return error;
    }
    pthread_mutex_lock(&slip_call_lock);
    if (!slip_init || !slip_install) slip_load();           /* receiver 91: games only, on the first request */
    if (!slip_init || !slip_install) {
        pthread_mutex_unlock(&slip_call_lock);
        return ENOSYS;
    }
    if (slip_lazy) slip_mark(1);                            /* the first Initialize and request are Sony's code too */
    *rc = slip_started ? 0 : slip_init();
    if (*rc == 0) slip_started = 1;
    if (*rc == 0) {
        static slip_meta_t meta;
        static slip_info_t info;
        static slip_playgo_t playgo;
        static char uri_copy[200], name_copy[200];
        memset(&meta, 0, sizeof(meta));
        memset(&info, 0, sizeof(info));
        memset(&playgo, 0, sizeof(playgo));
        snprintf(uri_copy, sizeof(uri_copy), "%s", uri);
        snprintf(name_copy, sizeof(name_copy), "%s", name);
        meta.uri = uri_copy;
        meta.ex_uri = meta.playgo_scenario_id = meta.content_id = meta.icon_url = "";
        meta.content_name = name_copy;
        *rc = slip_install(&meta, &info, &playgo);
    }
    if (slip_lazy) {
        slip_mark(0);
        char line[300];
        snprintf(line, sizeof(line), "off; games: Sony's installer loaded, last answer 0x%08x", (unsigned)*rc);
        slip_set(line);
    }
    pthread_mutex_unlock(&slip_call_lock);
    return 0;
}

/* One request: 0 taken, else the answer (status and log set either way). */
static int slip_ask(void) {
    char line[300];
    const char *bad = slip_check_pkg(SLIP_PKG);
    if (bad) {
        snprintf(line, sizeof(line), "not engaged: %s %s", SLIP_PKG, bad);
        slip_log(line);
        return -1;
    }
    pthread_mutex_lock(&slip_lock);
    slip_asks++;
    pthread_mutex_unlock(&slip_lock);
    slip_log("asking Sony's installer");
    slip_mark(1);
    pthread_mutex_lock(&slip_call_lock);
    int rc = slip_started ? 0 : slip_init();
    if (rc == 0) slip_started = 1;
    if (rc) {
        pthread_mutex_unlock(&slip_call_lock);
        slip_mark(0);
        snprintf(line, sizeof(line), "not engaged: installer start answered 0x%08x (is a pkg-signing helper loaded?)", (unsigned)rc);
        slip_log(line);
        return rc;
    }
    static slip_meta_t meta;
    static slip_info_t info;
    static slip_playgo_t playgo;
    memset(&info, 0, sizeof(info));
    memset(&playgo, 0, sizeof(playgo));
    meta.uri = SLIP_PKG_URI;
    meta.ex_uri = meta.playgo_scenario_id = meta.content_id = meta.icon_url = "";
    meta.content_name = "Quantum Slipstream Drive";
    rc = slip_install(&meta, &info, &playgo);
    pthread_mutex_unlock(&slip_call_lock);
    slip_mark(0);
    if (rc == 0) {
        FILE *f = fopen(SLIP_BOOT, "w");
        if (f) {
            fprintf(f, "%ld\n", slip_boot_epoch());
            fclose(f);
        }
        slip_log("engaged");
        lan_log("slipstream: install request taken", "", 0);
    } else {
        snprintf(line, sizeof(line), "not engaged: install request answered 0x%08x (homebrew pkgs need a pkg-signing helper)",
                 (unsigned)rc);
        slip_log(line);
    }
    return rc;
}

/* Waits for the pkg, asks once; then (receiver 79) asks again each time the
 * pkg is uploaded anew: the window's "Activate Quantum Slipstream" button
 * re-sends it (after a pkg-signing helper is loaded, say). */
static int slip_skip_present;     /* engaged earlier this boot: only a new upload asks again */

static void *slip_thread(void *arg) {
    (void)arg;
    char seen[96] = "", now[96];
    if (slip_skip_present && slip_pkg_id(now, sizeof(now)) == 0) snprintf(seen, sizeof(seen), "%s", now);
    if (slip_check_pkg(SLIP_PKG) && !strcmp(slip_check_pkg(SLIP_PKG), "not there")) slip_log("waiting for the pkg");
    while (1) {
        if (slip_pkg_id(now, sizeof(now)) == 0 && strcmp(now, seen)) {
            sleep(1);                                   /* a rename lands whole; let a slow FTP close settle */
            if (slip_pkg_id(now, sizeof(now)) == 0) {
                snprintf(seen, sizeof(seen), "%s", now);
                slip_ask();
            }
        }
        sleep(2);
    }
    return NULL;
}

#ifdef MUX_SVC_TEST
static int slip_fake_init(void) { return 0; }
static void *pks_fake_installer(void *arg);     /* pkg_stream.c */
static void *pkl_fake_installer(void *arg);     /* pkg_stream.c, receiver 83 */
static int slip_fake_install(const slip_meta_t *meta, slip_info_t *info, slip_playgo_t *playgo) {
    (void)info; (void)playgo;
    if (!strncmp(meta->uri, "http://127.0.0.1:", 17) && getenv("MUX_STREAM_FAKE_OUT")) {   /* receiver 81 */
        int answer = (int)strtol(getenv("MUX_SLIP_FAKE"), NULL, 0);
        if (answer) return answer;           /* a refusal: nothing read */
        pthread_t t;
        char *uri = strdup(meta->uri);
        if (pthread_create(&t, NULL, pks_fake_installer, uri) == 0) pthread_detach(t);
        return 0;
    }
    if (meta->uri[0] == '/' && strcmp(meta->uri, SLIP_PKG_URI) && getenv("MUX_LOCAL_FAKE_OUT")) {   /* receiver 83 */
        int answer = (int)strtol(getenv("MUX_SLIP_FAKE"), NULL, 0);
        if (answer) return answer;
        pthread_t t;
        char *uri = strdup(meta->uri);
        if (pthread_create(&t, NULL, pkl_fake_installer, uri) == 0) pthread_detach(t);
        return 0;
    }
    if (strcmp(meta->uri, SLIP_PKG_URI) || strcmp(meta->content_name, "Quantum Slipstream Drive")) return -1;
    return (int)strtol(getenv("MUX_SLIP_FAKE"), NULL, 0);
}
#endif

/* 1 when SLIP_TRYING holds this boot: a receiver ended while loading or asking */
static int slip_tried_this_boot(void) {
    FILE *f = fopen(SLIP_TRYING, "r");
    if (!f) return 0;
    long then = 0;
    int got = fscanf(f, "%ld", &then);
    fclose(f);
    long diff = slip_boot_epoch() - then;
    return got == 1 && diff > -120 && diff < 120;
}

/* Called from main() before any thread starts. MUX_SLIPSTREAM=0 turns it off. */
__attribute__((unused)) static void slip_start(void) {
    const char *off = getenv("MUX_SLIPSTREAM");
    if (off && !strcmp(off, "0")) {
        slip_set("off");
        return;
    }
    int games = off && !strcmp(off, "games");                /* receiver 91 */
    const char *dir = getenv("MUX_SLIP_DIR");
    snprintf(SLIP_DIR, sizeof(SLIP_DIR), "%s", dir ? dir : SLIP_DIR_PS5);
    snprintf(SLIP_PKG, sizeof(SLIP_PKG), "%s/slipstream.pkg", SLIP_DIR);
    snprintf(SLIP_PKG_URI, sizeof(SLIP_PKG_URI), "%s%s", strncmp(SLIP_PKG, "/data/", 6) ? "" : "/user", SLIP_PKG);  /* how the installer sees /data */
    snprintf(SLIP_BOOT, sizeof(SLIP_BOOT), "%s/boot.txt", SLIP_DIR);
    snprintf(SLIP_TRYING, sizeof(SLIP_TRYING), "%s/trying.txt", SLIP_DIR);
    mkdir("/data/prospero-sender", 0777);
    mkdir(SLIP_DIR, 0777);
    if (games) {                                             /* receiver 91: no pkg of its own; the installer later */
#ifdef MUX_SVC_TEST
        if (getenv("MUX_SLIP_FAKE")) {
            slip_init = slip_fake_init;
            slip_install = slip_fake_install;
        }
#endif
        slip_lazy = 1;
        slip_set(slip_tried_this_boot() ? "off; games: the app ended while loading Sony's installer earlier this boot "
                                          "(restart the PS5 to try again)"
                                        : playgo_helper_install ? "off; games: installs through the install helper (started on the first install)"
                                                                : "off; games: Sony's installer loads on the first install");
        return;
    }
    int engaged = slip_done_this_boot();
    slip_skip_present = engaged;
    if (engaged) {
        slip_set("engaged");
        lan_log("slipstream: engaged earlier this boot", "", 0);
    } else if (slip_tried_this_boot()) {
        slip_set("not engaged: an earlier receiver ended while asking the installer this boot (tried again after a restart)");
        lan_log("slipstream: not tried again: an earlier receiver of this boot ended while loading or asking the installer", "", 0);
        return;
    }
#ifdef MUX_SVC_TEST
    /* tests: MUX_SLIP_FAKE=<rc> stands in for Sony's installer, answering rc */
    if (getenv("MUX_SLIP_FAKE")) {
        slip_init = slip_fake_init;
        slip_install = slip_fake_install;
        pthread_t fake;
        if (pthread_create(&fake, NULL, slip_thread, NULL) == 0) pthread_detach(fake);
        return;
    }
#endif
    slip_mark(1);
    void *ipmi = dlopen("libSceIpmi.sprx", RTLD_LAZY);      /* first: AppInstUtil dies on load without it */
    if (!ipmi) ipmi = dlopen("/system/common/lib/libSceIpmi.sprx", RTLD_LAZY);
    void *app = dlopen("libSceAppInstUtil.sprx", RTLD_LAZY);
    if (!app) app = dlopen("/system/common/lib/libSceAppInstUtil.sprx", RTLD_LAZY);
    slip_init = app ? (slip_init_fn)dlsym(app, "sceAppInstUtilInitialize") : NULL;
    slip_install = app ? (slip_install_fn)dlsym(app, "sceAppInstUtilInstallByPackage") : NULL;
    slip_mark(0);
    if (!slip_init || !slip_install) {
        char line[300];
        snprintf(line, sizeof(line), "not engaged: the installer library isn't there (Ipmi %s, AppInstUtil %s)",
                 ipmi ? "loaded" : "missing", !app ? "missing" : "loaded, no install call");
        slip_log(line);
        return;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, slip_thread, NULL) == 0) pthread_detach(tid);
    else slip_set("not engaged: no thread");
}
