/*
 * pkg_cleanup.c (receiver app 0.43; was bug1_pkg_cleanup.c v2 in 0.42)
 * What is left of a sent pkg once Sony has installed it: the pkg in the install folder, its
 * .pkg.m2 note, the nullfs mount. #included by src/playgo_fill.c after pf_stream.
 *
 * 0.43:
 *   - NO lchflags() here. In a game title lchflags() is one of the calls that jump to address 0
 *     (it is only in libkernel_sys, like symlink() and readlink()): 0.42 crashed with SIGSEGV at
 *     rip 0 right after "cleanup: removing installed M.2 pkg" (2026-11-27 19:13:35, GTA VI), and
 *     at "sweep: ... deleting leftover pkg + note" on each of the next three starts. The pkg was
 *     never deleted. Now: chmod + unlink here, and the install helper's "delete" (a payload, where
 *     lchflags works) when that is refused.
 *   - The sweep reads the folder with opendir/readdir again (they work in the title: main.cpp
 *     and the task scan use them; 0.42's second build blamed them wrongly).
 *   - A note is made when there is none, so "installed=1" is always on the drive before the
 *     delete starts, and a stream that Sony hadn't finished when the receiver stopped waiting
 *     leaves "cid=" and "stream_done=" in it: the next sweep (or the watcher thread) finishes
 *     the cleanup once that exact title's app.json is newer than the stream.
 *   - A stream's pkg is a stand-in (head and tail only): after an abort it is deleted, not
 *     "kept for retry" (the sender sends it again anyway; with reserve on it held the pkg's
 *     whole size on the M.2).
 *
 * Kept from 0.42's review (review-v1.md):
 *   1. The sweep never deletes a pkg only because its title is installed: only orphan notes,
 *      pkgs whose note says installed=1, and pkgs whose note names the stream that installed them.
 *   2. The nullfs mount is left alone while another install is active.
 *   4. Paths read from notes get pg_root (the PC tests).
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PF_KEEP_PKGS_FLAG  "/data/prospero-sender/keep-pkgs.conf"
#define PF_M2_INSTALL_DIR  "/mnt/ext1/prospero-sender/install"
#define PF_INT_INSTALL_DIR "/data/prospero-sender/install"
#define PF_NULLFS_MOUNT_PT "/user/data/prospero-sender/install"
#define PF_STREAM_GRACE    (6 * 60 * 60)     /* s: how long after a stream Sony may still be finishing it */

int playgo_helper_delete(const char *path);     /* playgo_fill.c: the install helper's "delete" */

/* Prepend pg_root to an absolute path if pg_root is set and not already present. */
static void pf_with_root(const char *raw_path, char *out, size_t size) {
    if (!raw_path || !*raw_path) {
        if (size) out[0] = '\0';
        return;
    }
    size_t rlen = strlen(pg_root);
    if (rlen > 0 && strncmp(raw_path, pg_root, rlen) != 0) snprintf(out, size, "%s%s", pg_root, raw_path);
    else snprintf(out, size, "%s", raw_path);
}

static int pf_keep_pkgs_enabled(void) {
    struct stat st;
    char p[512];
    pf_with_root(PF_KEEP_PKGS_FLAG, p, sizeof(p));
    return stat(p, &st) == 0;
}

/* chmod + unlink; the install helper's "delete" when that is refused.
 * 0 if removed or already gone, else an errno. Only calls a title has (no lchflags). */
static int pf_force_unlink(const char *path) {
    if (!path || !*path) return 0;
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) return 0;
    } else if (S_ISDIR(st.st_mode)) {
        pg_say("cleanup: %s is a folder: left alone", path);
        return EISDIR;
    }
    if (unlink(path) == 0) {
        pg_say("cleanup: deleted %s", path);
        return 0;
    }
    int err = errno;
    if (err == ENOENT) return 0;
    (void)chmod(path, 0777);
    if (unlink(path) == 0) {
        pg_say("cleanup: deleted %s (after chmod)", path);
        return 0;
    }
    err = errno;
    if (err == ENOENT) return 0;
#ifndef PLAYGO_TEST
    {
        /* the helper sees the drive without pg_root, and clears the file's flags first */
        int herr = playgo_helper_delete(path);
        if (herr == 0 || herr == ENOENT) {
            pg_say("cleanup: deleted %s (by the install helper; here: %s)", path, strerror(err));
            return 0;
        }
        if (herr != ENOSYS) err = herr;
    }
#endif
    pg_say("cleanup: FAILED to delete %s: %s (errno %d)", path, strerror(err), err);
    return err;
}

/* A .pkg.m2 note:
 *   line 1: the real pkg's path (e.g. /mnt/ext1/prospero-sender/install/Game.pkg)
 *   then, in any order: "installed=1" (Sony has it: the pkg can go),
 *                       "stream=1" (a stream's stand-in: only the pkg's head and tail are in it),
 *                       "cid=<content id>" and "stream_done=<unix time>" (a stream whose install
 *                       Sony hadn't finished when the receiver stopped waiting) */
typedef struct {
    char real[1200];               /* with pg_root; "" when line 1 isn't a path */
    int installed;
    int stream;                    /* "stream=1": the pkg is a stream's stand-in (head and tail only) */
    char cid[64];
    long stream_done;
} pf_note_t;

static int pf_note_read(const char *note_path, pf_note_t *n) {
    memset(n, 0, sizeof(*n));
    FILE *f = fopen(note_path, "r");
    if (!f) return 0;
    char line[1400];
    int first = 1;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (first && line[0] == '/') {
            /* 0.42 appended "installed=1" to a note whose path line had no newline (playgo_stand_in's):
             * "/mnt/ext1/.../Game.pkginstalled=1" is that pkg, installed */
            size_t len = strlen(line);
            if (len > 11 && !strcmp(line + len - 11, "installed=1")) {
                line[len - 11] = '\0';
                n->installed = 1;
            }
            pf_with_root(line, n->real, sizeof(n->real));
        }
        else if (!strcmp(line, "installed=1")) n->installed = 1;
        else if (!strncmp(line, "stream=", 7)) n->stream = atoi(line + 7) != 0;     /* the last one counts */
        else if (!strncmp(line, "cid=", 4)) snprintf(n->cid, sizeof(n->cid), "%s", line + 4);
        else if (!strncmp(line, "stream_done=", 12)) n->stream_done = atol(line + 12);
        first = 0;
    }
    fclose(f);
    return 1;
}

/* 0.42's reader, for the callers that only want the path and the mark */
static int pf_parse_m2_note(const char *note_path, char *real_out, size_t size, int *marked_installed) {
    pf_note_t n;
    int have = pf_note_read(note_path, &n);
    if (marked_installed) *marked_installed = have && n.installed;
    if (real_out && size) snprintf(real_out, size, "%s", have ? n.real : "");
    return have && n.real[0] == '/';
}

/* One more line in a note, on the drive before this returns. A note that isn't there is made
 * (line 1: raw_pkg_path, without pg_root) when the pkg it would stand for is there. */
static void pf_note_add(const char *note_path, const char *raw_pkg_path, const char *line) {
    if (!note_path || !*note_path) return;
    struct stat st;
    int have = stat(note_path, &st) == 0;
    if (!have) {
        char pkg[1300];
        snprintf(pkg, sizeof(pkg), "%.*s", (int)(strlen(note_path) > 3 ? strlen(note_path) - 3 : 0), note_path);
        if (stat(pkg, &st) != 0) return;                  /* no pkg: nothing to remember */
    }
    int fd = open(note_path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    char text[1600];
    int len;
    if (!have && raw_pkg_path && raw_pkg_path[0] == '/') len = snprintf(text, sizeof(text), "%s\n%s\n", raw_pkg_path, line);
    else len = snprintf(text, sizeof(text), "%s%s\n", have && st.st_size > 0 ? "\n" : "", line);
    if (len > 0 && len < (int)sizeof(text) && write(fd, text, (size_t)len) != (ssize_t)len) {}
    fsync(fd);
    close(fd);
}

/* 1 when Sony has written cid's app.json since `since` (pf_installed's test, for a content id) */
static int pf_cid_installed_since(const char *cid, long since) {
    char tid[32], path[900];
    if (!cid || !cid[0]) return 0;
    pf_title_id(cid, tid, sizeof(tid));
    if (!tid[0]) return 0;
    static const char *const roots[] = {"/user/app", "/mnt/ext1/user/app"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(*roots); i++) {
        struct stat st;
        snprintf(path, sizeof(path), "%s%s/%s/app.json", pg_root, roots[i], tid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
    }
    return 0;
}

/* where the sent pkg really is: captured (pf_thread's move), the stand-in's note, or the same
 * name in the M.2's install folder. "" when none. raw: the same without pg_root. */
static void pf_real_pkg(const char *uri, const char *captured, char *real, size_t size, char *raw, size_t raw_size) {
    real[0] = raw[0] = '\0';
    char int_pkg[1200], int_note[1300];
    pf_with_root(uri, int_pkg, sizeof(int_pkg));
    snprintf(int_note, sizeof(int_note), "%s.m2", int_pkg);
    if (captured && *captured) pf_with_root(captured, real, size);
    else pf_parse_m2_note(int_note, real, size, NULL);
    if (!real[0]) {
        const char *base = strrchr(uri, '/');
        if (base && base[1]) {
            char cand_raw[1200], cand[1200];
            snprintf(cand_raw, sizeof(cand_raw), "%s/%s", PF_M2_INSTALL_DIR, base + 1);
            pf_with_root(cand_raw, cand, sizeof(cand));
            struct stat st;
            if (stat(cand, &st) == 0) snprintf(real, size, "%s", cand);
        }
    }
    size_t rlen = strlen(pg_root);
    snprintf(raw, raw_size, "%s", real[0] && rlen && !strncmp(real, pg_root, rlen) ? real + rlen : real);
}

static void pf_unmount_if_idle(int from_stream) {
    int other_active = from_stream ? pf.running : pf_stream.ready;
    if (other_active) {
        pg_say("cleanup: nullfs mount left (another install is still active)");
        return;
    }
    int uerr = playgo_helper_unmount(PF_NULLFS_MOUNT_PT);
    if (uerr == 0) pg_say("cleanup: nullfs unmount %s: ok", PF_NULLFS_MOUNT_PT);
    else if (uerr != EINVAL && uerr != ENOENT && uerr != ENOSYS)
        pg_say("cleanup: nullfs unmount %s: %s", PF_NULLFS_MOUNT_PT, strerror(uerr));
}

/* the pkg, its note, the stand-in in /data and its note: gone. The notes say installed=1 first,
 * so a delete that is cut short is finished by the next start's sweep. */
static void pf_delete_sent_pkg(const char *uri, const char *real_m2_pkg, const char *raw_m2_pkg, int mark) {
    char int_pkg[1200], int_note[1300], m2_note[1300] = "";
    pf_with_root(uri, int_pkg, sizeof(int_pkg));
    snprintf(int_note, sizeof(int_note), "%s.m2", int_pkg);
    if (real_m2_pkg[0]) {
        snprintf(m2_note, sizeof(m2_note), "%s.m2", real_m2_pkg);
        if (mark) pf_note_add(m2_note, raw_m2_pkg, "installed=1");
    }
    struct stat st;
    if (mark && stat(int_note, &st) == 0) pf_note_add(int_note, NULL, "installed=1");
    if (real_m2_pkg[0]) {
        pg_say("cleanup: removing %s", real_m2_pkg);
        pf_force_unlink(real_m2_pkg);                      /* on the M.2 itself, never through the mount */
        pf_force_unlink(m2_note);
    }
    if (strcmp(int_pkg, real_m2_pkg)) pf_force_unlink(int_pkg);   /* no-ops when they aren't there */
    pf_force_unlink(int_note);
}

/* After an install ended, for pf_thread (from_stream 0) and the stream (1).
 *   installed_ok 1: the mount goes (unless another install uses it) and the pkg and notes with it
 *                   (unless keep-pkgs.conf is there).
 *   installed_ok 0: pf_thread's pkg is whole and stays for another try; a stream's is a stand-in
 *                   and goes. */
static void pf_cleanup_after_install(const char *uri, const char *captured_m2_pkg,
                                     int installed_ok, int from_stream, const char *fail_reason) {
    char real[1200], raw[1200];
    pf_real_pkg(uri, captured_m2_pkg, real, sizeof(real), raw, sizeof(raw));   /* before the mount goes */
    pf_unmount_if_idle(from_stream);

    if (pf_keep_pkgs_enabled()) {
        pg_say("cleanup: keeping the sent pkg (%s is set)", PF_KEEP_PKGS_FLAG);
        return;
    }
    if (!installed_ok && !from_stream) {
        pg_say("cleanup: keeping the sent pkg and its note for another try (%s)",
               fail_reason ? fail_reason : "the install did not complete");
        return;
    }
    if (!installed_ok)
        pg_say("cleanup: the stream's stand-in pkg goes (%s): it has only the pkg's head and tail",
               fail_reason ? fail_reason : "the stream did not complete");
    pf_delete_sent_pkg(uri, real, raw, installed_ok);
}

/* A stream begins on uri's pkg: its note says the pkg is a stand-in from now on (kind 1), or a
 * whole pkg again (kind 0: the fast install was asked for it after all). */
static void pf_note_stream_kind(const char *uri, int kind) {
    char real[1200], raw[1200], note[1300];
    pf_real_pkg(uri, NULL, real, sizeof(real), raw, sizeof(raw));
    if (!real[0]) return;
    snprintf(note, sizeof(note), "%s.m2", real);
    pf_note_t n;
    int have = pf_note_read(note, &n);
    if ((have ? n.stream : 0) == kind) return;
    pf_note_add(note, raw, kind ? "stream=1" : "stream=0");
}

/* A stream whose data is all in, that Sony hasn't finished yet: remembered in the pkg's note,
 * so whoever looks next (the watcher thread, the next start's sweep) can finish the cleanup. */
static void pf_note_stream_done(const char *uri, const char *cid, long since) {
    char real[1200], raw[1200], note[1300], line[120];
    pf_real_pkg(uri, NULL, real, sizeof(real), raw, sizeof(raw));
    if (!real[0]) return;
    snprintf(note, sizeof(note), "%s.m2", real);
    snprintf(line, sizeof(line), "cid=%s", cid);
    pf_note_add(note, raw, line);
    snprintf(line, sizeof(line), "stream_done=%ld", since);
    pf_note_add(note, raw, line);
}

static void pf_sweep_dir(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    /* the names first: nothing is deleted from a folder while it is being read */
    char (*names)[256] = NULL;
    size_t count = 0, room = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t nlen = strlen(de->d_name);
        if (de->d_name[0] == '.' || nlen < 8 || nlen > 255 || strcmp(de->d_name + nlen - 7, ".pkg.m2") != 0) continue;
        if (count == room) {
            size_t more = room ? room * 2 : 16;
            void *grown = realloc(names, more * sizeof(*names));
            if (!grown) break;
            names = grown;
            room = more;
        }
        snprintf(names[count++], 256, "%s", de->d_name);
    }
    closedir(d);

    for (size_t i = 0; i < count; i++) {
        if (pf.running || pf_stream.ready) break;          /* an install started: hands off */
        size_t nlen = strlen(names[i]);
        char note_path[1200], pkg_path[1200];
        snprintf(note_path, sizeof(note_path), "%s/%s", dir_path, names[i]);
        pf_note_t n;
        pf_note_read(note_path, &n);
        if (n.real[0] == '/') snprintf(pkg_path, sizeof(pkg_path), "%s", n.real);
        else snprintf(pkg_path, sizeof(pkg_path), "%s/%.*s", dir_path, (int)(nlen - 3), names[i]);

        struct stat st;
        if (stat(pkg_path, &st) != 0 && errno == ENOENT) {
            pg_say("sweep: orphan note %s (its pkg %s is gone): deleted", note_path, pkg_path);
            pf_force_unlink(note_path);
            continue;
        }
        int by_stream = !n.installed && n.stream_done > 0 && pf_cid_installed_since(n.cid, n.stream_done);
        if (n.installed || by_stream) {
            pg_say("sweep: %s %s: the leftover pkg and its note go", pkg_path,
                   n.installed ? "is marked installed=1" : "was streamed, and Sony has finished its install since");
            if (by_stream) pf_note_add(note_path, NULL, "installed=1");
            pf_force_unlink(pkg_path);
            pf_force_unlink(note_path);
        } else if (n.stream && (!n.stream_done || (long)time(NULL) - n.stream_done > PF_STREAM_GRACE)) {
            /* this receiver has just started: no stream is filling it, and none will go on with it */
            pg_say("sweep: %s is a stream's stand-in (head and tail only) that %s: it and its note go", pkg_path,
                   n.stream_done ? "Sony never finished installing" : "was never finished");
            pf_force_unlink(pkg_path);
            pf_force_unlink(note_path);
        } else {
            pg_say("sweep: keeping %s (%s)", pkg_path,
                   n.stream ? "streamed a short while ago: Sony may still be finishing it" : "not marked installed: kept for another try");
        }
    }
    free(names);
}

/* Once at the receiver's start (pg_thread), before any install is served. */
static void pf_startup_sweep(void) {
    if (pf.running || pf_stream.ready) return;
    if (pf_keep_pkgs_enabled()) {
        pg_say("sweep: skipped (%s is set)", PF_KEEP_PKGS_FLAG);
        return;
    }
    char m2_dir[512], int_dir[512];
    pf_with_root(PF_M2_INSTALL_DIR, m2_dir, sizeof(m2_dir));
    pf_with_root(PF_INT_INSTALL_DIR, int_dir, sizeof(int_dir));
    pf_sweep_dir(m2_dir);
    pf_sweep_dir(int_dir);
}
