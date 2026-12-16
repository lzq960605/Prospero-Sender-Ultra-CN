/* Prospero install helper 4: the calls a game title may not make, for Prospero Receiver App 0.23 and newer.
 * 2 (Receiver App 0.18): port 9038; 1 took 9035, which is the receiver's own (pkg_stream.c's web server).
 * 3 (Receiver App 0.19): symlink and readlink too, stubs that jump to address 0 in a title (0.18 crashed on
 * the M.2 install's link); only under /data, /user and /mnt.
 * 4 (Receiver App 0.23): PS5-native pkg support (\x7FFIH format). When sceAppInstUtilInstallByPackage returns
 * 0x80f00100, reads the content ID from the pkg header and retries with it pre-filled, then tries alternative
 * install functions and info-struct flags. The 2026-11-25 kernel trace shows the standard installer uses
 * SceAppInst IPC method 0x00020038 through PlayGoCore (BFS containers); the user-space library might need a
 * content_id or platform hint to reach that path.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A title can't load Sony's installer library (Receiver App 0.15, 2026-11-25: "Ipmi missing,
 * AppInstUtil missing"); a payload can (receiver 77-86 does it every boot, slipstream.c). The app sends
 * this payload to the ELF loader (127.0.0.1:9021) the first time a sender asks for an install, and talks
 * to it on 127.0.0.1:HELPER_PORT only, one line a request, one line an answer:
 *   hello                  -> "helper 4 installer <0x...> bgft <0x...> pause <0|1>" (0x0: loaded and started)
 *   install <uri>\t<name>  -> "ok <the installer's answer, hex>" or "no installer"
 *   pause <task id>        -> "ok <answer, hex>" or "no bgft"
 *   resume <task id>       -> the same
 *   symlink <target>\t<path> -> "ok <errno, 0 when made>" (3)
 *   readlink <path>        -> "ok <target>" or "no <errno>" (3)
 *   mount <target>\t<path> -> "ok <errno>" — nullfs mount target onto path (4, for M.2 fast install)
 *   unmount <path>         -> "ok <errno>" — unmount a nullfs mount made by mount (4)
 *   quit                   -> "bye", and it ends
 * Everything else (finding the task, the move, the piece maps) stays in the app (src/playgo_fill.c).
 * One copy at a time: a second one finds the port taken and ends. It ends by itself after an hour with no
 * request. Its log: /data/prospero-sender/install-helper.log.
 *
 * Built for the PS5 with the payload SDK (build-receiver-app-0.23.sh); on Linux with -DHELPER_TEST for the
 * PC test (tests/test_install_helper.py): no Sony libraries there, HELPER_FAKE=<answer> stands in for them. */
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#ifdef __FreeBSD__
#include <sys/ioctl.h>
#endif
#include <time.h>
#include <unistd.h>

#define HELPER_VERSION 9
#define HELPER_PORT 9038      /* 9035 is the receiver's pkg stream server (STREAM_PORT) */
#define HELPER_IDLE_S 3600

/* (9) Install-location registry keys (loaded at runtime via dlopen/sceKernelLoadStartModule
 * so DT_NEEDED stays identical to helper 8 — never breaks elfldr on other firmwares!).
 * ONLY these two keys and ONLY values 1 (internal) / 2 (M.2) are ever written. */
#define REGKEY_INSTALL_LOC_PS4 0x02880200u
#define REGKEY_INSTALL_LOC_PS5 0x02880300u
typedef int (*reg_get_int_fn)(uint32_t id, int *val);
typedef int (*reg_set_int_fn)(uint32_t id, int val);
static reg_get_int_fn reg_get_int;
static reg_set_int_fn reg_set_int;

/* 0x80f00100: sceAppInstUtilInstallByPackage rejects PS5-native (\x7FFIH) pkgs with this */
#define PS5_NATIVE_REJECTED 0x80f00100

static char log_path[300] = "/data/prospero-sender/install-helper.log";

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...) {
    char line[1200];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int n = snprintf(line, sizeof(line), "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list args;
    va_start(args, format);
    n += vsnprintf(line + n, sizeof(line) - (size_t)n - 2, format, args);
    va_end(args);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\n';
    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    if (write(fd, line, (size_t)n) != n) {}
    close(fd);
}

/* ---- Sony's installer (as slipstream.c and other PS5 pkg tools call it) ---- */
typedef struct {
    const char *uri, *ex_uri, *playgo_scenario_id, *content_id, *content_name, *icon_url;
    uint32_t slot, is_playgo_enabled;
} meta_t;
typedef struct {
    char content_id[48];
    int type, platform;
} info_t;
typedef struct {
    char languages[30][8];
    char scenario_ids[64][3];
    char content_ids[64][48];
    long unknown[810];
} playgo_t;
typedef int (*init_fn)(void);
typedef int (*install_fn)(const meta_t *, info_t *, playgo_t *);
static install_fn inst_install;
static int inst_rc = -1;                 /* sceAppInstUtilInitialize's answer (0: ready) */

/* ---- (4) alternative install functions looked for in the same library ---- */
static install_fn inst_install_alt[8];
static const char *inst_install_alt_name[8];
static int inst_install_alt_count;

/* ---- (7) sceAppInstUtilAppInstallPkg: triggers DbgInstall (USB-style install) ---- */
typedef int (*install_pkg_fn)(const char *file_path, void *reserved);
static install_pkg_fn inst_app_install_pkg;
static int inst_app_install_pkg_found;

/* ---- the download service (libSceBgft): pause and resume a task ---- */
typedef struct {
    void *heap;
    size_t size;
} bgft_params_t;
typedef int (*bgft_init_fn)(bgft_params_t *);
typedef int (*task_fn)(int);
static task_fn bgft_pause, bgft_resume;
static int bgft_rc = -1;

#ifdef HELPER_TEST
static int fake_init(void) { return 0; }
static int fake_install(const meta_t *m, info_t *i, playgo_t *p) {
    (void)i; (void)p;
    say("fake install of %s (%s)", m->uri, m->content_name);
    return (int)strtol(getenv("HELPER_FAKE"), NULL, 0);
}
static int fake_task(int id) { say("fake task call %d", id); return (int)strtol(getenv("HELPER_FAKE"), NULL, 0); }
#endif

static void load(void) {
#ifdef HELPER_TEST
    if (getenv("HELPER_FAKE")) {
        inst_rc = fake_init();
        inst_install = fake_install;
        bgft_rc = 0;
        bgft_pause = bgft_resume = fake_task;
    }
    return;
#else
    void *ipmi = dlopen("libSceIpmi.sprx", RTLD_LAZY);      /* first: AppInstUtil dies on load without it */
    if (!ipmi) ipmi = dlopen("/system/common/lib/libSceIpmi.sprx", RTLD_LAZY);
    void *app = dlopen("libSceAppInstUtil.sprx", RTLD_LAZY);
    if (!app) app = dlopen("/system/common/lib/libSceAppInstUtil.sprx", RTLD_LAZY);
    init_fn init = app ? (init_fn)dlsym(app, "sceAppInstUtilInitialize") : NULL;
    inst_install = app ? (install_fn)dlsym(app, "sceAppInstUtilInstallByPackage") : NULL;
    if (init && inst_install) inst_rc = init();
    say("installer: Ipmi %s, AppInstUtil %s, start answered 0x%08x", ipmi ? "loaded" : "missing",
        app ? "loaded" : "missing", (unsigned)inst_rc);

    /* (4) alternative install functions that might handle PS5-native pkgs */
    inst_install_alt_count = 0;
    if (app) {
        static const char *const names[] = {
            "sceAppInstUtilInstallByPackageEx",
            "sceAppInstUtilAppInstallPkg",
            "sceAppInstUtilInstallByPackage2",
            "sceAppInstUtilInstallByPackageNative",
            "sceAppInstUtilAppInstallByPackage",
            "sceAppInstUtilInstallPkg",
        };
        for (size_t i = 0; i < sizeof(names) / sizeof(*names) && inst_install_alt_count < 8; i++) {
            install_fn fn = (install_fn)dlsym(app, names[i]);
            if (fn && fn != inst_install) {
                inst_install_alt[inst_install_alt_count] = fn;
                inst_install_alt_name[inst_install_alt_count] = names[i];
                say("  alt install function: %s found", names[i]);
                inst_install_alt_count++;
            }
        }
        if (!inst_install_alt_count) say("  no alternative install functions found in the library");
        /* (6) save raw pointer to sceAppInstUtilAppInstallPkg for direct-call experiments */
        inst_app_install_pkg = dlsym(app, "sceAppInstUtilAppInstallPkg");
        inst_app_install_pkg_found = inst_app_install_pkg != NULL;
        if (inst_app_install_pkg_found) say("  sceAppInstUtilAppInstallPkg: 0x%lx (saved for install_pkg command)", (unsigned long)inst_app_install_pkg);
    }

    void *bgft = dlopen("libSceBgft.sprx", RTLD_LAZY);
    if (!bgft) bgft = dlopen("/system/common/lib/libSceBgft.sprx", RTLD_LAZY);
    if (bgft) {
        static bgft_params_t params;
        params.size = 1u << 20;
        params.heap = calloc(1, params.size);
        bgft_init_fn init_int = (bgft_init_fn)dlsym(bgft, "sceBgftServiceIntInit");
        bgft_init_fn init_pub = (bgft_init_fn)dlsym(bgft, "sceBgftServiceInit");
        int rc_int = -1, rc_pub = -1;
        if (init_int) rc_int = init_int(&params);
        if (rc_int != 0 && init_pub) rc_pub = init_pub(&params);
        if (rc_int == 0 || rc_pub != 0) {            /* the internal calls, unless only the public ones started */
            bgft_pause = (task_fn)dlsym(bgft, "sceBgftServiceIntDownloadPauseTask");
            bgft_resume = (task_fn)dlsym(bgft, "sceBgftServiceIntDownloadResumeTask");
        }
        if (!bgft_pause || !bgft_resume) {
            bgft_pause = (task_fn)dlsym(bgft, "sceBgftServiceDownloadPauseTask");
            bgft_resume = (task_fn)dlsym(bgft, "sceBgftServiceDownloadResumeTask");
        }
        bgft_rc = rc_int == 0 ? 0 : rc_pub;
        say("download service: start answered 0x%08x (internal) 0x%08x, pause %s, resume %s", (unsigned)rc_int,
            (unsigned)rc_pub, bgft_pause ? "there" : "missing", bgft_resume ? "there" : "missing");
    } else {
        say("download service: libSceBgft missing");
    }
    if (!bgft_pause || !bgft_resume) bgft_pause = bgft_resume = NULL;

    /* (9) Load libSceRegMgr.sprx at runtime (no DT_NEEDED) so helper always starts on every FW/elfldr */
    {
        static const char *const reg_paths[] = {
            "libSceRegMgr.sprx",
            "/system/common/lib/libSceRegMgr.sprx",
            "/system/priv/lib/libSceRegMgr.sprx",
            "/system_ex/common_ex/lib/libSceRegMgr.sprx",
        };
        void *reg = NULL;
        for (size_t i = 0; i < sizeof(reg_paths) / sizeof(*reg_paths) && !reg; i++)
            reg = dlopen(reg_paths[i], RTLD_LAZY);
        if (reg) {
            reg_get_int = (reg_get_int_fn)dlsym(reg, "sceRegMgrGetInt");
            reg_set_int = (reg_set_int_fn)dlsym(reg, "sceRegMgrSetInt");
        }
        if (!reg_get_int || !reg_set_int) {
            int (*load_mod)(const char *, size_t, const void *, uint32_t, const void *, int *) =
                dlsym(RTLD_DEFAULT, "sceKernelLoadStartModule");
            int (*kdlsym)(int, const char *, void **) = dlsym(RTLD_DEFAULT, "sceKernelDlsym");
            if (load_mod && kdlsym) {
                for (size_t i = 0; i < sizeof(reg_paths) / sizeof(*reg_paths) && (!reg_get_int || !reg_set_int); i++) {
                    int h = load_mod(reg_paths[i], 0, NULL, 0, NULL, NULL);
                    if (h >= 0) {
                        void *g = NULL, *s = NULL;
                        if (kdlsym(h, "sceRegMgrGetInt", &g) == 0 && g) reg_get_int = (reg_get_int_fn)g;
                        if (kdlsym(h, "sceRegMgrSetInt", &s) == 0 && s) reg_set_int = (reg_set_int_fn)s;
                    }
                }
            }
        }
        say("regmgr: %s (get=%s set=%s)", (reg_get_int && reg_set_int) ? "ready" : "unavailable",
            reg_get_int ? "ok" : "missing", reg_set_int ? "ok" : "missing");
    }
#endif
}

/* ---- links (3): only where the receiver works ---- */
static int path_ok(const char *path) {
#ifdef HELPER_TEST
    const char *root = getenv("HELPER_TEST_ROOT");
    if (root && !strncmp(path, root, strlen(root)) && !strstr(path, "..")) return 1;
#endif
    return (!strncmp(path, "/data/", 6) || !strncmp(path, "/user/", 6) || !strncmp(path, "/mnt/", 5)) && !strstr(path, "..");
}

/* ---- (4) PS5-native pkg: read the content ID from the header ---- */

/* PS5 FIH pkg: content ID at offset 0x30 (same position as PS4 CNT), 48 bytes null-padded.
 * If that's empty or doesn't match the pattern, scan the first 8 KB for the first match. */
static int is_content_id_char(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}
static int looks_like_content_id(const char *s) {
    /* pattern: XX####-XXXX#####_##-################ (36 chars, uppercase+digits, hyphens and underscore) */
    if (strlen(s) < 36) return 0;
    for (int i = 0; i < 36; i++) if (!is_content_id_char(s[i])) return 0;
    if (s[6] != '-' || s[16] != '_' || s[19] != '-') return 0;
    return 1;
}

static int pkg_read_content_id(const char *uri, char *out, size_t size) {
    out[0] = '\0';
    /* the helper sees /user/data/... (the installer's view), the file is at /data/... on disk */
    char path[700];
    if (!strncmp(uri, "/user/data/", 11))
        snprintf(path, sizeof(path), "/data/%s", uri + 11);
    else
        snprintf(path, sizeof(path), "%s", uri);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        say("  pkg_read_content_id: can't open %s: %s", path, strerror(errno));
        return -1;
    }
    uint8_t head[8192];
    ssize_t got = read(fd, head, sizeof(head));
    close(fd);
    if (got < 256) {
        say("  pkg_read_content_id: only %zd bytes from %s", got, path);
        return -1;
    }
    /* try offset 0x30 first (where PS4 CNT and PS5 FIH both keep the content ID) */
    if (got >= 0x30 + 48) {
        char candidate[49];
        memcpy(candidate, head + 0x30, 48);
        candidate[48] = '\0';
        /* trim trailing nulls */
        for (int i = 47; i >= 0 && candidate[i] == '\0'; i--) candidate[i] = '\0';
        if (looks_like_content_id(candidate)) {
            snprintf(out, size, "%s", candidate);
            say("  pkg content ID at offset 0x30: %s", out);
            return 0;
        }
    }
    /* fallback: scan the first 8 KB for a content-ID-shaped string */
    for (ssize_t i = 0; i + 36 <= got; i++) {
        char candidate[49];
        memcpy(candidate, head + i, 48);
        candidate[48] = '\0';
        for (int j = 47; j >= 0 && candidate[j] == '\0'; j--) candidate[j] = '\0';
        if (looks_like_content_id(candidate)) {
            snprintf(out, size, "%s", candidate);
            say("  pkg content ID found at offset 0x%zx: %s", (size_t)i, out);
            return 0;
        }
    }
    say("  pkg_read_content_id: no content ID found in %s", path);
    return -1;
}

static int pkg_is_ps5_native(const char *uri) {
    /* try multiple paths: /data/..., /user/data/..., the URI itself, and the M.2 path */
    const char *paths[4];
    char buf1[700], buf2[700];
    int n = 0;
    if (!strncmp(uri, "/user/data/", 11)) {
        snprintf(buf1, sizeof(buf1), "/data/%s", uri + 11);
        paths[n++] = buf1;
        snprintf(buf2, sizeof(buf2), "/mnt/ext1/%s", uri + 11);
        paths[n++] = buf2;
    }
    paths[n++] = uri;
    for (int i = 0; i < n; i++) {
        int fd = open(paths[i], O_RDONLY);
        if (fd < 0) continue;
        uint8_t magic[4];
        int native = read(fd, magic, 4) == 4 && magic[0] == 0x7f && magic[1] == 'F' && magic[2] == 'I' && magic[3] == 'H';
        close(fd);
        if (native) {
            say("  pkg_is_ps5_native: %s is FIH (opened via %s)", uri, paths[i]);
            return 1;
        }
        return 0;  /* opened but not FIH */
    }
    say("  pkg_is_ps5_native: can't open %s", uri);
    return 0;
}

/* (4) Try the install with variations of the meta/info structs, then alternative functions.
 * Returns the best answer (0 if any succeeded). */
static int inst_try_ps5_native(const char *uri, const char *name) {
    char content_id[64] = "";
    pkg_read_content_id(uri, content_id, sizeof(content_id));

    /* ---- round 1: retry the standard function with the content_id pre-filled ---- */
    static const struct { int type, platform; const char *label; } combos[] = {
        { 0, 0, "type=0 platform=0 (default + content_id)" },
        { 0, 1, "type=0 platform=1 (PS5 platform)" },
        { 1, 0, "type=1 platform=0" },
        { 1, 1, "type=1 platform=1" },
        { 2, 0, "type=2 platform=0" },
        { 0, 2, "type=0 platform=2" },
    };
    for (size_t c = 0; c < sizeof(combos) / sizeof(*combos); c++) {
        static meta_t meta;
        static info_t info;
        static playgo_t playgo;
        static char uri_copy[700], name_copy[200], cid_copy[64];
        memset(&meta, 0, sizeof(meta));
        memset(&info, 0, sizeof(info));
        memset(&playgo, 0, sizeof(playgo));
        snprintf(uri_copy, sizeof(uri_copy), "%s", uri);
        snprintf(name_copy, sizeof(name_copy), "%s", name);
        snprintf(cid_copy, sizeof(cid_copy), "%s", content_id);
        meta.uri = uri_copy;
        meta.ex_uri = meta.playgo_scenario_id = meta.icon_url = "";
        meta.content_id = content_id[0] ? cid_copy : "";
        meta.content_name = name_copy;
        info.type = combos[c].type;
        info.platform = combos[c].platform;
        /* also try with content_id in info struct */
        if (content_id[0]) snprintf(info.content_id, sizeof(info.content_id), "%s", content_id);
        int rc = inst_install(&meta, &info, &playgo);
        say("  PS5 native retry [%s]: 0x%08x%s", combos[c].label, (unsigned)rc,
            content_id[0] ? "" : " (no content_id found in pkg)");
        if (rc == 0) return 0;
        if ((unsigned)rc != PS5_NATIVE_REJECTED) return rc;      /* a different error: stop trying */
    }

    /* ---- round 2: alternative functions from the library ---- */
    for (int a = 0; a < inst_install_alt_count; a++) {
        for (int p = 0; p < 2; p++) {
            static meta_t meta;
            static info_t info;
            static playgo_t playgo;
            static char uri_copy[700], name_copy[200], cid_copy[64];
            memset(&meta, 0, sizeof(meta));
            memset(&info, 0, sizeof(info));
            memset(&playgo, 0, sizeof(playgo));
            snprintf(uri_copy, sizeof(uri_copy), "%s", uri);
            snprintf(name_copy, sizeof(name_copy), "%s", name);
            snprintf(cid_copy, sizeof(cid_copy), "%s", content_id);
            meta.uri = uri_copy;
            meta.ex_uri = meta.playgo_scenario_id = meta.icon_url = "";
            meta.content_id = content_id[0] ? cid_copy : "";
            meta.content_name = name_copy;
            info.platform = p;
            if (content_id[0]) snprintf(info.content_id, sizeof(info.content_id), "%s", content_id);
            int rc = inst_install_alt[a](&meta, &info, &playgo);
            say("  PS5 native alt [%s, platform=%d]: 0x%08x", inst_install_alt_name[a], p, (unsigned)rc);
            if (rc == 0) return 0;
            if ((unsigned)rc != PS5_NATIVE_REJECTED) return rc;
        }
    }

    say("  PS5 native: all attempts returned 0x%08x — the standard install API won't take this pkg", PS5_NATIVE_REJECTED);
    return (int)PS5_NATIVE_REJECTED;
}

/* ---- the requests ---- */
static void answer(char *line, char *out, size_t size, int *quit) {
    size_t n = strcspn(line, "\r\n");
    line[n] = '\0';
    if (!strcmp(line, "hello")) {
        snprintf(out, size, "helper %d installer 0x%08x bgft 0x%08x pause %d\n", HELPER_VERSION,
                 (unsigned)(inst_install ? inst_rc : -1), (unsigned)bgft_rc, bgft_pause != NULL);
    } else if (!strcmp(line, "health")) {
        uint32_t cpu = 0xFFFFFFFFu, m2 = 0xFFFFFFFFu;
#if defined(__FreeBSD__) && !defined(HELPER_TEST)
        static int (*get_cpu_t)(int *) = NULL;
        static int cpu_t_tried = 0;
        if (!cpu_t_tried) {
            cpu_t_tried = 1;
            get_cpu_t = (int (*)(int *))dlsym(RTLD_DEFAULT, "sceKernelGetCpuTemperature");
            if (!get_cpu_t) {
                int (*p_kdlsym)(int, const char *, void **) = (int (*)(int, const char *, void **))dlsym(RTLD_DEFAULT, "sceKernelDlsym");
                if (p_kdlsym) {
                    void *addr = NULL;
                    if (p_kdlsym(0x2001, "sceKernelGetCpuTemperature", &addr) == 0 && addr) get_cpu_t = (int (*)(int *))addr;
                    else if (p_kdlsym(1, "sceKernelGetCpuTemperature", &addr) == 0 && addr) get_cpu_t = (int (*)(int *))addr;
                }
            }
        }
        if (get_cpu_t) {
            int t = -1;
            if (get_cpu_t(&t) == 0 && t > 0 && t < 150) cpu = (uint32_t)t;
        }
        int fd = open("/dev/nvme1", O_RDONLY);
        if (fd < 0) fd = open("/dev/nvme1", O_RDWR);
        if (fd >= 0) {
            struct {
                uint8_t opc, fuse_psdt; uint16_t cid; uint32_t nsid, r2, r3;
                uint64_t mptr, prp1, prp2; uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
                uint32_t c_cdw0, c_r1; uint16_t c_sqhd, c_sqid, c_cid, c_status;
                void *buf; uint32_t len, is_read; void *driver_lock;
            } pt;
            static uint8_t page[512] __attribute__((aligned(64)));
            memset(&pt, 0, sizeof(pt));
            memset(page, 0, sizeof(page));
            pt.opc = 0x02;
            pt.nsid = 0xFFFFFFFFu;
            pt.cdw10 = 0x02u | (127u << 16);
            pt.buf = page;
            pt.len = sizeof(page);
            pt.is_read = 1;
            if (ioctl(fd, _IOWR('n', 0, pt), &pt) == 0) {
                uint16_t tk = (uint16_t)page[1] | ((uint16_t)page[2] << 8);
                int tc = (int)tk - 273;
                if (tc > 0 && tc < 150) {
                    uint32_t used = page[5];
                    m2 = (used << 16) | ((uint32_t)tc & 0xFFFFu);
                }
            }
            close(fd);
        }
#endif
        snprintf(out, size, "ok %08x %08x\n", (unsigned)cpu, (unsigned)m2);
    } else if (!strncmp(line, "install ", 8)) {
        char *uri = line + 8, *tab = strchr(uri, '\t');
        const char *name = tab ? tab + 1 : "";
        if (tab) *tab = '\0';
        if (!inst_install || inst_rc != 0 || uri[0] != '/' || strstr(uri, "..")) {
            snprintf(out, size, "no installer\n");
        } else {
            static meta_t meta;
            static info_t info;
            static playgo_t playgo;
            static char uri_copy[700], name_copy[200];
            memset(&meta, 0, sizeof(meta));
            memset(&info, 0, sizeof(info));
            memset(&playgo, 0, sizeof(playgo));
            snprintf(uri_copy, sizeof(uri_copy), "%s", uri);
            snprintf(name_copy, sizeof(name_copy), "%s", name);
            meta.uri = uri_copy;
            meta.ex_uri = meta.playgo_scenario_id = meta.content_id = meta.icon_url = "";
            meta.content_name = name_copy;
            /* (8) FIH pkgs go through the standard BGFT path (sceAppInstUtilInstallByPackage).
             * BGFT DOES trigger DbgInstall which creates BFS containers with FIH/SC + PlayGo Chunk
             * bindings. The receiver's pf_thread then pwrite()s the pkg data into Sony's existing
             * app.pkg inode (preserving BFS bindings) instead of rename() (which destroyed them).
             * AppInstallPkg is NOT used: it returns 0 without creating a BGFT task, so pf_thread
             * has nothing to pause/pwrite into. */
            int rc;
            int tried_pkg = 0;
            if (0 && inst_app_install_pkg_found && pkg_is_ps5_native(uri_copy)) {
                /* disabled in v8: AppInstallPkg bypasses BGFT, preventing pwrite fast install */
                tried_pkg = 1;
                rc = inst_app_install_pkg(uri_copy, NULL);
                say("install %s: AppInstallPkg(uri, NULL) = 0x%08x", uri_copy, (unsigned)rc);
            }
            if (!tried_pkg || rc != 0) {
                rc = inst_install(&meta, &info, &playgo);
                say("install %s (%s): answered 0x%08x", uri_copy, name_copy, (unsigned)rc);
            }
            /* (4) PS5-native fallback: if the standard call rejects it, try the PS5 path */
            if ((unsigned)rc == PS5_NATIVE_REJECTED && pkg_is_ps5_native(uri_copy)) {
                say("install %s: PS5-native pkg rejected (0x%08x), trying PS5-native install path", uri_copy, PS5_NATIVE_REJECTED);
                rc = inst_try_ps5_native(uri_copy, name_copy);
                say("install %s: PS5-native result: 0x%08x", uri_copy, (unsigned)rc);
            }
            snprintf(out, size, "ok 0x%08x\n", (unsigned)rc);
        }
    } else if (!strncmp(line, "pause ", 6) || !strncmp(line, "resume ", 7)) {
        int pause = line[0] == 'p';
        int id = atoi(line + (pause ? 6 : 7));
        if (!bgft_pause) {
            snprintf(out, size, "no bgft\n");
        } else {
            int rc = pause ? bgft_pause(id) : bgft_resume(id);
            say("%s task %d: answered 0x%08x", pause ? "pause" : "resume", id, (unsigned)rc);
            snprintf(out, size, "ok 0x%08x\n", (unsigned)rc);
        }
    } else if (!strncmp(line, "symlink ", 8)) {
        char *target = line + 8, *tab = strchr(target, '\t');
        if (!tab || !path_ok(tab + 1)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
            *tab = '\0';
            int error = symlink(target, tab + 1) < 0 ? errno : 0;
            say("symlink %s -> %s: %s", tab + 1, target, error ? strerror(error) : "made");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "readlink ", 9)) {
        char target[1024];
        ssize_t n = path_ok(line + 9) ? readlink(line + 9, target, sizeof(target) - 1) : -1;
        if (n < 0) {
            snprintf(out, size, "no %d\n", path_ok(line + 9) ? errno : EPERM);
        } else {
            target[n] = '\0';
            snprintf(out, size, "ok %s\n", target);
        }
    } else if (!strncmp(line, "mount ", 6)) {
        /* (4) nullfs mount: makes an M.2 path visible under /data so Sony's installer reads
         * real data from the M.2 (instead of a sparse stand-in), solving the CRC mismatch. */
        char *target = line + 6, *tab = strchr(target, '\t');
        if (!tab || !path_ok(tab + 1) || !path_ok(target)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
            *tab = '\0';
            const char *mntpath = tab + 1;
#ifdef HELPER_TEST
            int error = 0;
            say("fake mount %s -> %s", target, mntpath);
#else
            struct iovec iov[8];
            char fstype[] = "nullfs";
            char fspath_key[] = "fspath";
            char target_key[] = "target";
            char fstype_key[] = "fstype";
            char nocache_key[] = "nocache";
            iov[0].iov_base = fstype_key;  iov[0].iov_len = sizeof(fstype_key);
            iov[1].iov_base = fstype;      iov[1].iov_len = sizeof(fstype);
            iov[2].iov_base = fspath_key;  iov[2].iov_len = sizeof(fspath_key);
            iov[3].iov_base = (void *)mntpath; iov[3].iov_len = strlen(mntpath) + 1;
            iov[4].iov_base = target_key;  iov[4].iov_len = sizeof(target_key);
            iov[5].iov_base = (void *)target;  iov[5].iov_len = strlen(target) + 1;
            iov[6].iov_base = nocache_key; iov[6].iov_len = sizeof(nocache_key);  /* (5) prevent ghost files */
            iov[7].iov_base = NULL;        iov[7].iov_len = 0;
            int error = nmount(iov, 8, 0) < 0 ? errno : 0;
#endif
            say("mount nullfs %s -> %s: %s", target, mntpath, error ? strerror(error) : "done");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "unmount ", 8)) {
        const char *mntpath = line + 8;
        if (!path_ok(mntpath)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
#ifdef HELPER_TEST
            int error = 0;
            say("fake unmount %s", mntpath);
#else
            /* (5) unmount by MNT_BYFSID: scan getfsstat() for the nullfs mount matching
             * mntpath and unmount by FSID, bypassing pathname matching that can fail with
             * EINVAL when the path context differs (e.g. /data/... vs /user/data/...). */
#ifndef MNT_BYFSID
#define MNT_BYFSID  0x08000000
#endif
#ifndef MNT_FORCE
#define MNT_FORCE   0x00080000
#endif
#ifndef MNT_NOWAIT
#define MNT_NOWAIT  2
#endif
            int error = ENOENT;
            int count = getfsstat(NULL, 0, MNT_NOWAIT);
            if (count > 0) {
                size_t sz = (size_t)count * sizeof(struct statfs);
                struct statfs *fsbuf = malloc(sz);
                if (fsbuf) {
                    count = getfsstat(fsbuf, (long)sz, MNT_NOWAIT);
                    for (int fi = 0; fi < count; fi++) {
                        if (!strcmp(fsbuf[fi].f_fstypename, "nullfs") &&
                            !strcmp(fsbuf[fi].f_mntonname, mntpath)) {
                            char fsid_str[64];
                            snprintf(fsid_str, sizeof(fsid_str), "FSID:%d:%d",
                                     fsbuf[fi].f_fsid.val[0], fsbuf[fi].f_fsid.val[1]);
                            say("unmount %s via %s", mntpath, fsid_str);
                            if (unmount(fsid_str, MNT_BYFSID) == 0) {
                                error = 0;
                            } else if (errno == EBUSY && unmount(fsid_str, MNT_BYFSID | MNT_FORCE) == 0) {
                                error = 0;
                                say("unmount %s: needed MNT_FORCE", mntpath);
                            } else {
                                error = errno;
                            }
                            break;
                        }
                    }
                    free(fsbuf);
                } else {
                    error = ENOMEM;
                }
            }
            /* fallback: try plain unmount if BYFSID didn't find it */
            if (error == ENOENT) {
                error = unmount(mntpath, MNT_FORCE) < 0 ? errno : 0;
                if (error == 0) say("unmount %s: plain unmount worked", mntpath);
            }
#endif
            say("unmount %s: %s", mntpath, error ? strerror(error) : "done");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "delete ", 7)) {
        /* (5) delete a file by path — needed for files created by Sony (mode 770) that
         * the FTP payload can't delete. The helper runs elevated and can unlink them.
         * Clears BSD file flags (UF_IMMUTABLE/UF_NOUNLINK) and fixes permissions first. */
        const char *filepath = line + 7;
        if (!path_ok(filepath)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
#ifdef HELPER_TEST
            int error = 0;
            say("fake delete %s", filepath);
#else
            lchflags(filepath, 0);       /* clear UF_IMMUTABLE / UF_NOUNLINK if set */
            chmod(filepath, 0777);       /* ensure writable */
            int error = unlink(filepath) < 0 ? errno : 0;
#endif
            say("delete %s: %s", filepath, error ? strerror(error) : "done");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "install_pkg ", 12)) {
        /* (6) direct pkg install — tries sceAppInstUtilAppInstallPkg with multiple signatures.
         * This might trigger the DbgInstall/USB path instead of BGFT, which does the FIH/SC
         * container binds that prepromote needs. Format: install_pkg <path> */
        const char *pkg_path = line + 12;
        if (!inst_app_install_pkg_found || !path_ok(pkg_path)) {
            snprintf(out, size, "ok 0x%08x\n", inst_app_install_pkg_found ? (unsigned)EPERM : (unsigned)ENOSYS);
        } else {
#ifdef HELPER_TEST
            say("fake install_pkg %s", pkg_path);
            snprintf(out, size, "ok 0x00000000\n");
#else
            int rc = inst_app_install_pkg(pkg_path, NULL);
            say("install_pkg %s: (path, NULL) = 0x%08x", pkg_path, (unsigned)rc);
            snprintf(out, size, "ok 0x%08x\n", (unsigned)rc);
#endif
        }
    } else if (!strncmp(line, "link ", 5)) {
        /* (6) hardlink: link <source>\t<dest> — creates dest as a hardlink to source.
         * Both paths must be on the same BFS filesystem. Used for PS5 FIH fast install:
         * keeps the source file visible at its original path (for prepromote) while also
         * appearing at the staging path. O(1), zero bytes copied. */
        char *tab = strchr(line + 5, '\t');
        if (!tab || !path_ok(line + 5) || !path_ok(tab + 1)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
            *tab = '\0';
            const char *src = line + 5;
            const char *dst = tab + 1;
#ifdef HELPER_TEST
            int error = 0;
            say("fake link %s -> %s", src, dst);
#else
            /* remove existing dest first (Sony's sparse staging file) */
            lchflags(dst, 0);
            chmod(dst, 0777);
            unlink(dst);
            int error = link(src, dst) < 0 ? errno : 0;
#endif
            say("link %s -> %s: %s", src, dst, error ? strerror(error) : "done");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "truncate ", 9)) {
        /* (6) truncate a file to a specific size — used to strip app.si tail from FIH pkgs
         * before hardlinking. Format: truncate <path>\t<size> */
        char *tab = strchr(line + 9, '\t');
        if (!tab || !path_ok(line + 9)) {
            snprintf(out, size, "ok %d\n", EPERM);
        } else {
            *tab = '\0';
            const char *filepath = line + 9;
            uint64_t newsize = strtoull(tab + 1, NULL, 10);
#ifdef HELPER_TEST
            int error = 0;
            say("fake truncate %s to %llu", filepath, (unsigned long long)newsize);
#else
            int error = truncate(filepath, (off_t)newsize) < 0 ? errno : 0;
#endif
            say("truncate %s to %llu: %s", filepath, (unsigned long long)newsize,
                error ? strerror(error) : "done");
            snprintf(out, size, "ok %d\n", error);
        }
    } else if (!strncmp(line, "set_install_loc ", 16)) {
        /* (9) Flip PS4/PS5 default install location via libSceRegMgr stub .so.
         * Format: set_install_loc <ps4|ps5>\t<internal|m2>
         * Strict allowlist: ONLY keys 0x02880200 (PS4) / 0x02880300 (PS5), ONLY values 1 (internal) / 2 (m2). */
        char *tab = strchr(line + 16, '\t');
        if (!tab) {
            snprintf(out, size, "err invalid set_install_loc arguments\n");
        } else {
            *tab = '\0';
            const char *plat = line + 16;
            const char *tgt = tab + 1;
            uint32_t key = 0;
            const char *plat_label = NULL;
            if (!strcmp(plat, "ps5")) { key = REGKEY_INSTALL_LOC_PS5; plat_label = "PS5"; }
            else if (!strcmp(plat, "ps4")) { key = REGKEY_INSTALL_LOC_PS4; plat_label = "PS4"; }
            int want = 0;
            const char *want_label = NULL;
            if (!strcmp(tgt, "internal")) { want = 1; want_label = "internal"; }
            else if (!strcmp(tgt, "m2")) { want = 2; want_label = "M.2"; }

            if (!key || !want) {
                snprintf(out, size, "err invalid platform or target\n");
            } else {
                int m2_ok = 1;
                if (want == 2) {
#ifdef HELPER_TEST
                    m2_ok = (getenv("HELPER_NO_M2") == NULL);
#else
                    struct statfs m2_st;
                    struct stat st_m2, st_mnt;
                    /* On PS5 BFS, f_fsid can be 0:0 on both drives; check f_mntonname == "/mnt/ext1"
                     * (or st_dev differing from /mnt) plus non-zero blocks. */
                    if (statfs("/mnt/ext1", &m2_st) != 0 || m2_st.f_blocks == 0 ||
                        (strcmp(m2_st.f_mntonname, "/mnt/ext1") != 0 &&
                         (stat("/mnt/ext1", &st_m2) != 0 || stat("/mnt", &st_mnt) != 0 ||
                          st_m2.st_dev == st_mnt.st_dev))) {
                        m2_ok = 0;
                    }
#endif
                }
                if (!m2_ok) {
                    say("set_install_loc %s -> %s: refused (no M.2 drive installed)", plat_label, want_label);
                    snprintf(out, size, "err no M.2 drive installed\n");
                } else {
                    int cur = 0, verify = 0, rc = 0;
#ifdef HELPER_TEST
                    static int fake_ps4 = 1, fake_ps5 = 1;
                    int *slot = (key == REGKEY_INSTALL_LOC_PS5) ? &fake_ps5 : &fake_ps4;
                    cur = *slot;
                    if (cur != want) *slot = want;
                    verify = *slot;
#else
                    if (!reg_get_int || !reg_set_int) {
                        say("set_install_loc %s -> %s: regmgr unavailable on this FW/loader, leaving PS5 setting as-is",
                            plat_label, want_label);
                        snprintf(out, size, "ok regmgr unavailable (kept PS5 setting)\n");
                        goto iloc_done;
                    }
                    rc = reg_get_int(key, &cur);
                    if (rc != 0) {
                        say("set_install_loc %s (0x%08x): GetInt failed 0x%08x", plat_label, key, (unsigned)rc);
                        snprintf(out, size, "err regmgr get failed (0x%08x)\n", (unsigned)rc);
                        goto iloc_done;
                    }
                    if (cur != want) {
                        rc = reg_set_int(key, want);
                        if (rc != 0) {
                            say("set_install_loc %s (0x%08x) %d->%d: SetInt failed 0x%08x",
                                plat_label, key, cur, want, (unsigned)rc);
                            snprintf(out, size, "err regmgr set failed (0x%08x)\n", (unsigned)rc);
                            goto iloc_done;
                        }
                        rc = reg_get_int(key, &verify);
                        if (rc != 0 || verify != want) {
                            say("set_install_loc %s (0x%08x): readback mismatch (rc=0x%08x, got=%d, want=%d)",
                                plat_label, key, (unsigned)rc, verify, want);
                            snprintf(out, size, "err install-location flip failed (readback mismatch)\n");
                            goto iloc_done;
                        }
                    } else {
                        verify = cur;
                    }
#endif
                    const char *cur_label = (cur == 1) ? "internal" : (cur == 2) ? "M.2" : "unknown";
                    if (cur == want) {
                        say("set_install_loc %s (0x%08x): already %s (%d)", plat_label, key, want_label, cur);
                        snprintf(out, size, "ok already %s\n", want_label);
                    } else {
                        say("set_install_loc %s (0x%08x): %s (%d) -> %s (%d) verified",
                            plat_label, key, cur_label, cur, want_label, verify);
                        snprintf(out, size, "ok flipped %s was %s to %s\n", plat_label, cur_label, want_label);
                    }
                }
            }
        }
iloc_done:;
    } else if (!strcmp(line, "quit")) {
        snprintf(out, size, "bye\n");
        *quit = 1;
    } else {
        snprintf(out, size, "unknown\n");
    }
}

static void serve(int sock, int *quit) {
    char line[1024];
    size_t used = 0;
    struct timeval tv = {30, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    while (!*quit) {
        ssize_t got = recv(sock, line + used, sizeof(line) - 1 - used, 0);
        if (got <= 0) return;
        used += (size_t)got;
        line[used] = '\0';
        char *end;
        while ((end = strchr(line, '\n'))) {
            *end = '\0';
            char out[1200];
            answer(line, out, sizeof(out), quit);
            if (send(sock, out, strlen(out), 0) < 0) return;
            size_t rest = used - (size_t)(end + 1 - line);
            memmove(line, end + 1, rest);
            used = rest;
            line[used] = '\0';
            if (*quit) return;
        }
        if (used >= sizeof(line) - 1) return;          /* a line too long: not a request */
    }
}

#ifndef HELPER_TEST
#include <sys/sysctl.h>
#include <sys/thr.h>
static void set_helper_identity(const char *name) {
    int (*set_pname)(const char *) = (int (*)(const char *))dlsym(RTLD_DEFAULT, "sceKernelSetProcessName");
    if (set_pname) set_pname(name);
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ARGS, (int)getpid() };
    sysctl(mib, 4, NULL, NULL, name, strlen(name) + 1);
    thr_set_name(-1, name);
}
#endif

int main(void) {
#ifndef HELPER_TEST
    set_helper_identity("prospero-helper");
#endif
    signal(SIGPIPE, SIG_IGN);                           /* the loader's socket is our stdout, and it is closed */
#ifdef HELPER_TEST
    if (getenv("HELPER_LOG")) snprintf(log_path, sizeof(log_path), "%s", getenv("HELPER_LOG"));
#endif
    int port = HELPER_PORT;
#ifdef HELPER_TEST
    if (getenv("HELPER_PORT")) port = atoi(getenv("HELPER_PORT"));
#endif
    int listener = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);      /* the PS5 itself only */
    const char *step = listener < 0 ? "socket" : bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0 ? "bind"
                       : listen(listener, 4) < 0 ? "listen" : NULL;
    if (step) {
        int error = errno;
        say("helper %d: %s on 127.0.0.1:%d failed: %s%s: ending", HELPER_VERSION, step, port, strerror(error),
            error == EADDRINUSE ? " (another helper is running, or something else has the port)" : "");
        return 0;
    }
    say("helper %d started, pid %d, on 127.0.0.1:%d", HELPER_VERSION, (int)getpid(), port);
    load();
    int quit = 0;
    time_t last = time(NULL);
    while (!quit) {
        struct pollfd p = {listener, POLLIN, 0};
        int ready = poll(&p, 1, 60000);
        if (ready <= 0) {
            if (time(NULL) - last > HELPER_IDLE_S) {
                say("helper %d: no request for an hour: ending", HELPER_VERSION);
                break;
            }
            continue;
        }
        int sock = accept(listener, NULL, NULL);
        if (sock < 0) continue;
        last = time(NULL);
        serve(sock, &quit);
        close(sock);
    }
    close(listener);
    say("helper %d ended", HELPER_VERSION);
    return 0;
}
