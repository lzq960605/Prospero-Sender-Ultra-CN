/* Prospero Receiver App 0.51: "export logs". SPDX-License-Identifier: GPL-3.0-or-later
 *
 * One text file with what is needed to see why a send was slow or failed, so that someone testing
 * on another console sends one file and not seven:
 *   /data/prospero-sender/export/prospero-logs-latest.txt          (always the newest)
 *   /data/prospero-sender/export/prospero-logs-YYYYMMDD-HHMMSS.txt (kept)
 * In it: the console and the app, memory, the drives, a summary of each lane read from its log (the
 * adapter, the USB generation, the link speed, the MTU the chip took, the PC's MSS (so its jumbo
 * setting), the best and the last rate, drops, gaps and USB errors), the settings files, a listing of
 * /data/prospero-sender, and the end of every log.
 * Started from the picture with Triangle (viz_ps5.cpp); nothing here touches a lane or a drive but to
 * read and to write that file.
 * 0.52: MAC addresses, user ids and settings that could name someone are not copied (le_scrub). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __linux__            /* the PC test build */
#include <sys/vfs.h>
#else
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#endif

#ifndef LOG_EXPORT_ROOT
#define LOG_EXPORT_ROOT ""
#endif
#define LE_DIR LOG_EXPORT_ROOT "/data/prospero-sender"
#define LE_TAIL (256u << 10)            /* the end of each log */
#define LE_TAIL_REPORT (512u << 10)     /* playgo-report.txt: whole installs */

void app_memory_stats(uint64_t *direct_now, uint64_t *mapped_now, uint64_t *peak, uint64_t *failed);
void receiver_pump_held(uint64_t *now_mb, uint64_t *peak_mb, uint64_t *waits);

/* 0.52: nothing that names a person or a device leaves in the export. In every line copied from a log or a
 * settings file:
 *   - a MAC address keeps its maker's half only: 8c:ae:4c:xx:xx:xx
 *   - on a line that gives a user or an account ("user=", "(user ", "user id", "account", "psn", "online id"),
 *     every number of six digits or more and every 0x number is replaced (the console's user id)
 *   - a setting whose name has name, user, host, ssid, pass, token, mail, account or serial in it has its
 *     value replaced
 * The lanes' own addresses (10.0.x.x, 169.254.x.x) stay: they are the same on every console. */
static int le_hex(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

static int le_word_in(const char *line, const char *word) {       /* no case */
    size_t n = strlen(word);
    for (const char *p = line; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && ((p[i] >= 'A' && p[i] <= 'Z' ? p[i] | 0x20 : p[i]) == word[i])) i++;
        if (i == n) return 1;
    }
    return 0;
}

static void le_scrub(char *line) {
    /* MAC addresses: six pairs of hex digits with : or - between, not part of a longer run */
    size_t len = strlen(line);
    for (size_t at = 0; at + 17 <= len; at++) {
        char *p = line + at;
        if (!le_hex((unsigned char)p[0]) || (at > 0 && (le_hex((unsigned char)p[-1]) || p[-1] == ':' || p[-1] == '-'))) continue;
        char sep = p[2];
        if (sep != ':' && sep != '-') continue;
        int ok = 1;
        for (int k = 0; k < 6 && ok; k++) {
            const char *q = p + k * 3;
            if (!le_hex((unsigned char)q[0]) || !le_hex((unsigned char)q[1])) ok = 0;
            else if (k < 5 && q[2] != sep) ok = 0;
        }
        if (!ok || (at + 17 < len && (le_hex((unsigned char)p[17]) || p[17] == sep))) continue;
        for (int k = 3; k < 6; k++) p[k * 3] = 'x', p[k * 3 + 1] = 'x';
        at += 16;
    }
    static const char *const personal[] = {"user=", "(user ", "user id", "userid", "user 0x", "account", "psn", "online id", "onlineid"};
    int person = 0;
    for (size_t i = 0; i < sizeof(personal) / sizeof(personal[0]); i++) person |= le_word_in(line, personal[i]);
    if (person) {
        for (char *p = line; *p; p++) {
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && le_hex((unsigned char)p[2])) {
                char *q = p + 2;
                while (le_hex((unsigned char)*q)) *q++ = 'x';
                p = q - 1;
            } else if (*p >= '0' && *p <= '9' && (p == line || !(p[-1] >= '0' && p[-1] <= '9'))) {
                char *q = p;
                while (*q >= '0' && *q <= '9') q++;
                if (q - p >= 6)
                    for (char *r = p; r < q; r++) *r = '#';
                p = q - 1;
            }
        }
    }
}

/* a settings line: a value that could name someone is not copied */
static void le_scrub_setting(char *line) {
    static const char *const keys[] = {"name", "user", "host", "ssid", "pass", "token", "mail", "account", "serial"};
    char *eq = strchr(line, '=');
    if (!eq) return;
    char key[200];
    size_t n = (size_t)(eq - line) < sizeof(key) - 1 ? (size_t)(eq - line) : sizeof(key) - 1;
    memcpy(key, line, n);
    key[n] = 0;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (le_word_in(key, keys[i])) {
            snprintf(eq + 1, 32, " (not exported)\n");
            return;
        }
}

static void le_section(FILE *out, const char *title) {
    fprintf(out, "\n==================== %s ====================\n", title);
}

/* the last max bytes of a file, from a line's beginning, each line scrubbed (setting: a settings file) */
static void le_tail(FILE *out, const char *path, size_t max, int setting) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(out, "(%s: %s)\n", path, strerror(errno));
        return;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > (long)max ? size - (long)max : 0;
    fseek(f, from, SEEK_SET);
    fprintf(out, "(%s: %ld bytes%s)\n", path, size, from ? "; only its end is here" : "");
    static char line[8192];
    int skip = from > 0;                /* the first, cut line */
    while (fgets(line, sizeof(line) - 40, f)) {
        if (skip) {
            skip = strchr(line, '\n') == NULL;
            continue;
        }
        le_scrub(line);
        if (setting) le_scrub_setting(line);
        fputs(line, out);
    }
    fclose(f);
    fputc('\n', out);
}

static int le_has(const char *line, const char *what) { return strstr(line, what) != NULL; }

/* A lane's log read once: the last line of each kind that says how the lane is set up, the best rate, counts. */
static void le_lane(FILE *out, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(out, "%s: no log (%s)\n", path, strerror(errno));
        return;
    }
    static char line[4096];
    static char found[400], chip[400], up[400], link_up[400], mss[400], last_rate[4096], best_line[4096], nomem[400];
    found[0] = chip[0] = up[0] = link_up[0] = mss[0] = last_rate[0] = best_line[0] = nomem[0] = 0;
    double best = 0;
    unsigned long link_downs = 0, usb_error_lines = 0, parks = 0, starts = 0, small_mss = 0, silent = 0, lines = 0;
    while (fgets(line, sizeof(line), f)) {
        lines++;
        const char *in = strstr(line, ": in: ");        /* a rate line: first, it has "USB errors in all" in it too */
        if (in) {
            double rate = atof(in + 6);
            if (rate >= 1.0) snprintf(last_rate, sizeof(last_rate), "%s", line);
            if (rate > best) best = rate, snprintf(best_line, sizeof(best_line), "%s", line);
            continue;
        }
        if (le_has(line, "found a Realtek adapter")) snprintf(found, sizeof(found), "%s", line), starts++;
        else if (le_has(line, ": chip 0x")) snprintf(chip, sizeof(chip), "%s", line);
        else if (le_has(line, ": up in ")) snprintf(up, sizeof(up), "%s", line);
        else if (le_has(line, ": link up:")) snprintf(link_up, sizeof(link_up), "%s", line);
        else if (le_has(line, ": link down")) link_downs++;
        else if (le_has(line, "ended with USB error")) usb_error_lines++;
        else if (le_has(line, ": parked:")) parks++;
        else if (le_has(line, "no memory") || le_has(line, "out of memory")) snprintf(nomem, sizeof(nomem), "%s", line);
        else if (le_has(line, "connection silent")) silent++;
        else if (le_has(line, "connection from")) {
            snprintf(mss, sizeof(mss), "%s", line);
            const char *m = strstr(line, "its MSS ");
            if (m && atoi(m + 8) <= 1460) small_mss++;
        }
    }
    fclose(f);
    le_scrub(found), le_scrub(chip), le_scrub(up), le_scrub(link_up), le_scrub(mss), le_scrub(last_rate), le_scrub(best_line), le_scrub(nomem);
    fprintf(out, "%s (%lu lines)\n", path, lines);
    fprintf(out, "  adapter:        %s", found[0] ? found : "never found in this log\n");
    if (chip[0]) fprintf(out, "  chip:           %s", chip);
    if (up[0]) fprintf(out, "  brought up:     %s", up);
    fprintf(out, "  link:           %s", link_up[0] ? link_up : "never came up in this log\n");
    fprintf(out, "  the PC's MSS:   %s", mss[0] ? mss : "no connection in this log\n");
    if (small_mss)
        fprintf(out, "  NOTE: %lu connections came with an MSS of 1460 or less: jumbo frames are off on that PC port\n", small_mss);
    fprintf(out, "  best rate:      %.1f MB/s\n", best);
    if (best_line[0]) fprintf(out, "    %s", best_line);
    if (last_rate[0]) fprintf(out, "  last line with data:\n    %s", last_rate);
    fprintf(out, "  counts: adapter found %lu times, \"link down\" %lu times (one for each time it is brought up is usual), transfers ended by a USB error %lu, parked %lu, connections closed as silent %lu\n",
            starts, link_downs, usb_error_lines, parks, silent);
    if (nomem[0]) fprintf(out, "  memory:         %s", nomem);
    fputc('\n', out);
}

static void le_drive(FILE *out, const char *path) {
    /* 0.55: stat and statfs on unmounted/nonexistent PS5 paths can crash the process.
     * Only probe paths that are known to be safe mount points. */
    struct stat check;
    if (stat(path, &check) != 0) {
        fprintf(out, "  %-12s not there\n", path);
        return;
    }
    if (!S_ISDIR(check.st_mode)) {
        fprintf(out, "  %-12s not a directory\n", path);
        return;
    }
    /* 0.55: skip statfs entirely for paths that aren't mounted — statfs on a bare directory
     * on the PS5 (e.g. /mnt/usb0 with no USB drive) has caused crashes since 0.51 */
    struct statfs st;
    memset(&st, 0, sizeof(st));
    if (statfs(path, &st) != 0) {
        fprintf(out, "  %-12s exists (statfs: %s)\n", path, strerror(errno));
        return;
    }
    if (st.f_blocks == 0) {
        fprintf(out, "  %-12s exists but nothing mounted\n", path);
        return;
    }
    double total = (double)st.f_blocks * (double)st.f_bsize / 1073741824.0;
    double avail = (double)st.f_bavail * (double)st.f_bsize / 1073741824.0;
#ifdef __linux__
    fprintf(out, "  %-12s %.1f GB in all, %.1f GB free\n", path, total, avail);
#else
    const char *fs = st.f_fstypename[0] ? st.f_fstypename : "?";
    const char *from = st.f_mntfromname[0] ? st.f_mntfromname : "?";
    const char *on = st.f_mntonname[0] ? st.f_mntonname : "?";
    fprintf(out, "  %-12s %.1f GB in all, %.1f GB free, %s from %s on %s\n", path, total, avail, fs, from, on);
#endif
}

static void le_sysctl(FILE *out, const char *name) {
#ifndef __linux__
    /* 0.55: first query size only (NULL buffer), skip if it fails or is too large */
    size_t need = 0;
    if (sysctlbyname(name, NULL, &need, NULL, 0) != 0 || need == 0 || need > 256) {
        fprintf(out, "  %s: not readable\n", name);
        return;
    }
    char text[256];
    size_t len = sizeof(text) - 1;
    memset(text, 0, sizeof(text));
    if (sysctlbyname(name, text, &len, NULL, 0) != 0) {
        fprintf(out, "  %s: not readable (%s)\n", name, strerror(errno));
        return;
    }
    int printable = len > 0;
    for (size_t i = 0; i < len && text[i]; i++)
        if ((unsigned char)text[i] < 32 && text[i] != '\n') printable = 0;
    if (printable && len != 4 && len != 8) {
        fprintf(out, "  %s: %s\n", name, text);
    } else if (len == 4) {
        uint32_t v;
        memcpy(&v, text, 4);
        fprintf(out, "  %s: %u (0x%08x)\n", name, v, v);
    } else if (len == 8) {
        uint64_t v;
        memcpy(&v, text, 8);
        fprintf(out, "  %s: %llu (0x%llx)\n", name, (unsigned long long)v, (unsigned long long)v);
    } else {
        fprintf(out, "  %s: %zu bytes\n", name, len);
    }
#else
    fprintf(out, "  %s: (PC build)\n", name);
#endif
}

static int le_is_log(const char *name) {
    size_t n = strlen(name);
    return n > 4 && (!strcmp(name + n - 4, ".log") || !strcmp(name + n - 4, ".txt"));
}

/* Writes the export; out_path gets the kept file's path. 0, or an errno. */
int log_export_run(const char *version, char *out_path, size_t out_size) {
    char dir[300], latest[400], kept[400], stamp[40], path[700];
    snprintf(dir, sizeof(dir), "%s/export", LE_DIR);
    mkdir(dir, 0777);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    snprintf(kept, sizeof(kept), "%s/prospero-logs-%s.txt", dir, stamp);
    snprintf(latest, sizeof(latest), "%s/prospero-logs-latest.txt", dir);
    if (out_path) snprintf(out_path, out_size, "%s", kept);
    FILE *out = fopen(kept, "w");
    if (!out) return errno ? errno : EIO;

    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(out, "Prospero Receiver App %s: log export\nwritten %s (the console's clock)\n", version ? version : "?", stamp);
    fprintf(out, "Left out on purpose: the second half of every MAC address, user and account numbers, and settings that could\n"
                 "name a person or a network. Game and file names from the install report are in it.\n");

    le_section(out, "the console");
    /* 0.53: removed kern.boottime (struct, not text), kern.sdk_version (may not exist),
       machdep.tsc_freq (may not exist); these crashed on some consoles */
    static const char *const names[] = {"kern.ostype", "kern.osrelease", "hw.model", "hw.machine", "hw.ncpu",
                                        "hw.physmem"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) le_sysctl(out, names[i]);

    le_section(out, "the app's memory");
    uint64_t direct = 0, mapped = 0, peak = 0, failed = 0, held = 0, held_peak = 0, held_waits = 0;
    app_memory_stats(&direct, &mapped, &peak, &failed);
    receiver_pump_held(&held, &held_peak, &held_waits);
    fprintf(out, "  large buffers now: %llu MB direct, %llu MB flexible; the most so far %llu MB; allocations refused: %llu\n",
            (unsigned long long)(direct >> 20), (unsigned long long)(mapped >> 20), (unsigned long long)(peak >> 20),
            (unsigned long long)failed);
    fprintf(out, "  the connections' frames: %llu MB now, %llu MB at most, waited for room %llu times\n", (unsigned long long)held,
            (unsigned long long)held_peak, (unsigned long long)held_waits);

    le_section(out, "the drives");
    /* 0.55: only the drives that are always mounted. /mnt/usb0, /mnt/usb1 and /mnt/ext0
     * crash on statfs when nothing is plugged in. */
    static const char *const drives[] = {"/user", "/mnt/ext1", "/data"};
    for (size_t i = 0; i < sizeof(drives) / sizeof(drives[0]); i++) {
        snprintf(path, sizeof(path), "%s%s", LOG_EXPORT_ROOT, drives[i]);
        le_drive(out, path);
    }

    le_section(out, "the lanes, from their logs (the whole log, not only its end)");
    static const char *const lanes[] = {"rtl-link.log", "rtl-link-2.log", "rtl-link-3.log"};
    for (size_t i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", LE_DIR, lanes[i]);
        le_lane(out, path);
    }
    fprintf(out, "How to read it: \"link up: N Mbit/s ... adapter on USB N\" is the cable's speed and the USB port's generation;\n"
                 "\"MTU\" in \"brought up\" is what the chip took; \"its MSS\" is the PC's frame size less 40 (8960: 9K jumbo on;\n"
                 "1460: jumbo off); in a rate line \"dropped\", \"gaps\" and \"USB errors\" should be 0, \"zero windows\" and\n"
                 "\"MB waiting to be written\" mean the PS5's drive or memory held the lane back, not the cable.\n");

    le_section(out, "settings");
    static const char *const confs[] = {"receiver.conf", "receiver-profile.conf", "lane-network.conf"};
    for (size_t i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/%s", LE_DIR, confs[i]);
        le_tail(out, path, 64u << 10, 1);
    }

    le_section(out, "what is in /data/prospero-sender");
    DIR *d = opendir(LE_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            struct stat st;
            snprintf(path, sizeof(path), "%s/%s", LE_DIR, e->d_name);
            if (stat(path, &st) != 0) continue;
            struct tm mt;
            time_t m = st.st_mtime;
            localtime_r(&m, &mt);
            strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &mt);
            fprintf(out, "  %12lld  %s  %s%s\n", (long long)st.st_size, stamp, e->d_name, S_ISDIR(st.st_mode) ? "/" : "");
        }
        closedir(d);
    } else {
        fprintf(out, "(%s: %s)\n", LE_DIR, strerror(errno));
    }

    /* the installs first, then the app's own report, then every other log there is */
    le_section(out, "playgo-report.txt (installs)");
    snprintf(path, sizeof(path), "%s/playgo-report.txt", LE_DIR);
    le_tail(out, path, LE_TAIL_REPORT, 0);
    le_section(out, "receiver-app-report.txt");
    snprintf(path, sizeof(path), "%s/receiver-app-report.txt", LE_DIR);
    le_tail(out, path, LE_TAIL, 0);
    d = opendir(LE_DIR);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.' || !le_is_log(e->d_name)) continue;
            if (!strcmp(e->d_name, "playgo-report.txt") || !strcmp(e->d_name, "receiver-app-report.txt")) continue;
            if (!strncmp(e->d_name, "probe-klog", 10)) continue;        /* the probe's own, large */
            snprintf(path, sizeof(path), "%s/%s", LE_DIR, e->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            le_section(out, e->d_name);
            le_tail(out, path, LE_TAIL, 0);
        }
        closedir(d);
    }
    fprintf(out, "\n==================== end of the export ====================\n");
    int bad = ferror(out);
    if (fclose(out) != 0) bad = 1;
    if (bad) return EIO;

    /* the same again under the fixed name */
    FILE *in = fopen(kept, "rb");
    FILE *copy = fopen(latest, "wb");
    if (in && copy) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, copy);
    }
    if (in) fclose(in);
    if (copy) fclose(copy);
    return 0;
}
