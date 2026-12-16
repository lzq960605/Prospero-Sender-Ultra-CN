/* Prospero Receiver App 0.22: finishing Sony's install without its slow copy ("playgo fill").
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * What a pkg install is, from the 2026-11-24 trace (an 8.2 GB pkg, 106 s, ~77 MB/s):
 *   1  at the start the installer registers the title (database rows, icon, licence) and makes a
 *      staging file, /user/playgo/app/<content id>/00/app.pkg, at the pkg's full size
 *   2  the PS5's download service copies the pkg into it from the source, 64 KB pieces, keeping
 *      its progress in a piece map beside it (app.pbm, and app.pbm.backup) and in a task record
 *      (/user/bgft/task/<n>/d0.pdb, and d1.pdb)
 *   3  when every piece is in, the installer moves the file into /user/app/<title id>/ and finishes
 * The staging file ends up a byte-for-byte copy of the source, and the source (our copy, under
 * /data = /user/data) is on the same filesystem as the staging file. So step 2 can be a rename:
 * no bytes move. This moves the source onto the staging file's name and marks every piece done,
 * for the download service to see when the paused install is resumed. (0.13 made a hardlink;
 * a game title's hardlink call is a stub that jumps to address 0 on this firmware: the app crashed.
 * A rename works in a title, and leaves no second copy to delete afterwards.)
 *
 * 0.16: Sony's installer and the download service's pause and resume are asked of the install helper
 * (helper/install_helper.c), a payload the app starts through the ELF loader: a title can't load them.
 *
 * Asked through /data/prospero-sender/receiver.conf (the probe's ps5_receiver_set writes it):
 *   playgo_op = 1 report, 2 fill (the file and the piece maps), 3 done (the task's byte counters),
 *               4 fill and done, 5 undo (the file moved back to its source name)
 *   playgo_go = any new number: do it now
 * It acts on every download task whose source is a pkg in /data/prospero-sender/install/, and writes
 * what it found and did to /data/prospero-sender/playgo-report.txt.
 *
 * 0.15, the fast install (a sender's "finst" on the service port, svc_port.c): the same steps with
 * nobody at the PS5. The receiver asks Sony's installer to install the pkg; this waits for its download
 * task, pauses it (the download service's own call; when that can't be had, the status asks for the
 * pause in Downloads), moves the pkg onto the staging file (a rename on one drive, a copy at the drive's
 * speed across drives), marks every piece in, resumes it and waits for Sony to finish. Its state, for
 * the sender's "fstat": /data/prospero-sender/fast-install.txt. Anything that fails before the move leaves
 * Sony's own install to go on at its own speed. */
#if !defined(__FreeBSD__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1      /* the PC test build: POSIX calls under -std=c11 (the PS5's headers show them anyway) */
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>

#define PG_PIECE 65536u
#define PG_MAP_HEAD 256u
#define PG_SOURCE_DIR "/user/data/prospero-sender/install/"

static void pg_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* 0.53: sceFsUfsDirectWrite probe — if Sony's BFS container fd accepts it, use it instead of pwrite.
 * Signature confirmed in gc-test 0.4: (int fd, const void *buf, size_t size, size_t offset).
 * Returns 0 on success, SCE error code on failure.
 * Resolved via dlsym at runtime — never linked directly (a game title's stub for VSH libraries
 * jumps to 0). Probed on the first real incoming chunk so no dummy bytes touch the file. */
typedef int (*fn_direct_write_t)(int fd, const void *buf, size_t size, size_t offset);
static fn_direct_write_t pf_direct_write;        /* NULL until resolved */
static int pf_direct_write_ok;                   /* 1 if the probe succeeded on this fd */
static int pf_direct_write_probed;               /* 1 after we've tried on this stream */
static int pf_direct_write_resolved;             /* 1 after dlsym (once per process) */
static int pf_no_odirect;  /* 0.55: when 1, open app.pkg without O_DIRECT. 0.56: receiver.conf "dstream_direct = 0"
                            * (or, with no such line, 0.55's "direct = 0"), read afresh at every install (dsb_conf) */
static int pf_staging_probe;  /* receiver.conf "staging_probe = 1": run container throughput test before streaming */

static void pf_resolve_direct_write(void) {
    if (pf_direct_write_resolved) return;
    pf_direct_write_resolved = 1;
#ifdef RECEIVER_PAYLOAD
    /* 0.56: sceFsUfsDirectWrite returns 0x8002002d (EOPNOTSUPP) on BFS app.pkg and stalls first write */
    return;
#endif

    /* Method 1: standard dlsym (works from payloads, may not from game titles) */
    void *h = dlopen("libSceFsInternalForVsh.sprx", RTLD_LAZY | RTLD_NOLOAD);
    if (!h) h = dlopen("libSceFsInternalForVsh.sprx", RTLD_LAZY);
    if (h) pf_direct_write = (fn_direct_write_t)dlsym(h, "sceFsUfsDirectWrite");

    /* Method 2: sceKernelDlsym — available from game titles, resolves by library handle + name.
     * The library may be loaded (dlopen succeeded) but its symbol not visible to standard dlsym
     * in a game title's context. sceKernelDlsym uses the kernel's own symbol table. */
#ifndef PLAYGO_TEST
    if (!pf_direct_write && h) {
        void *addr = NULL;
        /* sceKernelDlsym(int handle, const char *name, void **addr_out) — handle from dlopen */
        int (*pf_kdlsym)(int, const char*, void**) = NULL;
        *(void**)&pf_kdlsym = dlsym(RTLD_DEFAULT, "sceKernelDlsym");
        if (pf_kdlsym) {
            /* On PS5, dlopen returns a handle that sceKernelDlsym accepts */
            int rc = pf_kdlsym(*(int*)&h, "sceFsUfsDirectWrite", &addr);
            pg_say("stream: DirectWrite: sceKernelDlsym returned %d, addr=%p", rc, addr);
            if (rc == 0 && addr)
                pf_direct_write = (fn_direct_write_t)addr;
        } else {
            pg_say("stream: DirectWrite: sceKernelDlsym not available");
        }
    }
#endif

    pg_say("stream: DirectWrite: %s", pf_direct_write ? "function resolved" : "function not found (will use pwrite)");
}

/* Called from pf_pwrite_all on the first write of a stream.
 * Uses the real data the sender sent — if DirectWrite works, the data lands cleanly;
 * if it fails, the same data goes through pwrite immediately after. */
static int pf_probe_direct_write_with(int fd, const uint8_t *data, size_t len, uint64_t offset) {
    pf_direct_write_probed = 1;
    pf_direct_write_ok = 0;

    if (!pf_direct_write) {
        pg_say("stream: DirectWrite: skipped (not resolved)");
        return -1;  /* caller falls through to pwrite */
    }

    int rc = pf_direct_write(fd, data, len, (size_t)offset);
    if (rc == 0) {
        pf_direct_write_ok = 1;
        pg_say("stream: DirectWrite: ** AVAILABLE ** on BFS container fd %d (first chunk %zu bytes at offset %llu returned 0)",
               fd, len, (unsigned long long)offset);
        return 0;   /* data is written */
    } else {
        pg_say("stream: DirectWrite: not available on fd %d (returned 0x%08x for %zu bytes at offset %llu, falling back to pwrite)",
               fd, rc, len, (unsigned long long)offset);
        return -1;  /* caller falls through to pwrite */
    }
}

static char pg_root[512] = "";          /* tests: a folder standing in for the PS5's / */
#ifdef PLAYGO_TEST
#define PG_CONF_NAME "/receiver.conf"
#define PG_REPORT_NAME "/playgo-report.txt"
#define PF_STATUS_NAME "/fast-install.txt"
#else
#define PF_STATUS_NAME "/data/prospero-sender/fast-install.txt"
#define PG_CONF_NAME "/data/prospero-sender/receiver.conf"
#define PG_REPORT_NAME "/data/prospero-sender/playgo-report.txt"
#endif

/* ---- SHA-256 (the piece map ends with one over everything before it) ---- */
typedef struct {
    uint32_t h[8];
    uint64_t bytes;
    uint8_t buf[64];
    size_t used;
} pg_sha_t;

static const uint32_t pg_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define PG_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void pg_sha_block(pg_sha_t *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = PG_ROR(w[i - 15], 7) ^ PG_ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = PG_ROR(w[i - 2], 17) ^ PG_ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (PG_ROR(e, 6) ^ PG_ROR(e, 11) ^ PG_ROR(e, 25)) + ((e & f) ^ (~e & g)) + pg_k[i] + w[i];
        uint32_t t2 = (PG_ROR(a, 2) ^ PG_ROR(a, 13) ^ PG_ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void pg_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    pg_sha_t s = {{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, 0, {0}, 0};
    size_t at = 0;
    for (; at + 64 <= len; at += 64) pg_sha_block(&s, data + at);
    uint8_t tail[128] = {0};
    size_t rest = len - at;
    memcpy(tail, data + at, rest);
    tail[rest] = 0x80;
    size_t blocks = rest + 9 <= 64 ? 1 : 2;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) tail[blocks * 64 - 1 - i] = (uint8_t)(bits >> (i * 8));
    for (size_t b = 0; b < blocks; b++) pg_sha_block(&s, tail + b * 64);
    for (int i = 0; i < 8; i++)
        out[i * 4] = (uint8_t)(s.h[i] >> 24), out[i * 4 + 1] = (uint8_t)(s.h[i] >> 16), out[i * 4 + 2] = (uint8_t)(s.h[i] >> 8),
                 out[i * 4 + 3] = (uint8_t)s.h[i];
}

/* ---- the report ---- */
static void pg_say(const char *format, ...) {
    char line[1400];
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
    char path[700];
    snprintf(path, sizeof(path), "%s%s", pg_root, PG_REPORT_NAME);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    if (write(fd, line, (size_t)n) == n) fsync(fd);
    close(fd);
}

static uint8_t *pg_read_all(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *data = NULL;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (16 << 20) && (data = malloc((size_t)st.st_size))) {
        if (pread(fd, data, (size_t)st.st_size, 0) != st.st_size) {
            free(data);
            data = NULL;
        } else {
            if (len) *len = (size_t)st.st_size;
        }
    }
    close(fd);
    return data;
}

static int pg_write_all(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY);          /* in place: the file keeps its owner and mode */
    if (fd < 0) return errno ? errno : EIO;
    int err = pwrite(fd, data, len, 0) == (ssize_t)len ? 0 : (errno ? errno : EIO);
    if (!err && fsync(fd) < 0) err = errno ? errno : EIO;
    close(fd);
    return err;
}

/* ---- the task record: a list of (u32 key, u32 length, u32 room, value) from byte 4 ---- */
typedef struct {
    char cid[64], url[600];
    uint64_t total, done, src_total, src_done;
    uint32_t state;
    uint32_t phase, run;                    /* 0x64 and 0x65: paused 1 and 0, running ? and 2, done 3 and 2 (2026-11-24) */
    int have_run;
    long at_done, at_src_done;              /* where those counters are in the file (-1: not there) */
} pg_task_t;

static int pg_task_parse(const uint8_t *d, size_t len, pg_task_t *t) {
    memset(t, 0, sizeof(*t));
    t->at_done = t->at_src_done = -1;
    for (size_t off = 4; off + 12 <= len;) {
        uint32_t key, size, room;
        memcpy(&key, d + off, 4);
        memcpy(&size, d + off + 4, 4);
        memcpy(&room, d + off + 8, 4);
        if (room > 4096 || size > room || off + 12 + room > len) break;
        const uint8_t *v = d + off + 12;
        uint64_t u64 = 0;
        if (size == 8) memcpy(&u64, v, 8);
        if (key == 0x74 && size < sizeof(t->cid)) memcpy(t->cid, v, size);
        else if (key == 0x1388 && size < sizeof(t->url)) memcpy(t->url, v, size);
        else if (key == 0x7b && size == 8) t->total = u64;
        else if (key == 0x7a && size == 8) t->done = u64, t->at_done = (long)(off + 12);
        else if (key == 0x138a && size == 8) t->src_total = u64;
        else if (key == 0x138b && size == 8) t->src_done = u64, t->at_src_done = (long)(off + 12);
        else if (key == 0x6b && size == 4) memcpy(&t->state, v, 4);
        else if (key == 0x64 && size == 4) memcpy(&t->phase, v, 4);
        else if (key == 0x65 && size == 4) memcpy(&t->run, v, 4), t->have_run = 1;
        off += 12 + room;
    }
    return t->cid[0] && t->total ? 0 : EINVAL;
}

/* The two task files: the byte counters set to the totals */
static void pg_task_done(const char *dir, const pg_task_t *t) {
    for (int copy = 0; copy < 2; copy++) {
        char path[800];
        snprintf(path, sizeof(path), "%s/d%d.pdb", dir, copy);
        size_t len = 0;
        uint8_t *d = pg_read_all(path, &len);
        pg_task_t now;
        if (!d || pg_task_parse(d, len, &now) || strcmp(now.cid, t->cid) || now.at_done < 0) {
            pg_say("  task file %s: not read (%s)", path, d ? "not the same task" : strerror(errno));
            free(d);
            continue;
        }
        memcpy(d + now.at_done, &now.total, 8);
        if (now.at_src_done >= 0) memcpy(d + now.at_src_done, &now.src_total, 8);
        int err = pg_write_all(path, d, len);
        pg_say("  task file %s: bytes done %llu -> %llu%s", path, (unsigned long long)now.done, (unsigned long long)now.total,
               err ? strerror(err) : "");
        free(d);
    }
}

/* 0.23: PS5-native FIH pkgs have CRC validation enabled. When we rename the real data onto the
 * staging file, Sony validates the data against CRC hashes computed from the stand-in (which has
 * zeros in the middle). The hashes are in the BGFT task JSON (PDB key 0xa7): packageDigest and
 * playgoChunkCrcHashValue. Blanking them before resume makes Sony skip the validation. */
static int pg_task_disable_crc(const char *dir) {
    int patched = 0;
    for (int copy = 0; copy < 2; copy++) {
        char path[800];
        snprintf(path, sizeof(path), "%s/d%d.pdb", dir, copy);
        size_t len = 0;
        uint8_t *d = pg_read_all(path, &len);
        if (!d) continue;
        int found = 0;
        static const char *const fields[] = {"packageDigest", "playgoChunkCrcHashValue"};
        for (int f = 0; f < 2; f++) {
            size_t flen = strlen(fields[f]);
            for (size_t i = 0; i + flen < len; i++) {
                if (memcmp(d + i, fields[f], flen) != 0) continue;
                size_t j = i + flen;
                while (j < len && d[j] != ':') j++;
                if (j >= len) break;
                j++;
                while (j < len && d[j] != '"') j++;
                if (j >= len) break;
                size_t q1 = j;
                j++;
                while (j < len && d[j] != '"') j++;
                if (j >= len) break;
                size_t q2 = j;
                for (size_t p = q1 + 1; p < q2; p++) d[p] = '0';
                found++;
                pg_say("  CRC disable: zeroed %s in %s (%zu chars)", fields[f], path, q2 - q1 - 1);
                break;
            }
        }
        if (found) {
            int err = pg_write_all(path, d, len);
            if (!err) patched++;
            if (err) pg_say("  CRC disable: %s: NOT WRITTEN: %s", path, strerror(err));
        } else {
            pg_say("  CRC disable: %s: no hash fields found", path);
        }
        free(d);
    }
    return patched;
}

/* forward declaration — defined after the SHA-256 implementation below */
static int pg_sha256_file(const char *path, char *hex_out, size_t hex_size);

/* 0.24: CRC32C (Castagnoli) for every 64KB piece → app.crc in the staging dir.
 * Sony uses CRC32C (polynomial 0x1EDC6F41, reflected 0x82F63B78), NOT standard CRC32.
 * Confirmed 2026-11-25: Sony's piece 0 CRC matched CRC32C of the first 64KB exactly.
 *
 * Hardware CRC32C via SSE4.2 _mm_crc32_u64 on PS5's Zen 2 CPU (~2-3s for 5 GB).
 * Batched I/O: 4 MB reads (64 pieces), single write of entire app.crc.
 * PDB files (d0.pdb/d1.pdb) are NOT modified — packageDigest comes from PKG metadata,
 * not a raw SHA-256 of app.pkg, and modifying PDB caused 0x80b21143.
 * SHA-256 of app.crc is logged for verification against playgoChunkCrcHashValue. */

#include <nmmintrin.h>  /* SSE4.2: _mm_crc32_u8, _mm_crc32_u64 */

/* Hardware CRC32C using SSE4.2 intrinsics — processes 8 bytes at a time */
__attribute__((target("sse4.2")))
static uint32_t pg_crc32c_hw(const uint8_t *data, size_t len) {
    uint64_t crc = 0xFFFFFFFFu;
    /* process 8 bytes at a time */
    while (len >= 8) {
        uint64_t val;
        memcpy(&val, data, 8);
        crc = _mm_crc32_u64(crc, val);
        data += 8;
        len -= 8;
    }
    /* remaining bytes */
    while (len > 0) {
        crc = _mm_crc32_u8((uint32_t)crc, *data);
        data++;
        len--;
    }
    return (uint32_t)(crc ^ 0xFFFFFFFFu);
}

/* Software CRC32C fallback (table-based) */
static uint32_t pg_crc32c_table[256];
static int pg_crc32c_ready;
static void pg_crc32c_init(void) {
    if (pg_crc32c_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) c = (c >> 1) ^ (c & 1 ? 0x82F63B78u : 0);
        pg_crc32c_table[i] = c;
    }
    pg_crc32c_ready = 1;
}
static uint32_t pg_crc32c_sw(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        crc = pg_crc32c_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* Use hardware CRC32C on x86-64 (PS5 Zen 2 always has SSE4.2) */
#if defined(__x86_64__) || defined(_M_X64)
#define pg_crc32c pg_crc32c_hw
#else
#define pg_crc32c pg_crc32c_sw
#endif

#define PG_BATCH_PIECES 64  /* 64 pieces * 64 KB = 4 MB per read */

static int pg_fill_crc(const char *staging, const char *stage_dir, uint64_t total) {
    char crc_path[1200];
    snprintf(crc_path, sizeof(crc_path), "%s/app.crc", stage_dir);
    struct stat crc_st;
    if (stat(crc_path, &crc_st) < 0) {
        pg_say("  app.crc not found in staging dir: skipping CRC fill (PS4 pkg)");
        return 0;
    }
    uint64_t n_pieces = (total + PG_PIECE - 1) / PG_PIECE;
    uint64_t expected = n_pieces * 4;
    if ((uint64_t)crc_st.st_size != expected) {
        pg_say("  app.crc size %lld != expected %llu (%llu pieces * 4): skipping",
               (long long)crc_st.st_size, (unsigned long long)expected, (unsigned long long)n_pieces);
        return 0;
    }
#if defined(__x86_64__) || defined(_M_X64)
    pg_say("  app.crc: using hardware CRC32C (SSE4.2) for %llu pieces", (unsigned long long)n_pieces);
#else
    pg_crc32c_init();
    pg_say("  app.crc: using software CRC32C for %llu pieces", (unsigned long long)n_pieces);
#endif
    int pkg_fd = open(staging, O_RDONLY);
    if (pkg_fd < 0) { pg_say("  can't open staging file for CRC: %s", strerror(errno)); return -1; }
    /* allocate batch buffer (4 MB) and CRC output array on the heap */
    size_t batch_size = (size_t)PG_BATCH_PIECES * PG_PIECE;
    uint8_t *buf = malloc(batch_size);
    uint32_t *crc_out = malloc(n_pieces * 4);
    if (!buf || !crc_out) {
        free(buf); free(crc_out); close(pkg_fd);
        pg_say("  app.crc: malloc failed");
        return -1;
    }
    uint64_t done = 0;
    int err = 0;
    while (done < n_pieces) {
        /* read up to PG_BATCH_PIECES pieces at once (4 MB) */
        uint64_t batch_n = n_pieces - done;
        if (batch_n > PG_BATCH_PIECES) batch_n = PG_BATCH_PIECES;
        uint64_t batch_bytes = 0;
        for (uint64_t i = 0; i < batch_n; i++) {
            uint64_t p = done + i;
            batch_bytes += (p + 1 < n_pieces) ? PG_PIECE : (total - p * PG_PIECE);
        }
        /* read the whole batch in one syscall */
        size_t total_read = 0;
        while (total_read < batch_bytes) {
            ssize_t rd = read(pkg_fd, buf + total_read, (size_t)(batch_bytes - total_read));
            if (rd <= 0) {
                pg_say("  app.crc: read failed at offset %llu: %s",
                       (unsigned long long)(done * PG_PIECE + total_read), rd < 0 ? strerror(errno) : "EOF");
                err = -1; break;
            }
            total_read += (size_t)rd;
        }
        if (err) break;
        /* compute CRC32C for each piece in this batch */
        size_t off = 0;
        for (uint64_t i = 0; i < batch_n; i++) {
            uint64_t p = done + i;
            size_t chunk = (p + 1 < n_pieces) ? PG_PIECE : (size_t)(total - p * PG_PIECE);
            crc_out[done + i] = pg_crc32c(buf + off, chunk);
            off += chunk;
        }
        done += batch_n;
    }
    free(buf);
    close(pkg_fd);
    if (err) { free(crc_out); return err; }
    /* write entire app.crc in one call */
    err = pg_write_all(crc_path, (const uint8_t *)crc_out, n_pieces * 4);
    free(crc_out);
    if (err) {
        pg_say("  app.crc: write failed: %s", strerror(err));
        return -1;
    }
    pg_say("  app.crc: wrote %llu CRC32C values (%.1f MB file, Castagnoli)", (unsigned long long)n_pieces,
           (double)(n_pieces * 4) / 1048576.0);
    /* log SHA-256 of app.crc for verification (326 KB for 5 GB game — instant) */
    char crc_hash[65];
    if (pg_sha256_file(crc_path, crc_hash, sizeof(crc_hash)) == 0)
        pg_say("  app.crc SHA-256 = %s (compare with playgoChunkCrcHashValue in PDB)", crc_hash);
    return 0;
}

/* SHA-256 (FIPS 180-4) — needed to update packageDigest and playgoChunkCrcHashValue in the PDB
 * after we replace app.pkg and app.crc. Sony validates both on resume. */
static const uint32_t sha256_k[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
typedef struct { uint32_t h[8]; uint8_t buf[64]; uint64_t total; size_t buf_len; } pg_sha256_t;
static void pg_sha256_init(pg_sha256_t *s) {
    s->h[0]=0x6a09e667; s->h[1]=0xbb67ae85; s->h[2]=0x3c6ef372; s->h[3]=0xa54ff53a;
    s->h[4]=0x510e527f; s->h[5]=0x9b05688c; s->h[6]=0x1f83d9ab; s->h[7]=0x5be0cd19;
    s->total = 0; s->buf_len = 0;
}
#define RR(x,n) (((x)>>(n))|((x)<<(32-(n))))
static void pg_sha256_block(pg_sha256_t *s, const uint8_t *d) {
    uint32_t w[64], a,b,c,e,f,g,hh;
    for (int i=0;i<16;i++) w[i]=(uint32_t)d[i*4]<<24|(uint32_t)d[i*4+1]<<16|(uint32_t)d[i*4+2]<<8|d[i*4+3];
    for (int i=16;i<64;i++) {
        uint32_t s0=RR(w[i-15],7)^RR(w[i-15],18)^(w[i-15]>>3);
        uint32_t s1=RR(w[i-2],17)^RR(w[i-2],19)^(w[i-2]>>10);
        w[i]=w[i-16]+s0+w[i-7]+s1;
    }
    a=s->h[0];b=s->h[1];c=s->h[2];uint32_t dd=s->h[3];e=s->h[4];f=s->h[5];g=s->h[6];hh=s->h[7];
    for (int i=0;i<64;i++) {
        uint32_t S1=RR(e,6)^RR(e,11)^RR(e,25), ch=(e&f)^(~e&g), t1=hh+S1+ch+sha256_k[i]+w[i];
        uint32_t S0=RR(a,2)^RR(a,13)^RR(a,22), maj=(a&b)^(a&c)^(b&c), t2=S0+maj;
        hh=g;g=f;f=e;e=dd+t1;dd=c;c=b;b=a;a=t1+t2;
    }
    s->h[0]+=a;s->h[1]+=b;s->h[2]+=c;s->h[3]+=dd;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=hh;
}
static void pg_sha256_update(pg_sha256_t *s, const uint8_t *data, size_t len) {
    s->total += len;
    while (len > 0) {
        size_t space = 64 - s->buf_len, take = len < space ? len : space;
        memcpy(s->buf + s->buf_len, data, take);
        s->buf_len += take; data += take; len -= take;
        if (s->buf_len == 64) { pg_sha256_block(s, s->buf); s->buf_len = 0; }
    }
}
static void pg_sha256_final(pg_sha256_t *s, uint8_t out[32]) {
    uint64_t bits = s->total * 8;
    uint8_t pad = 0x80;
    pg_sha256_update(s, &pad, 1);
    pad = 0;
    while (s->buf_len != 56) pg_sha256_update(s, &pad, 1);
    for (int i = 7; i >= 0; i--) { uint8_t b = (uint8_t)(bits >> (i * 8)); pg_sha256_update(s, &b, 1); }
    for (int i = 0; i < 8; i++) { out[i*4]=(uint8_t)(s->h[i]>>24); out[i*4+1]=(uint8_t)(s->h[i]>>16); out[i*4+2]=(uint8_t)(s->h[i]>>8); out[i*4+3]=(uint8_t)s->h[i]; }
}

/* SHA-256 of a file, as an uppercase hex string (64 chars + NUL). Returns 0 or -1.
 * Buffer on the heap — the old 64 KB stack buffer crashed on the small pf_thread stack. */
static int pg_sha256_file(const char *path, char *hex_out, size_t hex_size) {
    if (hex_size < 65) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t *fbuf = malloc(1u << 20);  /* 1 MB on heap */
    if (!fbuf) { close(fd); return -1; }
    pg_sha256_t ctx;
    pg_sha256_init(&ctx);
    ssize_t n;
    while ((n = read(fd, fbuf, 1u << 20)) > 0)
        pg_sha256_update(&ctx, fbuf, (size_t)n);
    close(fd);
    free(fbuf);
    uint8_t hash[32];
    pg_sha256_final(&ctx, hash);
    for (int i = 0; i < 32; i++) snprintf(hex_out + i * 2, 3, "%02X", hash[i]);
    return 0;
}

/* pg_update_pdb_hashes removed — PDB files are NOT modified.  packageDigest comes from PKG
 * metadata (not a raw SHA-256 of app.pkg), and modifying PDB caused error 0x80b21143. */
































/* ---- the piece map: 256-byte head, a bit for each 64 KB piece (top bit first), SHA-256 of all before it ---- */
/* fill=0: read and report. fill=1: fill all pieces. fill=2: fill only PlayGo Chunk pieces
 * (skip piece 0 and the FIH/SC tail), leaving fih_sc_tail_pieces at the end for Sony to copy. */
static uint64_t pg_fih_sc_tail_start;  /* first piece of FIH/SC tail (set by pg_map when fill=2) */

/* 0.41: read the tail start from the pkg's own FIH header instead of hardcoding it.
 * FIH header fields (little-endian u64): 0x18 = PlayGo Chunk length, 0x58 = FIH/SC tail offset.
 * Returns the first tail piece, or 0 if the header can't be read or doesn't check out. */
static uint64_t pg_fih_tail_from_header(const char *pkg_path, uint64_t size) {
    uint8_t head[0x60];
    int fd = open(pkg_path, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t got = pread(fd, head, sizeof(head), 0);
    close(fd);
    if (got != (ssize_t)sizeof(head) || memcmp(head, "\x7f" "FIH", 4)) return 0;
    uint64_t chunk, tail;
    memcpy(&chunk, head + 0x18, 8);
    memcpy(&tail, head + 0x58, 8);
    if (tail != chunk + PG_PIECE || tail % PG_PIECE || tail <= PG_PIECE || tail >= size) return 0;
    return tail / PG_PIECE;
}

/* Where the pieces left for Sony begin: the FIH/SC tail by the pkg's own header, or lower when the
 * writer says a piece below it didn't go in (seen: the first piece not written; 0: all below the tail
 * did). 0.42 took the header's whenever there was one: every stream had its first refusal 61 to 185
 * pieces below the header's tail (its log said so each time), and those pieces were marked in unwritten. */
static uint64_t pg_fih_tail_piece(const char *map_path, uint64_t size, uint64_t pieces, uint64_t seen) {
    char pkg[1200];
    snprintf(pkg, sizeof(pkg) - 8, "%s", map_path);
    char *slash = strrchr(pkg, '/');
    uint64_t header = 0;
    if (slash) {
        strcpy(slash + 1, "app.pkg");
        header = pg_fih_tail_from_header(pkg, size);
    }
    if (seen < 2 || seen >= pieces) seen = 0;
    if (header) {
        if (seen && seen < header) {
            pg_say("  FIH/SC tail: the pkg's header says piece %llu, but piece %llu wasn't written: pieces from %llu on are left for Sony",
                   (unsigned long long)header, (unsigned long long)seen, (unsigned long long)seen);
            return seen;
        }
        pg_say("  FIH/SC tail: from piece %llu (the pkg's header), %llu pieces, %.1f MB", (unsigned long long)header,
               (unsigned long long)(pieces - header), (double)(size - header * PG_PIECE) / 1048576.0);
        return header;
    }
    if (seen) pg_say("  FIH/SC tail: no FIH header read from %s; from piece %llu, where a write was refused", pkg, (unsigned long long)seen);
    return seen;
}

static int pg_map(const char *path, uint64_t size, int fill) {
    size_t len = 0;
    uint8_t *d = pg_read_all(path, &len);
    if (!d) {
        pg_say("  map %s: not read (%s)", path, strerror(errno));
        return -1;
    }
    uint64_t pieces = (size + PG_PIECE - 1) / PG_PIECE;
    size_t bits = (size_t)((pieces + 7) / 8);
    if (len != PG_MAP_HEAD + bits + 32 || memcmp(d, "pdbm", 4)) {
        pg_say("  map %s: %zu bytes, not the layout expected for %llu pieces (%zu): left alone", path, len,
               (unsigned long long)pieces, PG_MAP_HEAD + bits + 32);
        free(d);
        return -1;
    }
    int result = 0;
    uint8_t hash[32];
    pg_sha256(d, len - 32, hash);
    int hash_ok = !memcmp(hash, d + len - 32, 32);
    uint64_t set = 0;
    for (uint64_t i = 0; i < pieces; i++) set += (d[PG_MAP_HEAD + i / 8] >> (7 - i % 8)) & 1;
    if (!fill) {
        pg_say("  map %s: %llu of %llu pieces in, checksum %s", path, (unsigned long long)set, (unsigned long long)pieces,
               hash_ok ? "right" : "WRONG");
    } else if (!hash_ok) {
        pg_say("  map %s: its checksum is wrong as it is: left alone", path);
        result = -1;
    } else if (fill == 2 && pieces > 2) {
        /* 0.24: PS5 FIH — fill only PlayGo Chunk pieces (skip piece 0 = FIH/SC head,
         * skip last N pieces = FIH/SC tail). Sony copies the skipped pieces itself,
         * triggering BfsContainerBind for FIH/SC which is required for prepromote.
         * FIH/SC tail = everything after the PlayGo Chunk region.
         * PlayGo Chunk bind offset = 65536 (1 piece), so chunks start at piece 1.
         * FIH/SC tail starts at piece (65536 + PlayGoChunkLength) / PG_PIECE.
         * We read the PlayGo Chunk length from the piecemap header: the packageDigest
         * at offset 96 is followed by padding, then at offset 160: chunk_count(4), pad(4),
         * chunk_offset(4=0x0100=256?), bitmap_size(4). We compute from originalFileSize:
         * FIH/SC tail = originalFileSize - 65536 - PlayGoChunkLength.
         * Since we don't have PlayGoChunkLength directly, use the BFS layout:
         * PlayGo Chunk bind offset = 65536, so chunk data starts at byte 65536.
         * The FIH/SC tail starts right after the last full chunk piece.
         *
         * From the klog, BfsContainerBind for PlayGo Chunk: length=5307432960, offset=65536.
         * FIH/SC tail: offset=5307498496 = 65536 + 5307432960, length=35913728.
         * tail_start_piece = 5307498496 / 65536 = 80976.
         *
         * General formula: tail_start = (originalFileSize - fih_sc_tail_size) / PG_PIECE
         * where fih_sc_tail_size = originalFileSize - 65536 - playgo_chunk_length.
         * For now, compute: everything after the PlayGo chunk area.
         * PlayGo chunk area = pieces 1 .. (pieces - fih_tail_pieces - 1).
         * FIH/SC reserved = 35979264 from BfsContainerCreate.
         * FIH/SC head = 65536 (1 piece). FIH/SC tail = 35979264 - 65536 = 35913728.
         * tail_start_piece = (originalFileSize - 35913728) / PG_PIECE.
         */
        uint64_t tail_start = pg_fih_tail_piece(path, size, pieces, pg_fih_sc_tail_start);
        if (!tail_start) {
            pg_say("  map %s: where the FIH/SC tail begins is not known (no FIH header in app.pkg, no refused write): left alone", path);
            free(d);
            return -1;
        }
        pg_fih_sc_tail_start = tail_start;
        uint64_t filled = 0;
        /* fill only pieces 1 .. tail_start-1 (the PlayGo Chunk region) */
        for (uint64_t i = 1; i < tail_start; i++) {
            d[PG_MAP_HEAD + i / 8] |= (uint8_t)(0x80u >> (i % 8));
            filled++;
        }
        pg_sha256(d, len - 32, d + len - 32);
        int err = pg_write_all(path, d, len);
        pg_say("  map %s: %llu -> %llu of %llu pieces in (FIH/SC: piece 0 + pieces %llu..%llu left for Sony)%s%s",
               path, (unsigned long long)set, (unsigned long long)(set + filled), (unsigned long long)pieces,
               (unsigned long long)tail_start, (unsigned long long)(pieces - 1),
               err ? ", NOT WRITTEN: " : "", err ? strerror(err) : "");
        if (err) result = -1;
    } else {
        for (uint64_t i = 0; i < pieces; i++) d[PG_MAP_HEAD + i / 8] |= (uint8_t)(0x80u >> (i % 8));
        pg_sha256(d, len - 32, d + len - 32);
        int err = pg_write_all(path, d, len);
        pg_say("  map %s: %llu -> %llu of %llu pieces in%s%s", path, (unsigned long long)set, (unsigned long long)pieces,
               (unsigned long long)pieces, err ? ", NOT WRITTEN: " : "", err ? strerror(err) : "");
        if (err) result = -1;
    }
    free(d);
    return result;
}

/* A piece map kept as it was (<map>.pgsave) before it is filled, and put back by undo */
static void pg_map_keep(const char *path, int restore) {
    char save[1100];
    snprintf(save, sizeof(save), "%s.pgsave", path);
    struct stat st;
    if (!restore && stat(save, &st) == 0) return;      /* kept already: the first copy is the one as it was */
    size_t len = 0;
    uint8_t *d = pg_read_all(restore ? save : path, &len);
    if (!d) {
        pg_say("  map %s: %s", restore ? save : path, restore ? "no saved copy: left as it is" : strerror(errno));
        return;
    }
    if (restore) {
        int err = pg_write_all(path, d, len);
        pg_say("  map %s: put back as it was%s%s", path, err ? ", NOT WRITTEN: " : "", err ? strerror(err) : "");
        if (!err) unlink(save);
    } else {
        int fd = open(save, O_WRONLY | O_CREAT | O_TRUNC, 0660);
        int ok = fd >= 0 && write(fd, d, len) == (ssize_t)len && fsync(fd) == 0;
        if (fd >= 0) close(fd);
        if (!ok) pg_say("  map %s: its copy wasn't saved (%s)", path, strerror(errno));
    }
    free(d);
}

/* The source moved onto the staging file's name: a rename (both on /user), so nothing is copied and
 * the staging name is never missing. The partial staging file goes. */
static int pg_move(const char *source, const char *staging, uint64_t size) {
    struct stat a, b;
    if (stat(source, &a) < 0) {
        pg_say("  source %s: %s", source, strerror(errno));
        return -1;
    }
    if (stat(staging, &b) < 0) {
        pg_say("  staging file %s: %s", staging, strerror(errno));
        return -1;
    }
    /* 0.23: PS5-native FIH pkgs: source bigger than staging by the app.si tail — truncate to match */
    if ((uint64_t)a.st_size > size && (uint64_t)b.st_size == size) {
        int ffd = open(source, O_RDONLY);
        uint8_t fm[4] = {0};
        int fih = ffd >= 0 && read(ffd, fm, 4) == 4 && fm[0] == 0x7f && fm[1] == 'F' && fm[2] == 'I' && fm[3] == 'H';
        if (ffd >= 0) close(ffd);
        if (fih && truncate(source, (off_t)size) == 0) {
            pg_say("  PS5-native pkg: truncated source from %lld to %llu bytes (app.si tail removed)",
                   (long long)a.st_size, (unsigned long long)size);
            a.st_size = (off_t)size;
        }
    }
    if ((uint64_t)a.st_size != size || (uint64_t)b.st_size != size) {
        pg_say("  sizes differ (source %lld, staging %lld, task %llu): left alone", (long long)a.st_size, (long long)b.st_size,
               (unsigned long long)size);
        return -1;
    }
    if (rename(source, staging) < 0) {
        pg_say("  rename %s -> %s failed: %s", source, staging, strerror(errno));
        return -1;
    }
    pg_say("  the source is the staging file now (a rename: %.1f GB in place, none copied; its old name is gone)",
           (double)size / 1073741824.0);
    return 0;
}

/* undo: the staging file moved back to the source's name, when the source is missing and the staging
 * file is whole */
static int pg_unmove(const char *source, const char *staging, uint64_t size) {
    struct stat a, b;
    if (stat(source, &a) == 0) {
        pg_say("  source %s is there: nothing to undo", source);
        return -1;
    }
    int missing = stat(staging, &b) < 0;
    if (missing || (uint64_t)b.st_size != size) {
        pg_say("  staging file %s: %s: left alone", staging, missing ? strerror(errno) : "not the whole size");
        return -1;
    }
    if (rename(staging, source) < 0) {
        pg_say("  rename %s -> %s failed: %s", staging, source, strerror(errno));
        return -1;
    }
    pg_say("  moved back: %s (the staging file is gone; the paused install will want it again)", source);
    return 0;
}

/* op: 1 report, 2 fill, 3 done, 4 fill and done, 5 undo */
static void pg_act(int op) {
    static const char *const names[] = {"?", "report", "fill", "done", "fill and done", "undo"};
    pg_say("playgo %s", op >= 1 && op <= 5 ? names[op] : "?");
    if (op < 1 || op > 5) return;
    int found = 0;
    for (size_t root = 0; root < 2; root++) {              /* 0.22: the M.2's tasks too */
    char tasks[700];
    snprintf(tasks, sizeof(tasks), "%s%s", pg_root, root ? "/mnt/ext1/user/bgft/task" : "/user/bgft/task");
    DIR *dir = opendir(tasks);
    if (!dir) {
        if (!root) pg_say("  %s: %s", tasks, strerror(errno));
        continue;
    }
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.') continue;
        char tdir[900], path[1000];
        snprintf(tdir, sizeof(tdir), "%s/%s", tasks, e->d_name);
        snprintf(path, sizeof(path), "%s/d0.pdb", tdir);
        size_t len = 0;
        uint8_t *d = pg_read_all(path, &len);
        pg_task_t t;
        int bad = !d || pg_task_parse(d, len, &t);
        free(d);
        if (bad) continue;
        found++;
        pg_say("task %s: %s, state %u, %llu of %llu bytes (source %llu of %llu), from %s", e->d_name, t.cid, t.state,
               (unsigned long long)t.done, (unsigned long long)t.total, (unsigned long long)t.src_done,
               (unsigned long long)t.src_total, t.url);
        if (strncmp(t.url, PG_SOURCE_DIR, strlen(PG_SOURCE_DIR)) || strstr(t.url, "..") || strchr(t.cid, '/') || strstr(t.cid, "..")) {
            pg_say("  not one of ours (its source isn't in %s): left alone", PG_SOURCE_DIR);
            continue;
        }
        char source[1200], stage_dir[900], staging[1000];
        snprintf(source, sizeof(source), "%s%s", pg_root, t.url);
        /* 0.54: try app/ first, then addcont/ for DLC */
        snprintf(stage_dir, sizeof(stage_dir), "%s%s/user/playgo/app/%s/00", pg_root, root ? "/mnt/ext1" : "", t.cid);
        snprintf(staging, sizeof(staging), "%s/app.pkg", stage_dir);
        { struct stat st_tmp; if (stat(staging, &st_tmp) != 0) {
            snprintf(stage_dir, sizeof(stage_dir), "%s%s/user/playgo/addcont/%s/00", pg_root, root ? "/mnt/ext1" : "", t.cid);
            snprintf(staging, sizeof(staging), "%s/app.pkg", stage_dir);
        } }
        char pbm[1000], backup[1000];
        snprintf(pbm, sizeof(pbm), "%s/app.pbm", stage_dir);
        snprintf(backup, sizeof(backup), "%s/app.pbm.backup", stage_dir);
        if (op == 5) {
            if (pg_unmove(source, staging, t.total) == 0) {
                pg_map_keep(pbm, 1);
                pg_map_keep(backup, 1);
            }
            continue;
        }
        int moved = 0;
        if (op == 2 || op == 4) {
            pg_map_keep(pbm, 0);            /* as they were, for undo */
            pg_map_keep(backup, 0);
            moved = pg_move(source, staging, t.total) == 0;
            if (!moved) pg_say("  the maps are left as they are (the file wasn't moved)");
        } else {
            struct stat a, b;
            int sa = stat(source, &a), sb = stat(staging, &b);
            pg_say("  source %s, staging %s", sa ? "gone (moved onto the staging file, or not there)" : "there",
                   sb ? "missing" : "there");
        }
        pg_map(pbm, t.total, moved);
        pg_map(backup, t.total, moved);
        if (op == 3 || op == 4) pg_task_done(tdir, &t);
    }
    closedir(dir);
    }
    if (!found) pg_say("  no download task in /user/bgft/task or /mnt/ext1/user/bgft/task");
}

/* ==== 0.15: the fast install, asked by a sender ("finst" on the service port, svc_port.c) ====
 * state, for "fstat" (and the first number in fast-install.txt): */
#define PF_NONE 0              /* nothing asked for that pkg */
#define PF_WAIT_TASK 1         /* asked; waiting for Sony's download task */
#define PF_PAUSING 2           /* pausing it with the download service's call */
#define PF_PAUSE_BY_HAND 3     /* that call can't be had: pause it in Downloads */
#define PF_MOVING 4            /* the pkg going onto the staging file (detail: percent, when copied) */
#define PF_RESUMING 5
#define PF_RESUME_BY_HAND 6    /* resume it in Downloads */
#define PF_FINISHING 7         /* every piece in, resumed: Sony finishing (detail: seconds) */
#define PF_DONE 8              /* installed */
#define PF_FAILED 9            /* see the message */
#define PF_SLOW 10             /* not done the fast way: Sony's own install goes on at its speed */

#ifndef PLAYGO_TEST
void receiver_app_note(const char *text);          /* receiver_unit.c: a line in the receiver's log */
#endif

static pthread_mutex_t pf_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char uri[700];
    long asked_at;
    uint32_t state, detail;
    int running;
    char message[600];
} pf;

#ifdef PLAYGO_TEST
static int pf_test_copy;            /* tests: copy as across drives, though the test folder is one drive */
static int pf_test_exdev;           /* tests: the rename answers EXDEV, as the M.2 to the internal drive does (0.20) */
static int pf_test_quick;           /* tests: waits in tenths of the seconds they are on the PS5 */
#define PF_SECOND (pf_test_quick ? 100000u : 1000000u)
#else
#define PF_SECOND 1000000u
#endif

static void pf_write_status(void) {                   /* pf_lock held */
    char path[700], tmp[720], text[1500];
    snprintf(path, sizeof(path), "%s%s", pg_root, PF_STATUS_NAME);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int n = snprintf(text, sizeof(text), "%u\t%u\t%s\n%s\n", pf.state, pf.detail, pf.uri, pf.message);
    if (n > (int)sizeof(text)) n = (int)sizeof(text);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    int ok = write(fd, text, (size_t)n) == n;
    close(fd);
    if (ok) rename(tmp, path);
}

static void pf_set(uint32_t state, uint32_t detail, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void pf_set(uint32_t state, uint32_t detail, const char *format, ...) {
    char message[600];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    pthread_mutex_lock(&pf_lock);
    pf.state = state;
    pf.detail = detail;
    snprintf(pf.message, sizeof(pf.message), "%s", message);
    pf_write_status();
    pthread_mutex_unlock(&pf_lock);
    pg_say("fast install: %s", message);
#ifndef PLAYGO_TEST
    char line[700];
    snprintf(line, sizeof(line), "fast install: %s", message);
    receiver_app_note(line);
#endif
}

static void pf_detail(uint32_t detail) {               /* the number only: not logged */
    pthread_mutex_lock(&pf_lock);
    if (pf.detail != detail) {
        pf.detail = detail;
        pf_write_status();
    }
    pthread_mutex_unlock(&pf_lock);
}

/* ---- 0.16: the install helper (helper/install_helper.c), a payload the app starts ----
 * A title can't load Sony's installer or the download service's library (0.15: "Ipmi missing,
 * AppInstUtil missing"); a payload can. The app sends install-helper-2.elf to the ELF loader on
 * 127.0.0.1:9021 the first time it needs it, then asks it, one line a request, on 127.0.0.1:9038
 * (0.18; 0.16 and 0.17 asked 9035, the receiver's own pkg stream server, which never answers a line).
 * 0.19: helper 3, which makes and reads links too; an older helper still running is asked to end. */
#define PH_NEED 9                          /* the helper version this app needs (9 = + set_install_loc via libSceRegMgr.so) */
static int ph_port = 9038, ph_loader_port = 9021;
#ifdef PLAYGO_TEST
static char ph_elf[700] = "";              /* tests set it */
#else
static char ph_elf[700] = "";              /* the first of ph_elf_places that is there */
#endif
/* 0.17: beside lapy.elf (0.16's /app0/assets/ isn't seen by a ShadowMountPlus title), else the app's
 * folder on /data, which the app reads through its elevation */
static const char *const ph_elf_places[] = {"/app0/install-helper-9.elf", "/data/homebrew/PPSA99999/install-helper-9.elf"};
#ifdef RECEIVER_EMBED_HELPER
#include "embedded_helper.h"
#endif
static pthread_mutex_t ph_lock = PTHREAD_MUTEX_INITIALIZER;
static time_t ph_started_at;

static int ph_connect(int port, int seconds) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    struct timeval tv = {seconds, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(s);
        return -1;
    }
    return s;
}

static int ph_send_all(int s, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len) {
        ssize_t n = send(s, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* one request, its one-line answer (without the newline): 0, or -1 when the helper doesn't answer */
static int ph_ask(const char *request, char *reply, size_t size) {
    if (size) reply[0] = '\0';
    int s = ph_connect(ph_port, strncmp(request, "install ", 8) ? 5 : 60);   /* hello, pause, resume answer at once */
    if (s < 0) return -1;
    char line[1100];
    int n = snprintf(line, sizeof(line), "%s\n", request);
    size_t used = 0;
    int ok = n > 0 && n < (int)sizeof(line) && ph_send_all(s, line, (size_t)n) == 0;
    while (ok && used + 1 < size) {
        ssize_t got = recv(s, reply + used, size - 1 - used, 0);
        if (got <= 0) {
            ok = 0;
            break;
        }
        used += (size_t)got;
        reply[used] = '\0';
        char *end = strchr(reply, '\n');
        if (end) {
            *end = '\0';
            break;
        }
    }
    close(s);
    if (!ok) return -1;
    reply[strcspn(reply, "\r\n")] = '\0';
    return 0;
}

static int ph_start(void) {
    size_t len = 0;
    uint8_t *elf = ph_elf[0] ? pg_read_all(ph_elf, &len) : NULL;
#ifndef PLAYGO_TEST
#ifdef RECEIVER_EMBED_HELPER
    elf = malloc(ph_embedded_helper_len);
    if (elf) {
        memcpy(elf, ph_embedded_helper, ph_embedded_helper_len);
        len = ph_embedded_helper_len;
        snprintf(ph_elf, sizeof(ph_elf), "embedded install-helper-9.elf");
    }
#endif
    for (size_t i = 0; !elf && i < sizeof(ph_elf_places) / sizeof(*ph_elf_places); i++) {
        elf = pg_read_all(ph_elf_places[i], &len);
        if (elf) snprintf(ph_elf, sizeof(ph_elf), "%s", ph_elf_places[i]);
        else pg_say("  install helper: %s not read (%s)", ph_elf_places[i], strerror(errno));
    }
#endif
    if (!elf) {
        pg_say("  install helper: %s not read (%s)", ph_elf[0] ? ph_elf : "no copy of it", strerror(errno));
        return -1;
    }
    int s = ph_connect(ph_loader_port, 10);
    if (s < 0) {
        pg_say("  install helper: the ELF loader on port %d doesn't answer (%s)", ph_loader_port, strerror(errno));
        free(elf);
        return -1;
    }
    int ok = ph_send_all(s, elf, len) == 0;
    shutdown(s, SHUT_WR);                             /* the whole ELF: the loader starts it */
    close(s);
    free(elf);
    pg_say("  install helper: %s (%zu bytes) %s the ELF loader", ph_elf, len, ok ? "sent to" : "NOT sent whole to");
    return ok ? 0 : -1;
}

/* the helper's "hello", starting it when it doesn't answer: 0 and its answer, or -1 */
static int ph_current(const char *reply) {          /* the helper, not another server, and new enough */
    int version = 0;
    return sscanf(reply, "helper %d", &version) == 1 && version >= PH_NEED;
}

static int ph_hello(char *reply, size_t size) {
    pthread_mutex_lock(&ph_lock);
    int ok = ph_ask("hello", reply, size) == 0 && ph_current(reply);
    if (!ok && !strncmp(reply, "helper ", 7)) {        /* an older helper: it makes way */
        char bye[64];
        pg_say("  install helper: %s is older than %d: asked to end", reply, PH_NEED);
        ph_ask("quit", bye, sizeof(bye));
        usleep(500000);
        ph_started_at = 0;
    }
    if (!ok && time(NULL) - ph_started_at > 30) {        /* not sent again and again */
        ph_started_at = time(NULL);
        if (ph_start() == 0)
            for (int i = 0; i < 60 && !ok; i++) {
                usleep(250000);
                ok = ph_ask("hello", reply, size) == 0 && ph_current(reply);
            }
        pg_say("  install helper: %s", ok ? reply : "started, but doesn't answer on its port");
    }
    pthread_mutex_unlock(&ph_lock);
    return ok ? 0 : -1;
}

static int ph_task(const char *verb, int id) {
    char request[64], reply[200];
    unsigned rc;
    snprintf(request, sizeof(request), "%s %d", verb, id);
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %x", &rc) != 1) return -1;
    return (int)rc;
}
static int ph_pause(int id) { return ph_task("pause", id); }
static int ph_resume(int id) { return ph_task("resume", id); }

/* receiver/mux_receiver.c's rx_symlink in the app (a title's symlink() jumps to address 0): 0 or an errno */
int playgo_helper_symlink(const char *target, const char *path) {
    char reply[300], request[2200];
    int error;
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "symlink %s\t%s", target, path);
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %d", &error) != 1) return ENOSYS;
    return error;
}

/* and rx_readlink: the link's length (its target in out, not ended), or -errno */
long playgo_helper_readlink(const char *path, char *out, size_t size) {
    char reply[1200], request[1100];
    int error;
    if (ph_hello(reply, sizeof(reply)) < 0) return -ENOSYS;
    snprintf(request, sizeof(request), "readlink %s", path);
    if (ph_ask(request, reply, sizeof(reply)) < 0) return -ENOSYS;
    if (sscanf(reply, "no %d", &error) == 1) return -error;
    if (strncmp(reply, "ok ", 3)) return -ENOSYS;
    size_t n = strlen(reply + 3);
    if (n > size) n = size;
    memcpy(out, reply + 3, n);
    return (long)n;
}

/* the fast install's links: the real calls in the PC tests, the helper's in the app */
static ssize_t pf_readlink(const char *path, char *out, size_t size) {
#ifdef PLAYGO_TEST
    return readlink(path, out, size);
#else
    long n = playgo_helper_readlink(path, out, size);
    if (n < 0) errno = (int)-n;
    return n < 0 ? -1 : (ssize_t)n;
#endif
}
static int pf_symlink(const char *target, const char *path) {
#ifdef PLAYGO_TEST
    return symlink(target, path);
#else
    int error = playgo_helper_symlink(target, path);
    if (error) errno = error;
    return error ? -1 : 0;
#endif
}

/* receiver/slipstream.c's install request in the app: 0 and *rc the installer's answer, or ENOSYS */
int playgo_helper_install(const char *uri, const char *name, int *rc) {
    char reply[300], request[1000];
    unsigned answer;
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    if (sscanf(reply, "helper %*d installer %x", &answer) != 1 || answer != 0) {
        pg_say("  install helper: no installer in it (%s)", reply);
        return ENOSYS;
    }
    snprintf(request, sizeof(request), "install %s\t%s", uri, name);
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %x", &answer) != 1) {
        pg_say("  install helper: install %s: %s", uri, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    *rc = (int)answer;
    return 0;
}

/* 0.57: poll CPU + M.2 SMART temp via install-helper-9.elf (separate non-title root ELF)
 * so the PKG title process never opens /dev/nvme1 or calls NVMe passthrough ioctls. */
int playgo_helper_health(uint32_t *out_cpu, uint32_t *out_m2) {
    char reply[300];
    unsigned cpu = 0xFFFFFFFFu, m2 = 0xFFFFFFFFu;
    if (ph_hello(reply, sizeof(reply)) < 0) return -1;
    if (ph_ask("health", reply, sizeof(reply)) < 0) return -1;
    if (sscanf(reply, "ok %x %x", &cpu, &m2) != 2) return -1;
    *out_cpu = cpu;
    *out_m2 = m2;
    return 0;
}

/* (9) Install-location flip (iloc1 contract): determine PS4/PS5 from the pkg's Title ID
 * (PPSA -> PS5 key 0x02880300, CUSA -> PS4 key 0x02880200; anything else refused) and ask
 * install-helper v9 to verify M.2 presence (if m2) and GetInt/SetInt+readback-verify.
 * Returns 0 on success (or already set), non-zero errno on refusal/failure. */
static int pf_cid_char(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}
static int pf_looks_cid(const char *s) {
    if (strlen(s) < 36) return 0;
    for (int i = 0; i < 36; i++) if (!pf_cid_char((unsigned char)s[i])) return 0;
    return s[6] == '-' && s[16] == '_' && s[19] == '-';
}
static int pf_pkg_platform(const char *pkg_path, const char **plat_out, char *tid_out, size_t tid_sz) {
    *plat_out = NULL;
    if (tid_sz) tid_out[0] = '\0';
    /* Check /user/data/... FIRST: M.2 nullfs mounts onto /user/data/..., which /data/... does NOT see. */
    char candidates[5][700];
    int ncand = 0;
    if (!strncmp(pkg_path, "/data/", 6)) {
        snprintf(candidates[ncand++], sizeof(candidates[0]), "/user%s", pkg_path);
        snprintf(candidates[ncand++], sizeof(candidates[0]), "/mnt/ext1/%s", pkg_path + 6);
    }
    char link_tgt[700];
    ssize_t ln = pf_readlink(pkg_path, link_tgt, sizeof(link_tgt) - 1);
    if (ln > 0) {
        link_tgt[ln] = '\0';
        snprintf(candidates[ncand++], sizeof(candidates[0]), "%s", link_tgt);
    }
    snprintf(candidates[ncand++], sizeof(candidates[0]), "%s", pkg_path);

    uint8_t head[8192];
    ssize_t got = -1;
    const char *opened_path = NULL;
    for (int i = 0; i < ncand && got < 4; i++) {
        int fd = open(candidates[i], O_RDONLY);
        if (fd < 0) continue;
        got = read(fd, head, sizeof(head));
        close(fd);
        if (got >= 4) opened_path = candidates[i];
    }
    if (got < 4 || !opened_path) {
        pg_say("  iloc: could not read pkg header for %s", pkg_path);
        return -1;
    }

    /* Try Content ID first (PS4 \x7fCNT stores it at 0x40; scan first 8 KB as fallback) */
    char cid[49] = "";
    if (got >= 0x40 + 36) {
        memcpy(cid, head + 0x40, 48);
        cid[48] = '\0';
        for (int j = 47; j >= 0 && cid[j] == '\0'; j--) cid[j] = '\0';
        if (!pf_looks_cid(cid)) cid[0] = '\0';
    }
    if (!cid[0]) {
        for (ssize_t i = 0; i + 36 <= got; i++) {
            char tmp[49];
            memcpy(tmp, head + i, 48);
            tmp[48] = '\0';
            for (int j = 47; j >= 0 && tmp[j] == '\0'; j--) tmp[j] = '\0';
            if (pf_looks_cid(tmp)) { snprintf(cid, sizeof(cid), "%s", tmp); break; }
        }
    }
    if (cid[0]) {
        snprintf(tid_out, tid_sz, "%.9s", cid + 7);
        if (!strncmp(tid_out, "PPSA", 4)) { *plat_out = "ps5"; return 0; }
        if (!strncmp(tid_out, "CUSA", 4)) { *plat_out = "ps4"; return 0; }
    }

    /* Authoritative magic check: PS5 native FIH (\x7fFIH) stores app.si/Content ID at the
     * tail of the file (not in the first 8 KB); \x7fFIH is strictly PS5 and \x7fCNT is PS4. */
    if (head[0] == 0x7f && memcmp(head + 1, "FIH", 3) == 0) {
        if (!tid_out[0]) snprintf(tid_out, tid_sz, "FIH");
        *plat_out = "ps5";
        pg_say("  iloc: %s -> PS5 (\\x7fFIH magic)", opened_path);
        return 0;
    }
    if (head[0] == 0x7f && memcmp(head + 1, "CNT", 3) == 0) {
        if (!tid_out[0]) snprintf(tid_out, tid_sz, "CNT");
        *plat_out = "ps4";
        pg_say("  iloc: %s -> PS4 (\\x7fCNT magic)", opened_path);
        return 0;
    }

    pg_say("  iloc: %s unrecognized magic %02x %02x %02x %02x (got %zd bytes)",
           opened_path, head[0], head[1], head[2], head[3], got);
    return -1;
}

int playgo_flip_install_loc(const char *pkg_path, const char *target) {
    if (!target || !target[0]) return 0;
    if (strcmp(target, "internal") && strcmp(target, "m2")) {
        pf_set(PF_FAILED, EINVAL, "install location: invalid target '%s'", target);
        return EINVAL;
    }
    const char *plat = NULL;
    char tid[16] = "";
    if (pf_pkg_platform(pkg_path, &plat, tid, sizeof(tid)) < 0 || !plat) {
        pf_set(PF_FAILED, EINVAL, "cannot determine PS4/PS5 from pkg (%s)", tid[0] ? tid : "unreadable");
        return EINVAL;
    }
    char reply[300], request[128];
    if (ph_hello(reply, sizeof(reply)) < 0) {
        pf_set(PF_FAILED, ENOSYS, "install-location flip failed (install helper v9 not answering)");
        return ENOSYS;
    }
    snprintf(request, sizeof(request), "set_install_loc %s\t%s", plat, target);
    if (ph_ask(request, reply, sizeof(reply)) < 0) {
        pf_set(PF_FAILED, EIO, "install-location flip failed (helper did not answer)");
        return EIO;
    }
    if (!strncmp(reply, "ok already ", 11)) {
        pf_set(PF_WAIT_TASK, 0, "install location: already %s", reply + 11);
        return 0;
    }
    if (!strncmp(reply, "ok flipped ", 11)) {
        /* reply: "ok flipped PS5 was internal to M.2" -> "install location: PS5 was internal, flipped to M.2" */
        char p_lbl[16] = "", was_lbl[16] = "", to_lbl[16] = "";
        if (sscanf(reply + 11, "%15s was %15s to %15s", p_lbl, was_lbl, to_lbl) == 3)
            pf_set(PF_WAIT_TASK, 0, "install location: %s was %s, flipped to %s", p_lbl, was_lbl, to_lbl);
        else
            pf_set(PF_WAIT_TASK, 0, "install location: %s", reply + 3);
        return 0;
    }
    if (!strncmp(reply, "err ", 4)) {
        const char *reason = reply + 4;
        int rc = strstr(reason, "no M.2") ? ENODEV : EIO;
        pf_set(PF_FAILED, (uint32_t)rc, "%s", reason);
        return rc;
    }
    pf_set(PF_FAILED, EIO, "install-location flip failed (%s)", reply[0] ? reply : "unknown reply");
    return EIO;
}

/* (4) nullfs mount/unmount through the install helper: makes an M.2 path visible under /data
 * so Sony's installer reads real data from the M.2 (instead of a sparse stand-in), solving the
 * CRC mismatch for PS5-native FIH pkgs. Returns 0 on success, errno on failure, ENOSYS if the
 * helper doesn't answer. */
int playgo_helper_mount(const char *target, const char *path) {
    char reply[300], request[1200];
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "mount %s\t%s", target, path);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %u", &answer) != 1) {
        pg_say("  install helper: mount %s -> %s: %s", target, path, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    if (answer) pg_say("  install helper: mount %s -> %s: %s", target, path, strerror((int)answer));
    else pg_say("  install helper: mounted %s -> %s", target, path);
    return (int)answer;
}

int playgo_helper_unmount(const char *path) {
    char reply[300], request[600];
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "unmount %s", path);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %u", &answer) != 1) {
        pg_say("  install helper: unmount %s: %s", path, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    return (int)answer;
}

/* 0.43: a file deleted by the install helper (a payload: it can clear a file's flags with
 * lchflags(), which in a title jumps to address 0, and delete what Sony made with mode 770).
 * 0, an errno, or ENOSYS when the helper doesn't answer. */
int playgo_helper_delete(const char *path) {
    char reply[300], request[1400];
    size_t rlen = strlen(pg_root);
    if (rlen && !strncmp(path, pg_root, rlen)) path += rlen;       /* the helper's view of the drive */
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "delete %s", path);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %u", &answer) != 1) {
        pg_say("  install helper: delete %s: %s", path, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    return (int)answer;
}

/* (6) hardlink: keeps source file at its path while also appearing at dest.
 * Used for PS5 FIH fast install — prepromote needs the source file accessible. */
int playgo_helper_link(const char *source, const char *dest) {
    char reply[300], request[2400];
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "link %s\t%s", source, dest);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %u", &answer) != 1) {
        pg_say("  install helper: link %s -> %s: %s", source, dest, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    if (!answer) pg_say("  install helper: linked %s -> %s", source, dest);
    else pg_say("  install helper: link %s -> %s: error %d (%s)", source, dest, (int)answer, strerror((int)answer));
    return (int)answer;
}

/* (6) truncate a file to a specific size — strips app.si tail from FIH pkgs before linking. */
int playgo_helper_truncate(const char *path, uint64_t size) {
    char reply[300], request[1400];
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "truncate %s\t%llu", path, (unsigned long long)size);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok %u", &answer) != 1) {
        pg_say("  install helper: truncate %s to %llu: %s", path, (unsigned long long)size, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    if (!answer) pg_say("  install helper: truncated %s to %llu", path, (unsigned long long)size);
    else pg_say("  install helper: truncate %s: error %d (%s)", path, (int)answer, strerror((int)answer));
    return (int)answer;
}

/* (6) direct pkg install — tries sceAppInstUtilAppInstallPkg which may use the DbgInstall
 * path (BFS container binds + supplemental info transfer) instead of BGFT. */
int playgo_helper_install_pkg(const char *path, int *rc_out) {
    char reply[300], request[1200];
    if (ph_hello(reply, sizeof(reply)) < 0) return ENOSYS;
    snprintf(request, sizeof(request), "install_pkg %s", path);
    unsigned answer = 0;
    if (ph_ask(request, reply, sizeof(reply)) < 0 || sscanf(reply, "ok 0x%x", &answer) != 1) {
        pg_say("  install helper: install_pkg %s: %s", path, reply[0] ? reply : "no answer");
        return ENOSYS;
    }
    if (rc_out) *rc_out = (int)answer;
    pg_say("  install helper: install_pkg %s: 0x%08x", path, answer);
    return 0;
}

/* ---- the download service's calls (libSceBgft): pause, resume, progress ---- */
typedef int (*pf_task_fn)(int);
static pf_task_fn pf_pause, pf_resume;
static int pf_bgft_tried;

static void pf_bgft_load(void) {
    if (pf_bgft_tried) return;
    pf_bgft_tried = 1;
#ifdef PLAYGO_TEST
    return;                                            /* tests set pf_pause and pf_resume themselves */
#else
    /* 0.16: through the install helper (a title can't load libSceBgft; 0.15 tried it in the app) */
    char reply[300];
    int can = 0;
    if (ph_hello(reply, sizeof(reply)) == 0) {
        const char *at = strstr(reply, " pause ");
        can = at && atoi(at + 7) == 1;
    }
    if (can) {
        pf_pause = ph_pause;
        pf_resume = ph_resume;
    }
    pg_say("  the download service's calls: %s", can ? "through the install helper"
                                                      : "not to be had (the install helper hasn't got them)");
#endif
}

/* ---- the download task ---- */
typedef struct {
    pg_task_t t;
    char name[64], dir[900];
    int m2;                                  /* 0.22: the task is the M.2's (/mnt/ext1/user/bgft/task) */
} pf_task_t;

/* 0.22: an install to the M.2 keeps its download task on the M.2 too (2026-11-25: /mnt/ext1/user/bgft/task/
 * 20000001, its staging file in /mnt/ext1/user/playgo/app/); 0.21 looked on the internal drive only */
static const char *const pf_task_roots[] = {"/user/bgft/task", "/mnt/ext1/user/bgft/task"};

static int pf_reread(pf_task_t *task) {
    char path[1000];
    snprintf(path, sizeof(path), "%s/d0.pdb", task->dir);
    size_t len = 0;
    uint8_t *d = pg_read_all(path, &len);
    pg_task_t t;
    int bad = !d || pg_task_parse(d, len, &t) || strcmp(t.url, task->t.url);
    free(d);
    if (bad) return -1;                                /* mid-write: try again later */
    task->t = t;
    return 0;
}

/* the newest task whose source is uri, made since since */
static int pf_find_task(const char *uri, long since, pf_task_t *out) {
    int found = 0;
    long newest = 0;
    for (size_t root = 0; root < sizeof(pf_task_roots) / sizeof(*pf_task_roots); root++) {
    char tasks[700];
    snprintf(tasks, sizeof(tasks), "%s%s", pg_root, pf_task_roots[root]);
    DIR *dir = opendir(tasks);
    if (!dir) continue;
    struct dirent *e;
    while ((e = readdir(dir))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(out->name)) continue;
        pf_task_t c;
        memset(&c, 0, sizeof(c));
        snprintf(c.name, sizeof(c.name), "%s", e->d_name);
        snprintf(c.dir, sizeof(c.dir), "%s/%s", tasks, e->d_name);
        snprintf(c.t.url, sizeof(c.t.url), "%s", uri);
        struct stat st;
        if (stat(c.dir, &st) < 0 || (long)st.st_mtime < since - 10 || pf_reread(&c) < 0) continue;
        if (strchr(c.t.cid, '/') || strstr(c.t.cid, "..")) continue;
        c.m2 = root == 1;
        long made = (long)st.st_mtime;
        if (!found || made > newest || (made == newest && strcmp(c.name, out->name) > 0)) *out = c, found = 1, newest = made;
    }
    closedir(dir);
    }
    return found ? 0 : -1;
}

/* waits up to seconds for the task to be paused (want 0) or running (want 1); 1 when it is, 2 when it is done */
static int pf_wait_run(pf_task_t *task, int want, unsigned seconds) {
    for (unsigned i = 0; i <= seconds * 2; i++) {
        if (pf_reread(task) == 0) {
            if (task->t.done >= task->t.total) return 2;
            if (task->t.have_run && ((want == 0 && task->t.run == 0) || (want == 1 && task->t.run != 0))) return 1;
        }
        if (i < seconds * 2) usleep(PF_SECOND / 2);
    }
    return 0;
}

/* the title id in a content id: UP6758-CUSA26506_00-... -> CUSA26506 */
static void pf_title_id(const char *cid, char *out, size_t size) {
    const char *dash = strchr(cid, '-');
    const char *from = dash ? dash + 1 : cid;
    size_t n = strcspn(from, "_-");
    if (n >= size) n = size - 1;
    memcpy(out, from, n);
    out[n] = '\0';
}

/* ---- 0.30: multi-threaded pwrite into Sony's existing BFS container inode ----
 * N worker threads, each with its own fd pair + aligned buffer, pwrite their range
 * of the PlayGo Chunk region with inline HW CRC32C. The last thread handles the
 * FIH/SC tail boundary (64 KB fallback on EINVAL/95). Thread count configurable. */
#define PF_BFS_BOUNDARY(e) ((e) == EINVAL || (e) == 95 || (e) == 45)  /* EINVAL, kernel 95, EOPNOTSUPP 45 (internal SSD) */
#define PF_PWRITE_THREADS 12                 /* default thread count — bump to test 6, 8, etc. */
static uint64_t pf_pwrite_skip_start;      /* first piece we couldn't write (FIH/SC tail) */

typedef struct {
    const char *from;
    const char *staging;
    uint64_t range_start;       /* byte offset to start pwriting */
    uint64_t range_end;         /* byte offset to stop */
    uint64_t file_size;         /* total app.pkg size */
    uint32_t *crc_buf;          /* shared CRC array (each thread writes its own range) */
    uint64_t n_pieces;
    uint64_t bytes_written;     /* output: how many bytes this thread wrote */
    uint64_t tail_start;        /* output: first piece that got EINVAL (0 = none) */
    int err;                    /* output: errno on failure, 0 on success */
    int thread_id;
} pf_pw_work_t;

static void *pf_pw_worker(void *arg) {
    pf_pw_work_t *w = (pf_pw_work_t *)arg;
    /* 0.32: O_DIRECT bypasses buffer cache — avoids double-copy in RAM, dirty-page flush
     * throttling, and exclusive buffer-cache locks. Falls back to normal if EINVAL. */
#ifndef O_DIRECT
#define O_DIRECT 0x00010000   /* FreeBSD */
#endif
    int in_fd = open(w->from, O_RDONLY | O_DIRECT);
    int in_direct = (in_fd >= 0);
    if (in_fd < 0) in_fd = open(w->from, O_RDONLY);
    int out_flags = pf_no_odirect ? O_WRONLY : (O_WRONLY | O_DIRECT);
    int out_fd = open(w->staging, out_flags);
    int out_direct = (out_fd >= 0) && !pf_no_odirect;
    if (out_fd < 0) out_fd = open(w->staging, O_WRONLY);
    if (w->thread_id == 0)
        pg_say("  pwrite: O_DIRECT src=%s dst=%s", in_direct ? "yes" : "no", out_direct ? "yes" : "no");
    size_t chunk = 16u << 20;                    /* 8 MB with O_DIRECT */
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, PG_PIECE, chunk) != 0) buf = NULL;

    w->bytes_written = 0;
    w->tail_start = 0;
    w->err = 0;
    int plain_fd = -1, plain_tried = 0;

    if (in_fd < 0 || out_fd < 0 || !buf) {
        w->err = errno ? errno : ENOMEM;
        if (in_fd >= 0) close(in_fd);
        if (out_fd >= 0) close(out_fd);
        free(buf);
        return NULL;
    }

    uint64_t at = w->range_start;
    while (!w->err && at < w->range_end) {
        size_t want = w->range_end - at < chunk ? (size_t)(w->range_end - at) : chunk;
        /* don't read past file end */
        if (at + want > w->file_size) want = (size_t)(w->file_size - at);
        if (want == 0) break;

        ssize_t got = pread(in_fd, buf, want, (off_t)at);
        if (got != (ssize_t)want) {
            w->err = errno ? errno : EIO;
            break;
        }
        ssize_t written = pwrite(out_fd, buf, want, (off_t)at);
        if (written == (ssize_t)want) {
            if (w->crc_buf) {
                for (size_t off = 0; off < want; off += PG_PIECE) {
                    uint64_t pidx = (at + off) / PG_PIECE;
                    if (pidx < w->n_pieces) {
                        size_t plen = (at + off + PG_PIECE <= w->file_size) ? PG_PIECE : (size_t)(w->file_size - at - off);
                        w->crc_buf[pidx] = pg_crc32c(buf + off, plen);
                    }
                }
            }
            w->bytes_written += want;
            at += want;
        } else if (PF_BFS_BOUNDARY(errno) && want > PG_PIECE) {
            /* container boundary — fall back to 64 KB pieces */
            for (size_t off = 0; off < want && !w->err; off += PG_PIECE) {
                uint64_t piece_off = at + off;
                if (piece_off >= w->file_size) break;
                size_t plen = (piece_off + PG_PIECE <= w->file_size) ? PG_PIECE : (size_t)(w->file_size - piece_off);
                ssize_t pw = pwrite(out_fd, buf + off, plen, (off_t)piece_off);
                uint64_t pidx = piece_off / PG_PIECE;
                if (pw != (ssize_t)plen && out_direct && (pw >= 0 || PF_BFS_BOUNDARY(errno))) {
                    /* 0.43: a single piece the O_DIRECT fd refuses, once more through a plain one. With
                     * O_DIRECT (0.32 on) the first refusal was always the first piece of the 16 MB chunk
                     * that crossed into the tail, up to 255 pieces too soon. */
                    int keep = errno;
                    if (plain_fd < 0 && !plain_tried) {
                        plain_tried = 1;
                        plain_fd = open(w->staging, O_WRONLY);
                    }
                    if (plain_fd >= 0) pw = pwrite(plain_fd, buf + off, plen, (off_t)piece_off);
                    if (pw != (ssize_t)plen && pw >= 0) errno = keep;
                }
                if (pw == (ssize_t)plen) {
                    if (w->crc_buf && pidx < w->n_pieces) w->crc_buf[pidx] = pg_crc32c(buf + off, plen);
                    w->bytes_written += plen;
                } else if (PF_BFS_BOUNDARY(errno)) {
                    if (!w->tail_start) w->tail_start = pidx;
                    if (w->crc_buf && pidx < w->n_pieces) w->crc_buf[pidx] = pg_crc32c(buf + off, plen);
                } else {
                    w->err = errno ? errno : EIO;
                }
            }
            at += want;
        } else {
            w->err = errno ? errno : EIO;
            break;
        }
    }

    close(in_fd);
    close(out_fd);
    if (plain_fd >= 0) {
        fsync(plain_fd);
        close(plain_fd);
    }
    free(buf);
    return NULL;
}

static int pf_pwrite_into_bfs(const char *from, const char *staging, const char *stage_dir, uint64_t size) {
    uint64_t n_pieces = (size + PG_PIECE - 1) / PG_PIECE;
    uint32_t *crc_buf = NULL;
    char crc_path[1200];
    snprintf(crc_path, sizeof(crc_path), "%s/app.crc", stage_dir);
    struct stat crc_st;
    int has_crc = stat(crc_path, &crc_st) == 0 && (uint64_t)crc_st.st_size == n_pieces * 4;
    if (has_crc) crc_buf = calloc(n_pieces, sizeof(uint32_t));
    pf_pwrite_skip_start = 0;
    pg_fih_sc_tail_start = 0;                  /* 0.43: the install before this one left its own here */
    int piece0_written = 0;

    /* Step 1: piece 0 (FIH/SC head) — single-threaded, before workers */
    if (size >= PG_PIECE) {
        int in0 = open(from, O_RDONLY);
        int out0 = open(staging, O_WRONLY);
        if (in0 >= 0 && out0 >= 0) {
            uint8_t *p0 = NULL;
            if (posix_memalign((void **)&p0, PG_PIECE, PG_PIECE) == 0 && p0) {
                if (pread(in0, p0, PG_PIECE, 0) == PG_PIECE) {
                    ssize_t w = pwrite(out0, p0, PG_PIECE, 0);
                    if (w == PG_PIECE) {
                        piece0_written = 1;
                        pg_say("  pwrite: piece 0 (FIH/SC head, 64 KB) written");
                    } else if (PF_BFS_BOUNDARY(errno)) {
                        pg_say("  pwrite: piece 0 errno %d — Sony will write FIH/SC head", errno);
                    } else {
                        pg_say("  pwrite: piece 0 error errno %d (%s)", errno, strerror(errno));
                    }
                    if (crc_buf) crc_buf[0] = pg_crc32c(p0, PG_PIECE);
                }
                free(p0);
            }
        }
        if (in0 >= 0) close(in0);
        if (out0 >= 0) close(out0);
    }

    /* Step 2: multi-threaded pwrite of PlayGo Chunk region (offset 65536 onwards) */
    int n_threads = PF_PWRITE_THREADS;
    uint64_t chunk_start = PG_PIECE;              /* after piece 0 */
    uint64_t chunk_total = size - chunk_start;
    /* align range boundaries to 4 MB (chunk size) for clean splits */
    uint64_t per_thread = (chunk_total / (uint64_t)n_threads) & ~((4u << 20) - 1);
    if (per_thread < (4u << 20)) per_thread = 4u << 20;

    pf_pw_work_t work[16];  /* max 16 threads */
    pthread_t threads[16];
    if (n_threads > 16) n_threads = 16;

    pg_say("  pwrite: %d threads, %.1f GB each, range 0x%llx..0x%llx",
           n_threads, (double)per_thread / 1073741824.0,
           (unsigned long long)chunk_start, (unsigned long long)size);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    for (int i = 0; i < n_threads; i++) {
        work[i].from = from;
        work[i].staging = staging;
        work[i].range_start = chunk_start + (uint64_t)i * per_thread;
        work[i].range_end = (i == n_threads - 1) ? size : work[i].range_start + per_thread;
        work[i].file_size = size;
        work[i].crc_buf = crc_buf;
        work[i].n_pieces = n_pieces;
        work[i].thread_id = i;
        work[i].err = 0;
        work[i].bytes_written = 0;
        work[i].tail_start = 0;
        pthread_create(&threads[i], NULL, pf_pw_worker, &work[i]);
    }

    for (int i = 0; i < n_threads; i++) {
        pthread_join(threads[i], NULL);
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (secs < 0.001) secs = 0.001;

    /* collect results */
    int err = 0;
    uint64_t total_written = piece0_written ? PG_PIECE : 0;
    for (int i = 0; i < n_threads; i++) {
        total_written += work[i].bytes_written;
        if (work[i].err && !err) {
            err = work[i].err;
            pg_say("  pwrite: thread %d failed at its range: errno %d (%s)", i, err, strerror(err));
        }
        if (work[i].tail_start && (!pf_pwrite_skip_start || work[i].tail_start < pf_pwrite_skip_start)) {
            pf_pwrite_skip_start = work[i].tail_start;
            pg_say("  pwrite: thread %d hit FIH/SC tail at piece %llu — Sony will write remaining pieces",
                   i, (unsigned long long)work[i].tail_start);
        }
    }

    /* fsync */
    if (!err) {
        int sync_fd = open(staging, O_WRONLY);
        if (sync_fd >= 0) { fsync(sync_fd); close(sync_fd); }
    }

    /* write app.crc */
    if (!err && crc_buf && has_crc) {
        int werr = pg_write_all(crc_path, (const uint8_t *)crc_buf, n_pieces * sizeof(uint32_t));
        if (werr) pg_say("  app.crc write failed: %s", strerror(werr));
    }

    if (!err) {
        pg_say("  pwrite: %.1f GB in %.1f s (%.0f MB/s), %d threads, %llu CRC32C values, %llu pieces written%s",
               (double)size / 1073741824.0, secs, (double)total_written / secs / 1048576.0,
               n_threads, (unsigned long long)(crc_buf ? n_pieces : 0),
               (unsigned long long)(total_written / PG_PIECE),
               pf_pwrite_skip_start ? " (FIH/SC tail left for Sony)" : " (all pieces)");
    }

    free(crc_buf);
    return err;
}

/* ---- the move: the pkg onto the staging file, and every piece marked in ---- */
static int pf_copy(const char *from, const char *to, uint64_t size) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY);
    size_t chunk = 16u << 20;
    uint8_t *buf = malloc(chunk);
    int err = in < 0 || out < 0 || !buf ? (errno ? errno : ENOMEM) : 0;
    uint64_t at = 0;
    while (!err && at < size) {
        size_t want = size - at < chunk ? (size_t)(size - at) : chunk;
        ssize_t got = pread(in, buf, want, (off_t)at);
        if (got != (ssize_t)want || pwrite(out, buf, want, (off_t)at) != (ssize_t)want) {
            err = errno ? errno : EIO;
            break;
        }
        at += want;
        pf_detail((uint32_t)(at * 100 / size));
    }
    if (!err && fsync(out) < 0) err = errno ? errno : EIO;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    free(buf);
    return err;
}

typedef struct {
    char source[1200], real[1200], staging[1100], stage_dir[1000];
    int is_link, stand_in, renamed, copied, linked;
} pf_move_t;

/* ---- 0.20: the M.2's pkg, stood in for on the internal drive ----
 * Sony's installer refuses a source on the M.2 (0x80b2150f, 2026-10-31), and a link in /data doesn't hold
 * (0.19: the helper's symlink() answered 0 and nothing was there; /data is a nullfs mount). The installer
 * reads a pkg's header and tables (its first and last bytes) when it is asked; the download is paused a
 * second or two later, and the M.2's file then replaces the staging file whole. So the internal drive
 * gets a stand-in: a sparse file of the pkg's size holding its first and last pf_stand_pin bytes, and
 * beside it <name>.m2, the M.2 file's path. */
static uint64_t pf_stand_pin = 64ull << 20;            /* the tail kept; tests make it small */
static uint64_t pf_stand_head = 256ull << 20;          /* 0.22: the head kept: Sony copies from the start and checks
                                                           what it copies (0.21 unpaused: it stopped at 64 MB, "can't install") */

static void pf_m2_note(const char *path, char *out, size_t size) {
    snprintf(out, size, "%s.m2", path);
}

/* 1 and the M.2 file's path when path is a stand-in, else 0 */
static int pf_stand_in_for(const char *path, char *real, size_t size) {
    char note[1300];
    pf_m2_note(path, note, sizeof(note));
    size_t len = 0;
    uint8_t *d = pg_read_all(note, &len);
    if (!d) return 0;
    size_t n = len < size - 1 ? len : size - 1;
    memcpy(real, d, n);
    real[n] = '\0';
    real[strcspn(real, "\r\n")] = '\0';
    free(d);
    return real[0] == '/';
}

/* receiver/pkg_stream.c's "llink" in the app: the stand-in for m2 at path. 0 or an errno */
int playgo_stand_in(const char *m2, const char *path) {
    struct stat st;
    if (stat(m2, &st) < 0) return errno ? errno : ENOENT;
    uint64_t size = (uint64_t)st.st_size;
    int in = open(m2, O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    size_t chunk = 16u << 20;
    uint8_t *buf = malloc(chunk);
    int err = in < 0 || out < 0 || !buf ? (errno ? errno : ENOMEM) : 0;
    if (!err && ftruncate(out, (off_t)size) < 0) err = errno ? errno : EIO;
    uint64_t head = size < pf_stand_head ? size : pf_stand_head;
    uint64_t tail_from = size > pf_stand_pin && size - pf_stand_pin > head ? size - pf_stand_pin : head;
    uint64_t written = 0;
    for (int part = 0; part < 2 && !err; part++) {
        uint64_t at = part ? tail_from : 0, end = part ? size : head;
        while (!err && at < end) {
            size_t want = end - at < chunk ? (size_t)(end - at) : chunk;
            if (pread(in, buf, want, (off_t)at) != (ssize_t)want || pwrite(out, buf, want, (off_t)at) != (ssize_t)want)
                err = errno ? errno : EIO;
            at += want;
            written += want;
        }
    }
    if (!err && fsync(out) < 0) err = errno ? errno : EIO;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    free(buf);
    if (!err) {
        char note[1300];
        pf_m2_note(path, note, sizeof(note));
        int fd = open(note, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        size_t n = strlen(m2);
        if (fd < 0 || write(fd, m2, n) != (ssize_t)n) err = errno ? errno : EIO;
        if (fd >= 0) close(fd);
    }
    if (err) unlink(path);
    struct stat made;
    long long blocks = stat(path, &made) == 0 ? (long long)made.st_blocks : -1;
    pg_say("  stand-in %s for %s: %.1f GB, %.0f MB written (its first %llu and last %llu MB), %lld blocks on the drive%s%s", path,
           m2, (double)size / 1073741824.0, (double)written / 1048576.0, (unsigned long long)(pf_stand_head >> 20),
           (unsigned long long)(pf_stand_pin >> 20), blocks,
           err ? ": " : "", err ? strerror(err) : "");
    return err;
}

static int pf_move(const pf_task_t *task, pf_move_t *m) {
    memset(m, 0, sizeof(*m));
    snprintf(m->source, sizeof(m->source), "%s%s", pg_root, task->t.url);
    struct stat ls;
    if (lstat(m->source, &ls) < 0) {
        pf_set(PF_MOVING, 0, "the pkg isn't at %s any more (%s)", task->t.url, strerror(errno));
        return -1;
    }
    if (pf_stand_in_for(m->source, m->real, sizeof(m->real))) {
        m->stand_in = 1;                                /* 0.20: the M.2's pkg, stood in for in /data */
    } else if (S_ISLNK(ls.st_mode)) {                   /* the M.2's copy, linked into /data (receiver 84's llink) */
        ssize_t n = pf_readlink(m->source, m->real, sizeof(m->real) - 1);
        if (n <= 0) {
            pg_say("  the link %s couldn't be read (%s)", m->source, strerror(errno));
            return -1;
        }
        m->real[n] = '\0';
        m->is_link = 1;
    } else {
        snprintf(m->real, sizeof(m->real), "%s", m->source);
    }
    /* 0.54: search app/ and addcont/ — DLC/addcont pkgs stage under addcont/, not app/ */
    static const char *const roots[] = {
        "/user/playgo/app",     "/mnt/ext1/user/playgo/app",
        "/user/playgo/addcont", "/mnt/ext1/user/playgo/addcont"
    };
    struct stat st_stage, st_real;
    int found = 0;
    for (size_t k = 0; k < sizeof(roots) / sizeof(*roots) && !found; k++) {
        /* 0.22: the task's own drive first; 0.54: app before addcont on each drive */
        size_t i;
        if (task->m2) {
            static const size_t m2_order[] = {1, 3, 0, 2};  /* M.2 app, M.2 addcont, int app, int addcont */
            i = m2_order[k];
        } else {
            static const size_t int_order[] = {0, 2, 1, 3};  /* int app, int addcont, M.2 app, M.2 addcont */
            i = int_order[k];
        }
        snprintf(m->stage_dir, sizeof(m->stage_dir), "%s%s/%s/00", pg_root, roots[i], task->t.cid);
        snprintf(m->staging, sizeof(m->staging), "%s/app.pkg", m->stage_dir);
        found = stat(m->staging, &st_stage) == 0;
    }
    if (!found) {
        pg_say("  no staging file for %s in /user/playgo/app or /mnt/ext1/user/playgo/app"
               " or /user/playgo/addcont or /mnt/ext1/user/playgo/addcont", task->t.cid);
        return -1;
    }
    /* 0.23: log the staging directory contents so we can see what Sony put beside app.pkg */
    {
        DIR *sd = opendir(m->stage_dir);
        if (sd) {
            pg_say("  staging dir %s contents:", m->stage_dir);
            struct dirent *de;
            while ((de = readdir(sd)) != NULL) {
                if (de->d_name[0] == '.' && (!de->d_name[1] || (de->d_name[1] == '.' && !de->d_name[2]))) continue;
                char de_path[1200];
                struct stat de_st;
                snprintf(de_path, sizeof(de_path), "%s/%s", m->stage_dir, de->d_name);
                if (stat(de_path, &de_st) == 0)
                    pg_say("    %s  %lld bytes", de->d_name, (long long)de_st.st_size);
                else
                    pg_say("    %s  (stat failed)", de->d_name);
            }
            closedir(sd);
        }
    }
    /* 0.23: PS5-native FIH pkgs (\x7FFIH) are bigger than their staging file: the outer pkg includes
     * supplemental info (app.si, a ZIP archive) after the game data. Sony strips it on install setup.
     * When the source is FIH and bigger than the staging/task size, truncate it to match: the tail
     * is already in app.si, and the truncated file is what Sony's staging file will be. */
    if (stat(m->real, &st_real) < 0) { pg_say("  source %s: %s", m->real, strerror(errno)); return -1; }
    if ((uint64_t)st_real.st_size > task->t.total && (uint64_t)st_stage.st_size == task->t.total) {
        int fih_fd = open(m->real, O_RDONLY);
        uint8_t fih_magic[4] = {0};
        int is_fih = fih_fd >= 0 && read(fih_fd, fih_magic, 4) == 4 &&
                     fih_magic[0] == 0x7f && fih_magic[1] == 'F' && fih_magic[2] == 'I' && fih_magic[3] == 'H';
        if (fih_fd >= 0) close(fih_fd);
        if (is_fih) {
            uint64_t tail = (uint64_t)st_real.st_size - task->t.total;
            if (truncate(m->real, (off_t)task->t.total) == 0) {
                pg_say("  PS5-native pkg: truncated %s from %lld to %llu bytes (removed %.1f MB app.si tail)",
                       m->real, (long long)st_real.st_size, (unsigned long long)task->t.total, (double)tail / 1048576.0);
                st_real.st_size = (off_t)task->t.total;
            } else {
                pg_say("  PS5-native pkg: truncate %s failed: %s", m->real, strerror(errno));
            }
        }
    }
    if (stat(m->real, &st_real) < 0 || (uint64_t)st_real.st_size != task->t.total ||
        (uint64_t)st_stage.st_size != task->t.total) {
        pg_say("  sizes differ (pkg %lld, staging %lld, task %llu): left alone", (long long)st_real.st_size,
               (long long)st_stage.st_size, (unsigned long long)task->t.total);
        return -1;
    }
    char pbm[1100], backup[1100];
    snprintf(pbm, sizeof(pbm), "%s/app.pbm", m->stage_dir);
    snprintf(backup, sizeof(backup), "%s/app.pbm.backup", m->stage_dir);
    if (pg_map(pbm, task->t.total, 0) || pg_map(backup, task->t.total, 0)) return -1;      /* the layout known, before anything moves */
    pg_map_keep(pbm, 0);
    pg_map_keep(backup, 0);

    /* 0.25: PS5 FIH packages: pwrite into Sony's existing BFS container inode instead of rename.
     * rename() destroys the BFS container inode (replaces it with a plain file inode), causing
     * EOPNOTSUPP / 0x80b21101 on resume. pwrite() preserves the inode and its BFS container bindings
     * (FIH/SC + PlayGo Chunk) set up by DbgInstall, so prepromote succeeds. */
    {
        int fih_fd = open(m->real, O_RDONLY);
        uint8_t fih_m[4] = {0};
        int is_fih = fih_fd >= 0 && read(fih_fd, fih_m, 4) == 4 &&
                     fih_m[0] == 0x7f && fih_m[1] == 'F' && fih_m[2] == 'I' && fih_m[3] == 'H';
        if (fih_fd >= 0) close(fih_fd);
        if (is_fih) {
            pg_say("  PS5 FIH: pwrite into existing BFS container (preserving DbgInstall bindings)");
            pf_set(PF_MOVING, 0, "PS5 FIH: writing %.1f GB into Sony's BFS container (%s)",
                   (double)task->t.total / 1073741824.0, m->staging);
            int err = pf_pwrite_into_bfs(m->real, m->staging, m->stage_dir, task->t.total);
            if (err) {
                pg_say("  pwrite into BFS container failed: %s", strerror(err));
                pg_map_keep(pbm, 1);
                pg_map_keep(backup, 1);
                return -1;
            }
            m->copied = 1;
            /* fill pieces we wrote; leave FIH/SC tail pieces (if any) for Sony.
             * pf_pwrite_skip_start: 0 = we wrote everything (fill_mode=1),
             * >0 = first piece of FIH/SC tail that got EINVAL. Use fill_mode=2
             * with pg_fih_sc_tail_start set so pg_map marks only our pieces. */
            int fih_fill = 1;
            if (pf_pwrite_skip_start > 0) {
                pg_fih_sc_tail_start = pf_pwrite_skip_start;
                fih_fill = 2;  /* partial: skip piece 0 + tail pieces */
                pg_say("  piecemap: filling pieces 1..%llu, leaving 0 + %llu..%llu for Sony",
                       (unsigned long long)(pf_pwrite_skip_start - 1),
                       (unsigned long long)pf_pwrite_skip_start,
                       (unsigned long long)((task->t.total + PG_PIECE - 1) / PG_PIECE - 1));
            }
            if (pg_map(pbm, task->t.total, fih_fill) || pg_map(backup, task->t.total, fih_fill)) {
                pg_map_keep(pbm, 1);
                pg_map_keep(backup, 1);
                return -1;
            }
            return 0;
        }
    }

    /* 0.21: a rename is tried, and a copy follows when the drives differ (EXDEV). The app's st_dev can't
     * tell them apart: 0.20 took the M.2's file and /user/playgo for one drive (the sandbox's mounts). */
    (void)st_real.st_dev;
    int same = 1;
    m->linked = 0;
#ifdef PLAYGO_TEST
    if (pf_test_copy) same = 0;
#endif
    if (same) {
        int renamed;
#ifdef PLAYGO_TEST
        if (pf_test_exdev) renamed = -1, errno = EXDEV;
        else
#endif
        renamed = rename(m->real, m->staging);
        if (renamed < 0) {
            if (errno != EXDEV) {
                pg_say("  rename %s -> %s failed: %s", m->real, m->staging, strerror(errno));
                return -1;
            }
            pg_say("  %s and the staging file are on different drives: copying", m->real);
            same = 0;
        }
    }
    if (same) {
        pf_set(PF_MOVING, 0, "moved the pkg onto Sony's staging file (%s, %.1f GB: a rename, nothing copied)", m->staging,
               (double)task->t.total / 1073741824.0);
        m->renamed = 1;
        if (m->is_link || m->stand_in) unlink(m->source);
        if (m->stand_in) {
            char note[1300];
            pf_m2_note(m->source, note, sizeof(note));
            unlink(note);
        }
        /* 0.24: compute CRC32C values for app.crc.
         * PDB files (d0.pdb/d1.pdb) are NOT modified — packageDigest comes from PKG metadata. */
        pg_fill_crc(m->staging, m->stage_dir, task->t.total);
        /* 0.24: PS5 FIH prepromote needs the source file at its original path.
         * After rename moved it to staging, create a sparse shadow at m->real with:
         *   - first 40 MB from staging (covers the 35.9 MB FIH/SC region)
         *   - app.si tail at offset originalFileSize (restores original untruncated size)
         * Total write: ~45 MB at M.2 speed (~25 ms). Without this, prepromote returns 0x80b21101. */
        {
            char si_path[1200];
            snprintf(si_path, sizeof(si_path), "%s/app.si", m->stage_dir);
            struct stat si_st;
            int has_si = stat(si_path, &si_st) == 0 && si_st.st_size > 0;
            /* 0.24: shadow file with FIH/SC head (first 64 KB) + FIH/SC tail (last ~36 MB)
             * + app.si at the original FIH offset. The middle is a sparse hole — Sony only
             * reads piece 0 and the tail pieces (the ones we left as "not in" in the piecemap). */
#define PF_FIH_SC_TAIL_SIZE 35913728u  /* from klog: BfsContainerCreate capacity - 65536 head */
            int src_fd = open(m->staging, O_RDONLY);
            int dst_fd = open(m->real, O_WRONLY | O_CREAT | O_TRUNC, 0777);
            if (src_fd >= 0 && dst_fd >= 0) {
                /* 1. write first 64 KB (piece 0 = FIH/SC head) */
                uint8_t *head = malloc(PG_PIECE);
                if (head) {
                    ssize_t rd = read(src_fd, head, PG_PIECE);
                    if (rd == PG_PIECE) {
                        write(dst_fd, head, PG_PIECE);
                        pg_say("  shadow: wrote 64 KB head (piece 0)");
                    }
                    free(head);
                }
                /* 2. write FIH/SC tail (last ~36 MB of app.pkg) */
                uint64_t tail_offset = task->t.total - PF_FIH_SC_TAIL_SIZE;
                uint8_t *tail = malloc(PF_FIH_SC_TAIL_SIZE);
                if (tail) {
                    lseek(src_fd, (off_t)tail_offset, SEEK_SET);
                    size_t tail_read = 0;
                    while (tail_read < PF_FIH_SC_TAIL_SIZE) {
                        ssize_t rd = read(src_fd, tail + tail_read, PF_FIH_SC_TAIL_SIZE - tail_read);
                        if (rd <= 0) break;
                        tail_read += (size_t)rd;
                    }
                    if (tail_read == PF_FIH_SC_TAIL_SIZE) {
                        lseek(dst_fd, (off_t)tail_offset, SEEK_SET);
                        write(dst_fd, tail, PF_FIH_SC_TAIL_SIZE);
                        pg_say("  shadow: wrote %.1f MB tail at offset %llu",
                               (double)PF_FIH_SC_TAIL_SIZE / 1048576.0, (unsigned long long)tail_offset);
                    }
                    free(tail);
                }
                /* 3. append app.si at originalFileSize (restores the original FIH pkg size) */
                if (has_si) {
                    lseek(dst_fd, (off_t)task->t.total, SEEK_SET);
                    int si_fd = open(si_path, O_RDONLY);
                    if (si_fd >= 0) {
                        uint8_t *si_buf = malloc((size_t)si_st.st_size);
                        if (si_buf) {
                            ssize_t srd = read(si_fd, si_buf, (size_t)si_st.st_size);
                            if (srd == (ssize_t)si_st.st_size) {
                                write(dst_fd, si_buf, (size_t)si_st.st_size);
                                pg_say("  shadow: appended %.1f MB app.si at offset %llu",
                                       (double)si_st.st_size / 1048576.0, (unsigned long long)task->t.total);
                            }
                            free(si_buf);
                        }
                        close(si_fd);
                    }
                }
                m->linked = 1;  /* remember to clean up shadow after install */
                pg_say("  shadow file at %s ready for prepromote (64 KB head + %.1f MB tail + %.1f MB app.si)",
                       m->real, (double)PF_FIH_SC_TAIL_SIZE / 1048576.0, (double)si_st.st_size / 1048576.0);
            } else {
                pg_say("  shadow: can't create (%s src, %s dst)",
                       src_fd < 0 ? strerror(errno) : "ok", dst_fd < 0 ? strerror(errno) : "ok");
            }
            if (src_fd >= 0) close(src_fd);
            if (dst_fd >= 0) close(dst_fd);
        }
    } else {
        pf_set(PF_MOVING, 0, "copying the pkg onto Sony's staging file on the other drive (%s, %.1f GB at the drive's speed)",
               m->staging, (double)task->t.total / 1073741824.0);
        int err = pf_copy(m->real, m->staging, task->t.total);   /* the same bytes Sony would put there: nothing to undo */
        if (err) {
            pg_say("  copy %s -> %s failed: %s", m->real, m->staging, strerror(err));
            return -1;
        }
        m->copied = 1;
        /* CRC32C + SHA-256 + PDB update all in one pass */
        pg_fill_crc(m->staging, m->stage_dir, task->t.total);
    }
    /* 0.24: for PS5 FIH pkgs (app.crc exists), use fill=2 to skip FIH/SC head+tail pieces.
     * This lets Sony copy just the ~36 MB FIH/SC pieces itself, triggering the BFS container
     * binds that prepromote requires. Without this, prepromote fails with 0x80b21101. */
    int fill_mode = 1;
    pg_fih_sc_tail_start = 0;                  /* 0.43: the whole pkg is there: nothing "not written" from an earlier install */
    {
        char crc_check[1200];
        struct stat crc_check_st;
        snprintf(crc_check, sizeof(crc_check), "%s/app.crc", m->stage_dir);
        if (stat(crc_check, &crc_check_st) == 0) fill_mode = 2;
    }
    if (pg_map(pbm, task->t.total, fill_mode) || pg_map(backup, task->t.total, fill_mode)) {
        pg_map_keep(pbm, 1);
        pg_map_keep(backup, 1);
        if (m->renamed && rename(m->staging, m->real) == 0) {
            m->renamed = 0;
            if (m->is_link && pf_symlink(m->real, m->source) < 0) pg_say("  the link %s wasn't made again", m->source);
            pg_say("  the pkg moved back to %s", m->real);
        }
        return -1;
    }
    return 0;
}

/* 0.20: Sony's own copy is to go on from a stand-in: the whole pkg into it first, or the game gets its zeros */
static int pf_make_whole(const char *uri, uint64_t size) {
    char source[1200], real[1200];
    snprintf(source, sizeof(source), "%s%s", pg_root, uri);
    if (!pf_stand_in_for(source, real, sizeof(real))) return 0;
    pf_set(PF_MOVING, 0, "filling the stand-in with the whole pkg from the M.2 (%.1f GB), so Sony's own install copies "
           "the real bytes", (double)size / 1073741824.0);
    int err = pf_copy(real, source, size);
    pg_say("  the stand-in %s: %s", source, err ? strerror(err) : "whole now");
    if (!err) {
        char note[1300];
        pf_m2_note(source, note, sizeof(note));
        unlink(note);                                  /* an ordinary pkg now; the M.2's copy stays until the end */
    }
    return err;
}

static void pf_forget_saves(const pf_move_t *m) {
    char path[1200];
    snprintf(path, sizeof(path), "%s/app.pbm.pgsave", m->stage_dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/app.pbm.backup.pgsave", m->stage_dir);
    unlink(path);
}

/* the sender's pkg, once Sony has its own copy: gone (the link too, for the M.2's) */
static void pf_drop_source(const char *uri) {
    char source[1200], real[1200], note[1300];
    snprintf(source, sizeof(source), "%s%s", pg_root, uri);
    if (pf_stand_in_for(source, real, sizeof(real))) {       /* 0.20: the M.2's pkg and its stand-in */
        unlink(real);
        unlink(source);
        pf_m2_note(source, note, sizeof(note));
        unlink(note);
        return;
    }
    struct stat ls;
    if (lstat(source, &ls) < 0) return;
    if (S_ISLNK(ls.st_mode)) {
        ssize_t n = pf_readlink(source, real, sizeof(real) - 1);
        if (n > 0) {
            real[n] = '\0';
            unlink(real);
        }
    }
    unlink(source);
}

/* 1 when Sony has written the installed title's app.json, DLC's addcont/<tid>/<label>,
 * patch's patch/<tid>, or flexcont's flexcont/<cid> since the request */
static int pf_installed_cid(const char *cid, long since) {
    if (!cid || !*cid) return 0;
    char tid[32], path[900];
    pf_title_id(cid, tid, sizeof(tid));
    if (!tid[0]) return 0;
    static const char *const app_roots[] = {"/user/app", "/mnt/ext1/user/app"};
    for (size_t i = 0; i < sizeof(app_roots) / sizeof(*app_roots); i++) {
        struct stat st;
        snprintf(path, sizeof(path), "%s%s/%s/app.json", pg_root, app_roots[i], tid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
    }
    /* DLC / addcont: Content ID is XXNNNN-TTTTNNNNN_00-<16-char label> (label starts at offset 20) */
    if (strlen(cid) >= 36 && cid[6] == '-' && cid[16] == '_' && cid[19] == '-') {
        char label[32];
        snprintf(label, sizeof(label), "%.16s", cid + 20);
        static const char *const ac_roots[] = {"/user/addcont", "/mnt/ext1/user/addcont"};
        for (size_t i = 0; i < sizeof(ac_roots) / sizeof(*ac_roots); i++) {
            struct stat st;
            snprintf(path, sizeof(path), "%s%s/%s/%s/ac.pkg", pg_root, ac_roots[i], tid, label);
            if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
            snprintf(path, sizeof(path), "%s%s/%s/%s", pg_root, ac_roots[i], tid, label);
            if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
        }
    }
    /* Patch: /user/patch/<tid> or /mnt/ext1/user/patch/<tid> */
    static const char *const patch_roots[] = {"/user/patch", "/mnt/ext1/user/patch"};
    for (size_t i = 0; i < sizeof(patch_roots) / sizeof(*patch_roots); i++) {
        struct stat st;
        snprintf(path, sizeof(path), "%s%s/%s/patch.pkg", pg_root, patch_roots[i], tid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
        snprintf(path, sizeof(path), "%s%s/%s", pg_root, patch_roots[i], tid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
    }
    /* Flexcont: /user/flexcont/<cid> or /mnt/ext1/user/flexcont/<cid> */
    static const char *const flex_roots[] = {"/user/flexcont", "/mnt/ext1/user/flexcont"};
    for (size_t i = 0; i < sizeof(flex_roots) / sizeof(*flex_roots); i++) {
        struct stat st;
        snprintf(path, sizeof(path), "%s%s/%s/fgc.pkg", pg_root, flex_roots[i], cid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
        snprintf(path, sizeof(path), "%s%s/%s", pg_root, flex_roots[i], cid);
        if (stat(path, &st) == 0 && (long)st.st_mtime >= since - 60) return 1;
    }
    return 0;
}

static int pf_installed(const pf_task_t *task, long since) {
    return pf_installed_cid(task->t.cid, since);
}

/* forward declarations for fixes/pkg_cleanup.c (#included after pf_stream) */
static void pf_cleanup_after_install(const char *uri, const char *captured_m2_pkg,
                                     int installed_ok, int from_stream, const char *fail_reason);
static void pf_startup_sweep(void);
static void pf_note_stream_kind(const char *uri, int kind);

typedef struct {
    char uri[700], m2_pkg[700], cid[64];
    long since;
} pf_slow_watch_t;

static void *pf_slow_watch(void *arg) {
    pf_slow_watch_t *w = arg;
    for (long waited = 0; waited < 2 * 60 * 60; waited += 5) {
        usleep(PF_SECOND * 5);
        if (pf_installed_cid(w->cid, w->since)) {
            pg_say("cleanup: slow install of %s finished after %ld s — cleaning staging pkg", w->cid, waited + 5);
            pf_cleanup_after_install(w->uri, w->m2_pkg[0] ? w->m2_pkg : NULL, 1, 0, NULL);
            break;
        }
    }
    free(w);
    return NULL;
}

static void *pf_thread(void *arg) {
    (void)arg;
    int installed_ok = 0;    /* 0.42: set to 1 when pf_installed succeeds */
    char uri[700];
    pthread_mutex_lock(&pf_lock);
    snprintf(uri, sizeof(uri), "%s", pf.uri);
    long since = pf.asked_at;
    pthread_mutex_unlock(&pf_lock);
    const char *base = strrchr(uri, '/');
    base = base ? base + 1 : uri;
    time_t began = time(NULL);
    pf_task_t task;
    int fast = 0, id = -1, have = 0;
    char nullfs_mount_path[700] = "";       /* non-empty when we nullfs-mounted; unmount in end: */
    pf_move_t m;
    memset(&m, 0, sizeof(m));

    char base_cid[40] = "";
    if (strlen(base) >= 36 && base[6] == '-' && base[16] == '_' && base[19] == '-')
        snprintf(base_cid, sizeof(base_cid), "%.36s", base);

    pf_set(PF_WAIT_TASK, 0, "Sony's installer took %s: waiting for its download task", base);
    for (int i = 0; i < 240 && !have; i++) {
        have = pf_find_task(uri, since, &task) == 0;
        if (!have && base_cid[0] && i >= 2 && pf_installed_cid(base_cid, since)) {
            installed_ok = 1;
            pf_set(PF_DONE, 100, "installed %s (%s) in %ld s, Sony finished immediately", base, base_cid,
                   (long)(time(NULL) - began));
            goto end;
        }
        if (!have) usleep(PF_SECOND / 2);
    }
    if (!have) {
        pf_set(PF_FAILED, 0, "Sony's installer took %s, but no download task for it appeared in 2 minutes: look in "
               "Downloads", base);
        goto end;
    }
    pg_say("  task %s: %s, %llu of %llu bytes, phase %u, run %u", task.name, task.t.cid, (unsigned long long)task.t.done,
           (unsigned long long)task.t.total, task.t.phase, task.t.run);

    int running = pf_wait_run(&task, 1, 60);           /* its copy started (or it is done already: a small pkg) */
    if (running == 2) goto finishing;

    pf_bgft_load();
    int paused = 0;
    if (pf_pause && pf_resume) {
        pf_set(PF_PAUSING, 0, "pausing Sony's copy of %s (task %s)", base, task.name);
        long hex = strtol(task.name, NULL, 16), dec = strtol(task.name, NULL, 10);
        long ids[2] = {hex, dec};
        for (int k = 0; k < 2 && !paused; k++) {
            if (k == 1 && dec == hex) break;
            int rc = pf_pause((int)ids[k]);
            pg_say("  pause task %ld answered 0x%08x", ids[k], (unsigned)rc);
            if (rc == 0) {
                /* 0.26: never pf_resume() the hex ID inside this loop — that undoes our own
                 * pause. For FIH/DbgInstall tasks, pausing aborts the BGFT transfer
                 * (0x80b2100b), so run never reaches 0 cleanly. Wait for either run==0
                 * OR task.t.done to stop changing for 2 consecutive reads (DbgInstall
                 * setup has settled). If done still grows after 10s, re-pause once —
                 * by then DbgInstall is definitely finished. */
                id = (int)ids[k];
                uint64_t prev_done = UINT64_MAX;
                int settled = 0;
                for (int w = 0; w < 10 && !settled; w++) {
                    usleep(PF_SECOND);
                    if (pf_reread(&task) == 0) {
                        if (task.t.run == 0) {
                            pg_say("  task run=0 after %d s: cleanly paused", w + 1);
                            settled = 1;
                        } else if (task.t.done == prev_done) {
                            pg_say("  task done=%llu unchanged (run=%u): settled",
                                   (unsigned long long)task.t.done, task.t.run);
                            settled = 1;
                        } else {
                            pg_say("  task done=%llu (was %llu), run=%u: still moving",
                                   (unsigned long long)task.t.done, (unsigned long long)prev_done, task.t.run);
                            prev_done = task.t.done;
                        }
                    }
                }
                if (!settled) {
                    pg_say("  re-pausing task %ld (DbgInstall should be done by now)", ids[k]);
                    pf_pause(id);
                    usleep(PF_SECOND * 2);
                }
                paused = 1;
                pg_say("  pause settled (id %ld): proceeding to fast install", ids[k]);
                break;
            }
        }
    }
    if (!paused) {
        pf_set(PF_PAUSE_BY_HAND, 0, "pause the install of %s in Downloads (the receiver can't pause it itself): the rest "
               "happens on its own", base);
        int got = pf_wait_run(&task, 0, 30 * 60);
        if (got == 2) goto finishing;
        if (!got) {
            char source[1200], real[1200];
            snprintf(source, sizeof(source), "%s%s", pg_root, uri);
            if (pf_stand_in_for(source, real, sizeof(real)))
                pf_set(PF_FAILED, 0, "it wasn't paused in 30 minutes, and Sony is copying from the stand-in: delete this "
                       "install in the PS5's Downloads, then try again");
            else
                pf_set(PF_SLOW, 0, "it wasn't paused in 30 minutes: Sony's own install goes on at its speed");
            goto end;
        }
    }
    uint64_t last = UINT64_MAX;                          /* settled: the last pieces written before the pause are in */
    for (int i = 0; i < 20; i++) {
        usleep(PF_SECOND);
        if (pf_reread(&task) == 0 && task.t.done == last) break;
        last = task.t.done;
    }


    /* 0.23 fix: CRC zeroing removed — it corrupted PDB records (0x80b21143). With nullfs mount,
     * Sony reads real data from M.2, so CRC is correct and no patching is needed. */
    /* record the nullfs mount path for cleanup: if pf_stand_in_for detects a .m2 note,
     * the directory containing the source file was nullfs-mounted onto /user/data/... */
    {
        char m2_note[1300];
        snprintf(m2_note, sizeof(m2_note), "%s%s.m2", pg_root, uri);
        struct stat m2_st;
        if (stat(m2_note, &m2_st) == 0) {
            /* nullfs is active — record mount path for unmount in end: */
            char mount_dir[700];
            snprintf(mount_dir, sizeof(mount_dir), "%s%s", pg_root, uri);
            char *mslash = strrchr(mount_dir, '/');
            if (mslash && mslash != mount_dir) *mslash = '\0';
            /* /data/prospero-sender/install -> /user/data/prospero-sender/install */
            if (!strncmp(mount_dir, "/data/", 6))
                snprintf(nullfs_mount_path, sizeof(nullfs_mount_path), "/user%s", mount_dir);
            else
                snprintf(nullfs_mount_path, sizeof(nullfs_mount_path), "%s", mount_dir);
            pg_say("  nullfs mount detected: will unmount %s on completion", nullfs_mount_path);
        }
    }
    fast = pf_move(&task, &m) == 0;
    if (!fast) {
        pf_set(PF_MOVING, 0, "the pkg couldn't be moved onto Sony's staging file (playgo-report.txt says why): "
               "resuming Sony's own copy");
        /* when nullfs is active, Sony is already reading the whole real file from M.2 — don't
         * pf_make_whole, which would try to copy the M.2 file onto itself through the mount */
        if (!nullfs_mount_path[0] && pf_make_whole(uri, task.t.total)) {
            pf_set(PF_FAILED, 0, "the stand-in couldn't be filled from the M.2, so the install stays paused: delete it in "
                   "the PS5's Downloads");
            goto end;
        }
    }

    if (id >= 0) {
        pf_set(PF_RESUMING, 0, fast ? "every piece is in: resuming the install" : "resuming the install");
        int rc = pf_resume(id);
        pg_say("  resume task %d answered 0x%08x", id, (unsigned)rc);
        if (!pf_wait_run(&task, 1, 20)) id = -1;
    }
    if (id < 0) {
        pf_set(PF_RESUME_BY_HAND, 0, fast ? "resume the install of %s in Downloads: every piece is in, so it finishes at once"
                                          : "resume the install of %s in Downloads: it goes on at Sony's speed", base);
        if (!pf_wait_run(&task, 1, 60 * 60)) {
            pf_set(fast ? PF_FAILED : PF_SLOW, 0, "it wasn't resumed in an hour: it waits paused in Downloads");
            goto end;
        }
    }
    if (!fast) {
        /* 0.56: small DLCs (< 1 MB) finish in < 1 s after resume — wait briefly so we can clean up immediately */
        for (int s = 0; s < 10; s++) {
            if (pf_installed(&task, since)) {
                installed_ok = 1;
                pf_set(PF_DONE, 100, "installed %s (%s) in %ld s, Sony's own copy", base, task.t.cid, (long)(time(NULL) - began));
                goto end;
            }
            usleep(PF_SECOND / 2);
        }
        pf_set(PF_SLOW, 0, "Sony's own install of %s goes on at its speed (the fast way couldn't be taken)", base);
        /* 0.56: do NOT unmount nullfs while Sony is still copying; watch in background and clean up once installed */
        pf_slow_watch_t *w = calloc(1, sizeof(*w));
        if (w) {
            snprintf(w->uri, sizeof(w->uri), "%s", uri);
            snprintf(w->m2_pkg, sizeof(w->m2_pkg), "%s", m.real);
            snprintf(w->cid, sizeof(w->cid), "%s", task.t.cid);
            w->since = since;
            pthread_t wt;
            if (pthread_create(&wt, NULL, pf_slow_watch, w) == 0) pthread_detach(wt);
            else free(w);
        }
        pg_say("cleanup: leaving nullfs mount and pkg in place while Sony's own copy finishes (watching in background)");
        pthread_mutex_lock(&pf_lock);
        pf.running = 0;
        pthread_mutex_unlock(&pf_lock);
        return NULL;
    }
    pf_forget_saves(&m);

finishing:
    pf_set(PF_FINISHING, 0, "Sony is finishing the install of %s", base);
    for (unsigned s = 0; s < 15 * 60; s++) {
        if (pf_installed(&task, since)) {
            installed_ok = 1;
            pf_set(PF_DONE, 100, "installed %s (%s) in %ld s, %s", base, task.t.cid, (long)(time(NULL) - began),
                   m.renamed ? "the pkg itself became the game (no copy)" : m.copied ? "pwrite into BFS container"
                                                                                 : "Sony's own copy (it was done first)");
            goto end;
        }
        pf_detail(s);
        usleep(PF_SECOND);
    }
    pf_set(PF_FAILED, 0, "every piece is in, but Sony hasn't finished in 15 minutes: look in Downloads");

end:
    /* 0.42: cleanup via pf_cleanup_after_install (handles nullfs unmount, pkg deletion, notes) */
    pf_cleanup_after_install(uri, m.real[0] ? m.real : NULL, installed_ok, 0,
                             installed_ok ? NULL : "finst did not finish");
    pthread_mutex_lock(&pf_lock);
    pf.running = 0;
    pthread_mutex_unlock(&pf_lock);
    return NULL;
}

/* svc_port.c's "finst", after Sony's installer took uri: 0 (the fast install started) or EBUSY */
int playgo_fast_begin(const char *uri, long asked_at) {
    pthread_mutex_lock(&pf_lock);
    if (pf.running) {
        pthread_mutex_unlock(&pf_lock);
        return EBUSY;
    }
    memset(&pf, 0, sizeof(pf));
    snprintf(pf.uri, sizeof(pf.uri), "%s", uri);
    pf.asked_at = asked_at;
    pf_note_stream_kind(uri, 0);           /* 0.43: a whole pkg now, should an aborted stream have left its note saying a stand-in */
    pf.running = 1;
    pf.state = PF_WAIT_TASK;
    snprintf(pf.message, sizeof(pf.message), "starting");
    pf_write_status();
    pthread_mutex_unlock(&pf_lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, pf_thread, NULL) != 0) {
        pthread_mutex_lock(&pf_lock);
        pf.running = 0;
        pthread_mutex_unlock(&pf_lock);
        return EAGAIN;
    }
    pthread_detach(thread);
    return 0;
}

/* svc_port.c's "fstat": the state and its detail for uri (PF_NONE: nothing asked for it) */
int playgo_fast_status(const char *uri, uint32_t *state, uint32_t *detail) {
    pthread_mutex_lock(&pf_lock);
    int mine = !strcmp(pf.uri, uri);
    *state = mine ? pf.state : PF_NONE;
    *detail = mine ? pf.detail : 0;
    pthread_mutex_unlock(&pf_lock);
    return 0;
}

/* ==== 0.33: direct-to-app.pkg streaming API ====
 * Instead of writing the full PKG to M.2 staging, then pwriting from M.2 to app.pkg,
 * the sender streams the PlayGo Chunk body directly into app.pkg over the network.
 *
 * Protocol:
 *   1. Sender sends FIH head (64KB) + tail (~128MB) + app.si → sparse staging file on M.2
 *   2. Receiver installs it (BGFT → DbgInstall → containers bound → pause)
 *   3. Sender streams PlayGo Chunk data → receiver pwrites into app.pkg at offset >= 65536
 *   4. Receiver fills piecemaps + app.crc → resume → installed
 *
 * API (called from svc_port.c):
 *   playgo_stream_open(uri, asked_at)  — install, pause, open app.pkg for pwrite
 *   playgo_stream_write(data, len, off) — pwrite chunk + inline CRC32C
 *   playgo_stream_finish()              — write app.crc, fill piecemaps, resume
 *   playgo_stream_abort()               — resume without filling, cleanup
 */

/* ---- staging container probe (receiver.conf "staging_probe = 1") ---- */

#define SPROBE_CONTAINER_SIZE  0x4000000ULL   /* 64 MB */
#define SPROBE_SKIP            0x10000ULL     /* 64 KB boundary piece */
#define SPROBE_CHUNK           (4 * 1024 * 1024)
#define SPROBE_CONTAINERS      16             /* per thread: 16 × 64MB = 1 GB */
#define SPROBE_MAX_THREADS     8

typedef struct {
    int id, nthreads, write_fd, read_fd;
    off_t file_size;
    uint64_t bytes_written;
    double elapsed_s;
    int error, boundary_hits;
} sprobe_thr_t;

static volatile int sprobe_go;

static double sprobe_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *sprobe_thread(void *arg) {
    sprobe_thr_t *r = (sprobe_thr_t *)arg;
    void *buf = NULL;
    posix_memalign(&buf, 65536, SPROBE_CHUNK);
    if (!buf) { r->error = ENOMEM; return NULL; }
    /* Fill buffer with pattern — BFS sparse regions may return 0 on pread,
     * so we write a known pattern instead of reading first. */
    memset(buf, 0xAA ^ r->id, SPROBE_CHUNK);

    while (!sprobe_go) usleep(100);
    double t0 = sprobe_now();
    uint64_t written = 0;
    int done = 0;

    for (int c = r->id; done < SPROBE_CONTAINERS; c += r->nthreads, done++) {
        off_t base = SPROBE_SKIP + (uint64_t)c * SPROBE_CONTAINER_SIZE;
        off_t ws = base + SPROBE_SKIP;
        off_t we = base + SPROBE_CONTAINER_SIZE;
        if (we > r->file_size) break;

        for (off_t pos = ws; pos < we; pos += SPROBE_CHUNK) {
            size_t chunk = SPROBE_CHUNK;
            if (pos + chunk > we) chunk = we - pos;
            ssize_t w = pwrite(r->write_fd, buf, chunk, pos);
            if (w <= 0) {
                if (errno == EINVAL || errno == 95 || errno == 45) { r->boundary_hits++; continue; }
                r->error = errno ? errno : 999;
                break;
            }
            written += w;
        }
        if (r->error) break;
    }

    double t1 = sprobe_now();
    free(buf);
    r->bytes_written = written;
    r->elapsed_s = t1 - t0;
    return NULL;
}

static double sprobe_run(int write_fd, int read_fd, off_t size, int nthreads, const char *label, int out_fd) {
    sprobe_go = 0;
    sprobe_thr_t results[SPROBE_MAX_THREADS];
    for (int i = 0; i < nthreads; i++) {
        memset(&results[i], 0, sizeof(sprobe_thr_t));
        results[i].id = i;
        results[i].nthreads = nthreads;
        results[i].write_fd = write_fd;
        results[i].read_fd = read_fd;
        results[i].file_size = size;
    }

    pthread_t threads[SPROBE_MAX_THREADS];
    for (int i = 0; i < nthreads; i++)
        pthread_create(&threads[i], NULL, sprobe_thread, &results[i]);
    usleep(50000);
    sprobe_go = 1;
    for (int i = 0; i < nthreads; i++)
        pthread_join(threads[i], NULL);

    double total = 0, maxe = 0;
    char line[256];
    int len = snprintf(line, sizeof(line), "\n  %s (%d threads):\n", label, nthreads);
    write(out_fd, line, len);

    for (int i = 0; i < nthreads; i++) {
        sprobe_thr_t *r = &results[i];
        double mbps = r->elapsed_s > 0 ? (r->bytes_written / (1024.0*1024.0)) / r->elapsed_s : 0;
        len = snprintf(line, sizeof(line), "    t%d: %.1f MB/s (%.0f MB, %d bh, err=%d)\n",
                       i, mbps, r->bytes_written/(1024.0*1024.0), r->boundary_hits, r->error);
        write(out_fd, line, len);
        total += r->bytes_written;
        if (r->elapsed_s > maxe) maxe = r->elapsed_s;
    }
    double agg = maxe > 0 ? (total / (1024.0*1024.0)) / maxe : 0;
    len = snprintf(line, sizeof(line), "    AGG: %.1f MB/s\n", agg);
    write(out_fd, line, len);
    return agg;
}

static void pf_run_staging_probe(int write_fd, int read_fd, off_t size) {
    pg_say("staging_probe: running container throughput test on wfd=%d rfd=%d (%.2f GB)", write_fd, read_fd, size/(1024.0*1024.0*1024.0));

    int out_fd = open("/data/prospero-sender/staging-probe.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) { pg_say("staging_probe: can't open output"); return; }

    char line[256];
    int len = snprintf(line, sizeof(line), "=== staging-probe (receiver) ===\nSize: %.2f GB\n",
                       size/(1024.0*1024.0*1024.0));
    write(out_fd, line, len);

    /* Writability check — O_DIRECT needs aligned buffer + block-sized writes */
    void *abuf = NULL;
    posix_memalign(&abuf, 65536, 65536);
    if (!abuf) { pg_say("staging_probe: alloc failed"); close(out_fd); return; }

    pread(read_fd, abuf, 65536, 0x20000);
    int ok = (pwrite(write_fd, abuf, 65536, 0x20000) == 65536);
    len = snprintf(line, sizeof(line), "Writable: %s (errno=%d, 64KB aligned)\n",
                   ok ? "YES" : "NO", ok ? 0 : errno);
    write(out_fd, line, len);
    if (!ok) {
        pg_say("staging_probe: NOT writable (errno=%d)", errno);
        free(abuf); close(out_fd); return;
    }

    /* Boundary check — 64KB aligned writes at container edges */
    int boundaries = 0;
    for (int c = 0; c < 5; c++) {
        off_t boff = SPROBE_SKIP + c * SPROBE_CONTAINER_SIZE;
        if (boff >= size) break;
        pread(read_fd, abuf, 65536, boff);
        int bnd = (pwrite(write_fd, abuf, 65536, boff) != 65536);
        if (bnd) boundaries++;
        len = snprintf(line, sizeof(line), "  boundary %d (0x%llx): %s (errno=%d)\n",
                       c, (long long)boff, bnd ? "BOUNDARY" : "writable", bnd ? errno : 0);
        write(out_fd, line, len);
    }
    len = snprintf(line, sizeof(line), "Boundaries: %d\n", boundaries);
    write(out_fd, line, len);
    free(abuf);

    /* Throughput */
    double s1 = sprobe_run(write_fd, read_fd, size, 1, "1 thread", out_fd);
    double s4 = sprobe_run(write_fd, read_fd, size, 4, "4 threads", out_fd);

    len = snprintf(line, sizeof(line), "\nSUMMARY: 1t=%.0f 4t=%.0f scale=%.2fx\n",
                   s1, s4, s1 > 0 ? s4/s1 : 0);
    write(out_fd, line, len);

    if (s4 > s1 * 1.3)
        len = snprintf(line, sizeof(line), ">>> CONTAINERS PARALLELIZE <<<\n");
    else
        len = snprintf(line, sizeof(line), "Containers do NOT parallelize.\n");
    write(out_fd, line, len);

    close(out_fd);
    pg_say("staging_probe: 1t=%.0f 4t=%.0f scale=%.1fx — results at /data/prospero-sender/staging-probe.txt",
           s1, s4, s1 > 0 ? s4/s1 : 0);
}

/* ---- end staging probe ---- */

typedef struct {
    int app_pkg_fd;                 /* app.pkg O_WRONLY | O_DIRECT */
    uint32_t *crc_buf;              /* CRC32C per piece */
    uint64_t n_pieces;
    uint64_t file_size;             /* originalFileSize (app.pkg size) */
    uint64_t bytes_written;
    uint64_t tail_start;            /* the lowest piece a write was refused at (0: none) */
    int task_id;                    /* BGFT task id for resume */
    char stage_dir[1000];
    char pkg_base[16];              /* "app" for games, "ac" for DLC */
    char crc_path[1200];
    char uri[700];
    pf_task_t task;
    int has_crc;
    int ready;                      /* 1 when pause settled + app.pkg fd open */
    struct timespec t0;
    /* 0.43 */
    int plain_tried, plain_ok, plain_fd;   /* app.pkg once more, without O_DIRECT: for single pieces */
    uint64_t refused, by_plain;     /* pieces refused; pieces that went in through the plain fd */
    /* stream verify v1 (0.45; sv_have and sv_tail are 0.43's "done" and "hdr_tail" under the stream-verify names) */
    uint8_t *sv_have;               /* a bit a piece: written into app.pkg by the stream, and not found bad since */
    uint8_t *sv_ok;                 /* a bit a piece: read back from the drive, its CRC32C the one its bytes had */
    uint64_t sv_tail;               /* the FIH/SC tail's first piece, from the pkg's header (0: not known) */
    uint64_t sv_write_failed;       /* body pieces a write failed or was refused for (each is written again or the install fails) */
    uint64_t sv_tail_skipped;       /* bytes that came for the tail: Sony's, never written by the stream */
    uint64_t sv_read_bytes, sv_rounds;
    char sv_pkg[1100];              /* app.pkg, to read back */
} pf_stream_t;

static pf_stream_t pf_stream;
static pthread_mutex_t pf_stream_lock = PTHREAD_MUTEX_INITIALIZER;
/* 0.43: who is in the stream. 0.42 had none of this: a chunk still being written while "dfin" closed
 * app.pkg and freed the CRC table wrote into freed memory, and two "dopen"s could both get in. */
static int pf_stream_opening;       /* pf_stream_lock: an open is under way */
static int pf_stream_closing;       /* a finish or an abort has begun: no new writes */
static int pf_stream_users;         /* writes in flight */
static long pf_stream_touched;      /* CLOCK_MONOTONIC s of the last write (or the open) */

#define PF_STREAM_IDLE_ABORT_S 900  /* a stream with no chunk for this long was left by its sender: aborted */
#define PF_STREAM_IDLE_TAKEN_S 60   /* ... and for this long, it makes way for a new "dopen" */
#define PF_STREAM_WATCH_S      (2 * 60 * 60)
static unsigned pf_stream_sony_wait_s = 120;   /* "dfin" waits this long for Sony to finish; then a thread watches on */
/* Sender Ultra's stand-in pkg holds the pkg's last 256 MB at least (and all of the FIH/SC tail): what the
 * stream didn't write can be left for Sony only from there on */
static uint64_t pf_standin_tail_bytes = 256ull << 20;
#ifdef PLAYGO_TEST
static uint64_t pf_test_refuse_from;        /* a write reaching past this byte is refused (EINVAL): the BFS container's end */
static uint64_t pf_test_direct_refuse_from; /* the same, for the O_DIRECT fd only */
static int pf_test_no_single;               /* the O_DIRECT fd refuses single pieces */
static int pf_test_no_plain;                /* there is no plain fd to fall back on */
#endif

static long pf_mono_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)t.tv_sec;
}

/* ==== stream verify v1 (2026-11-28; placed into 0.43's stream code for 0.45) ====
 * Nothing is marked in that isn't on the drive. The stream keeps a bit for every piece it wrote (0.43
 * had that), and now also reads every such piece back from the drive and compares its CRC32C with the
 * one its bytes had when they came. playgo_stream_verify ("dverify") lists what is missing or wrong so
 * the sender sends just that again; playgo_stream_finish runs the same check and aborts the install
 * (EILSEQ) if any body piece isn't written and read back right. 0.43 left pieces it hadn't written to
 * Sony when the stand-in pkg covered them; that is gone: the body is the stream's, all of it. */
#define SV_WINDOW (4u << 20)            /* read back this much at a time */
#define SV_THREADS 4
/* 0.50: the final read-back reads the file from one front, not in SV_THREADS separate parts. Measured on
 * the M.2 (m2-read-bench 0.1, 2026-11-29, game mode, one 16 GB file, O_DIRECT):
 *   readers each in their own part of the file (0.45-0.49):  4 x 4 MB 307-312 MB/s, 8 x 4 MB 252, 4 x 64 MB 297
 *   readers taking the file's pieces in turn:                1 x 4 MB 1403, 4 x 4 MB 1865, 2 x 64 MB 1875,
 *                                                            2 x 128 MB 1833, 4 x 64 MB 1178, 8 x 64 MB 678
 * So: SV_FINAL_THREADS readers take windows of SV_FINAL_WINDOW in turn from one cursor. */
#define SV_FINAL_WINDOW (64u << 20)
#define SV_FINAL_THREADS 2
#define SV_WRITE_FAIL_MAX 256           /* body pieces that may fail to write before chunks are refused (a dead drive) */
#ifdef PLAYGO_TEST
static uint64_t sv_test_refuse_from, sv_test_refuse_to;   /* pieces whose writes are refused (EINVAL)... */
static int sv_test_refuse_times;                          /* ...this many times (each piece write counts) */
static uint64_t sv_test_garble_piece;                     /* a piece that lands on the drive wrong, once */
static int sv_test_garble_armed;
static uint64_t sv_test_unreadable_piece;                 /* a piece the drive can't read back... */
static int sv_test_unreadable_times;                      /* ...this many times */
#endif

typedef struct { uint64_t off, len; } sv_range_t;

static uint64_t pg_mono_us_sv(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static int sv_bit(const uint8_t *m, uint64_t i) {
    return m ? (__atomic_load_n(&m[i / 8], __ATOMIC_RELAXED) >> (i % 8)) & 1 : 0;
}
static void sv_set(uint8_t *m, uint64_t i) {
    if (m) __atomic_fetch_or(&m[i / 8], (uint8_t)(1u << (i % 8)), __ATOMIC_RELAXED);
}
static void sv_clear(uint8_t *m, uint64_t i) {
    if (m) __atomic_fetch_and(&m[i / 8], (uint8_t)~(1u << (i % 8)), __ATOMIC_RELAXED);
}
/* bytes of piece p (the pkg's last piece may be short) */
static size_t sv_piece_len(uint64_t p) {
    uint64_t at = p * PG_PIECE;
    return at + PG_PIECE <= pf_stream.file_size ? PG_PIECE : (size_t)(pf_stream.file_size - at);
}

/* called once app.pkg is open: the bits, the tail's place, the path to read back.
 * header_from: a file that begins with the pkg's header (the sparse staging file; app.pkg itself may not have it yet). */
static void sv_begin(const char *app_pkg, const char *header_from) {
    size_t bytes = (size_t)((pf_stream.n_pieces + 7) / 8);
    pf_stream.sv_have = calloc(bytes ? bytes : 1, 1);
    pf_stream.sv_ok = calloc(bytes ? bytes : 1, 1);
    snprintf(pf_stream.sv_pkg, sizeof(pf_stream.sv_pkg), "%s", app_pkg);
    pf_stream.sv_tail = pg_fih_tail_from_header(app_pkg, pf_stream.file_size);
    if (!pf_stream.sv_tail && header_from) pf_stream.sv_tail = pg_fih_tail_from_header(header_from, pf_stream.file_size);
    if (pf_stream.sv_tail >= pf_stream.n_pieces) pf_stream.sv_tail = 0;
    pf_stream.sv_write_failed = pf_stream.sv_tail_skipped = pf_stream.sv_read_bytes = pf_stream.sv_rounds = 0;
    if (!pf_stream.sv_have || !pf_stream.sv_ok)
        pg_say("stream verify: no memory for the piece bits: this install can't be checked, so it isn't begun");
    else if (pf_stream.sv_tail)
        pg_say("stream verify: the body is pieces 1..%llu; the FIH/SC tail from piece %llu (the pkg's header) is Sony's",
               (unsigned long long)(pf_stream.sv_tail - 1), (unsigned long long)pf_stream.sv_tail);
    else
        pg_say("stream verify: no FIH header read: the tail is taken to begin where a write is first refused, as before");
}

static void sv_free(void) {
    free(pf_stream.sv_have);
    free(pf_stream.sv_ok);
    pf_stream.sv_have = pf_stream.sv_ok = NULL;
}

static void sv_live_start(void);          /* 0.46: the live read-back, below */

/* where the stream's part ends: the first piece that isn't its own */
static uint64_t sv_body_end(void) {
    if (pf_stream.sv_tail) return pf_stream.sv_tail;
    uint64_t seen = __atomic_load_n(&pf_stream.tail_start, __ATOMIC_RELAXED);
    return seen ? seen : pf_stream.n_pieces;
}

/* installed pkgs' cleanup (it needs pf_stream) */
#include "../fixes/pkg_cleanup.c"

static int pf_stream_abort_in(const char *why);

/* Phase 1+2: install the sparse staging file, pause BGFT, open app.pkg for streaming. pf_stream is this
 * call's alone (pf_stream_opening). 0, or an errno with the task resumed and nothing left open. */
static int pf_stream_open_in(const char *uri, long asked_at) {
    pg_say("stream: opening %s for direct-to-app.pkg streaming", uri);
    pf_note_stream_kind(uri, 1);            /* from now on the pkg at uri is known as a stand-in */

    /* wait for BGFT task to appear */
    pf_task_t task;
    int have = 0;
    for (int i = 0; i < 1200 && !have; i++) {      /* stream buffer v1: every 0.1 s (was 0.5) */
        have = pf_find_task(uri, asked_at, &task) == 0;
        if (!have) usleep(PF_SECOND / 10);
    }
    if (!have) {
        pg_say("stream: no BGFT task appeared for %s", uri);
        return ETIMEDOUT;
    }
    pg_say("stream: task %s: %s, %llu bytes", task.name, task.t.cid, (unsigned long long)task.t.total);

    /* wait for it to start running */
    int running = pf_wait_run(&task, 1, 60);
    if (running == 2) {
        pg_say("stream: task already finished");
        return EALREADY;
    }

    /* pause it (same settle logic as pf_thread v0.33) */
    pf_bgft_load();
    if (!pf_pause || !pf_resume) {
        pg_say("stream: no BGFT pause/resume available");
        return ENOTSUP;
    }

    long hex = strtol(task.name, NULL, 16);
    int rc = pf_pause((int)hex);
    pg_say("stream: pause task %ld answered 0x%08x", hex, (unsigned)rc);
    if (rc != 0) {
        pg_say("stream: pause failed");
        return EIO;
    }

    /* settle (stream buffer v1): looked at every 0.1 s; settled once the task has stopped, or its bytes done
     * haven't moved for a whole second (was: once a second, so 2 s every time) */
    uint64_t prev_done = UINT64_MAX;
    int settled = 0, still = 0;
    for (int w = 0; w < 100 && !settled; w++) {
        usleep(PF_SECOND / 10);
        if (pf_reread(&task) == 0) {
            if (task.t.run == 0) { settled = 1; break; }
            still = task.t.done == prev_done ? still + 1 : 0;
            if (still >= 20) { settled = 1; break; }      /* stream verify v1: 2 s again (1 s in stream buffer v1) */
            prev_done = task.t.done;
        }
    }
    if (!settled) { pf_pause((int)hex); usleep(PF_SECOND * 2); }
    pg_say("stream: pause settled");

    /* find staging directory: app (app.pkg), addcont (ac.pkg), patch (patch.pkg), flexcont (fgc.pkg)
     * across both internal (/user/playgo/...) and M.2 (/mnt/ext1/user/playgo/...) and slots /00, /01, or root */
    static const struct { const char *root; const char *base; } candidates[] = {
        {"/user/playgo/app",          "app"},
        {"/mnt/ext1/user/playgo/app", "app"},
        {"/user/playgo/addcont",          "ac"},
        {"/mnt/ext1/user/playgo/addcont", "ac"},
        {"/user/playgo/patch",          "patch"},
        {"/mnt/ext1/user/playgo/patch", "patch"},
        {"/user/playgo/flexcont",          "fgc"},
        {"/mnt/ext1/user/playgo/flexcont", "fgc"},
    };
    static const size_t m2_order[]  = {1, 3, 5, 7, 0, 2, 4, 6};
    static const size_t int_order[] = {0, 2, 4, 6, 1, 3, 5, 7};
    const size_t *order = task.m2 ? m2_order : int_order;
    int found = 0;
    pf_stream.pkg_base[0] = '\0';
    for (size_t k = 0; k < 8 && !found; k++) {
        size_t i = order[k];
        static const char *const subs[] = {"/00", "/01", ""};
        for (size_t s = 0; s < 3 && !found; s++) {
            snprintf(pf_stream.stage_dir, sizeof(pf_stream.stage_dir), "%s%s/%s%s",
                     pg_root, candidates[i].root, task.t.cid, subs[s]);
            char staging[1100];
            snprintf(staging, sizeof(staging), "%s/%s.pkg", pf_stream.stage_dir, candidates[i].base);
            struct stat st;
            if (stat(staging, &st) == 0) {
                snprintf(pf_stream.pkg_base, sizeof(pf_stream.pkg_base), "%s", candidates[i].base);
                found = 1;
            }
        }
    }
    if (!found) {
        pg_say("stream: no staging dir found for %s", task.t.cid);
        pf_resume((int)hex);
        return ENOENT;
    }

    /* open app.pkg / ac.pkg — 0.55: O_DIRECT off when receiver.conf says so (0.56: "dstream_direct = 0") (buffered pwrite
     * sustains ~1384 MB/s vs ~1050 with O_DIRECT on the M.2, per m2-sustain-0.1 benchmark) */
    char staging_pkg[1100];
    snprintf(staging_pkg, sizeof(staging_pkg), "%s/%s.pkg", pf_stream.stage_dir, pf_stream.pkg_base);
#ifndef O_DIRECT
#define O_DIRECT 0x00010000
#endif
    int open_flags = O_WRONLY;
    if (!pf_no_odirect) open_flags |= O_DIRECT;
    pf_stream.app_pkg_fd = open(staging_pkg, open_flags);
    if (pf_stream.app_pkg_fd < 0) pf_stream.app_pkg_fd = open(staging_pkg, O_WRONLY);
    if (pf_stream.app_pkg_fd < 0) {
        int err = errno ? errno : EIO;                     /* 0.42 answered whatever pf_resume left in errno */
        pg_say("stream: can't open app.pkg: %s", strerror(err));
        pf_resume((int)hex);
        return err;
    }

    pf_stream.file_size = task.t.total;
    pf_stream.n_pieces = (task.t.total + PG_PIECE - 1) / PG_PIECE;
    pf_stream.task_id = (int)hex;
    pf_stream.task = task;
    pf_stream.tail_start = 0;
    pf_stream.bytes_written = 0;

    /* staging probe: if receiver.conf has "staging_probe = 1", run the container
     * throughput benchmark now, before any real data arrives. The fd is open and
     * writable, the install is paused — this is the only window. */
    if (pf_staging_probe) {
        /* Use the receiver's own O_WRONLY fd (BFS containers reject O_RDWR).
         * Open a separate O_RDONLY fd for reads. The write fd is the stream's. */
        int read_fd = open(staging_pkg, O_RDONLY);
        if (read_fd >= 0) {
            pf_run_staging_probe(pf_stream.app_pkg_fd, read_fd, task.t.total);
            close(read_fd);
        } else {
            pg_say("staging_probe: can't open O_RDONLY: %s", strerror(errno));
        }
        pf_staging_probe = 0;
    }

    /* prepare CRC buffer (<base>.crc, falling back to app.crc) */
    snprintf(pf_stream.crc_path, sizeof(pf_stream.crc_path), "%s/%s.crc", pf_stream.stage_dir, pf_stream.pkg_base);
    struct stat crc_st;
    if (stat(pf_stream.crc_path, &crc_st) != 0 && strcmp(pf_stream.pkg_base, "app") != 0)
        snprintf(pf_stream.crc_path, sizeof(pf_stream.crc_path), "%s/app.crc", pf_stream.stage_dir);
    pf_stream.has_crc = stat(pf_stream.crc_path, &crc_st) == 0 &&
                         (uint64_t)crc_st.st_size == pf_stream.n_pieces * 4;
    /* stream verify v1: always (the read-back needs it), not only with an app.crc */
    pf_stream.crc_buf = calloc(pf_stream.n_pieces ? pf_stream.n_pieces : 1, sizeof(uint32_t));
    if (!pf_stream.crc_buf) {
        /* 0.42 went on without it and never wrote app.crc: Sony's values would not have been the pkg's */
        pg_say("stream: no memory for %llu CRC values (%.0f MB)", (unsigned long long)pf_stream.n_pieces,
               (double)pf_stream.n_pieces * 4.0 / 1048576.0);
        close(pf_stream.app_pkg_fd);
        pf_stream.app_pkg_fd = -1;
        pf_resume((int)hex);
        return ENOMEM;
    }
    if (pf_stream.has_crc) {
        /* pre-load existing CRC values so piece 0 (FIH/SC head) and any
         * pieces Sony already wrote before pause keep their valid CRC32C */
        /* 0.43: read here, whatever its size (pg_read_all stops at 16 MB: from a 262 GB pkg on, 0.42
         * loaded nothing and wrote piece 0's CRC back as 0) */
        size_t want = pf_stream.n_pieces * sizeof(uint32_t), have_crc = 0;
        int cfd = open(pf_stream.crc_path, O_RDONLY);
        while (cfd >= 0 && have_crc < want) {
            ssize_t got = pread(cfd, (uint8_t *)pf_stream.crc_buf + have_crc, want - have_crc, (off_t)have_crc);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            have_crc += (size_t)got;
        }
        if (cfd >= 0) close(cfd);
        if (have_crc == want)
            pg_say("stream: pre-loaded %llu CRC values from existing app.crc", (unsigned long long)pf_stream.n_pieces);
        else
            pg_say("stream: app.crc read only in part (%zu of %zu bytes): %s", have_crc, want, strerror(errno));
    }

    /* which pieces went in and read back right, and where the FIH/SC tail begins by the pkg's own header
     * (Sony's staging file has piece 0 once it has begun; else the sent stand-in's head) */
    {
        char sent[1200];
        snprintf(sent, sizeof(sent), "%s%s", pg_root, uri);
        sv_begin(staging_pkg, sent);
    }
    if (!pf_stream.sv_have || !pf_stream.sv_ok) {
        close(pf_stream.app_pkg_fd);
        pf_stream.app_pkg_fd = -1;
        free(pf_stream.crc_buf);
        pf_stream.crc_buf = NULL;
        sv_free();
        pf_resume((int)hex);
        return ENOMEM;
    }

    clock_gettime(CLOCK_MONOTONIC, &pf_stream.t0);
    /* 0.53: resolve DirectWrite and reset probe for this stream */
    pf_resolve_direct_write();
    pf_direct_write_probed = 0;
    pf_direct_write_ok = 0;

    pg_say("stream: ready for data — app.pkg fd %d, %llu pieces, O_DIRECT %s, staging %s",
           pf_stream.app_pkg_fd, (unsigned long long)pf_stream.n_pieces,
           (fcntl(pf_stream.app_pkg_fd, F_GETFL) & O_DIRECT) ? "yes" : "no",
           pf_stream.stage_dir);
    sv_live_start();                                       /* 0.46: nothing after this can fail */
    return 0;
}

static int pf_stream_open_now(const char *uri, long asked_at) {
    pthread_mutex_lock(&pf_stream_lock);
    int stale = pf_stream.ready && !pf_stream_closing &&
                pf_mono_s() - __atomic_load_n(&pf_stream_touched, __ATOMIC_RELAXED) > PF_STREAM_IDLE_TAKEN_S;
    pthread_mutex_unlock(&pf_stream_lock);
    if (stale) {
        pg_say("stream: %s has had no data for over %d s and another pkg is asked for: it is aborted", pf_stream.uri,
               PF_STREAM_IDLE_TAKEN_S);
        pf_stream_abort_in("its sender went away");
    }
    pthread_mutex_lock(&pf_stream_lock);
    if (pf_stream.ready || pf_stream_opening || pf_stream_closing) {
        pthread_mutex_unlock(&pf_stream_lock);
        pg_say("stream: %s: another stream is %s (EBUSY)", uri, pf_stream.ready ? "open" : "being opened or closed");
        return EBUSY;
    }
    pf_stream_opening = 1;
    memset(&pf_stream, 0, sizeof(pf_stream));
    pf_stream.app_pkg_fd = -1;
    snprintf(pf_stream.uri, sizeof(pf_stream.uri), "%s", uri);
    pthread_mutex_unlock(&pf_stream_lock);

    int err = pf_stream_open_in(uri, asked_at);

    pthread_mutex_lock(&pf_stream_lock);
    if (err) {
        if (pf_stream.app_pkg_fd >= 0) close(pf_stream.app_pkg_fd);
        pf_stream.app_pkg_fd = -1;
        free(pf_stream.crc_buf);
        sv_free();
        pf_stream.crc_buf = NULL;
    } else {
        __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
        __atomic_store_n(&pf_stream.ready, 1, __ATOMIC_SEQ_CST);
    }
    pf_stream_opening = 0;
    pthread_mutex_unlock(&pf_stream_lock);
    return err;
}

/* all of it written, or an errno (a write that stops short is gone on with) */
static int pf_pwrite_all(int fd, const uint8_t *p, size_t len, uint64_t offset) {
#ifdef PLAYGO_TEST
    if (pf_test_refuse_from && offset + len > pf_test_refuse_from) return EINVAL;
    if (fd == pf_stream.app_pkg_fd && pf_test_no_single && len <= PG_PIECE) return EINVAL;
    if (fd == pf_stream.app_pkg_fd && pf_test_direct_refuse_from && offset + len > pf_test_direct_refuse_from) return EINVAL;
#endif
    /* 0.53: probe DirectWrite on the first write to this stream's fd, using real data */
    if (fd == pf_stream.app_pkg_fd && !pf_direct_write_probed) {
        if (pf_probe_direct_write_with(fd, p, len, offset) == 0)
            return 0;  /* first chunk written via DirectWrite */
    }
    /* 0.53: use DirectWrite for all subsequent writes if the probe succeeded */
    if (fd == pf_stream.app_pkg_fd && pf_direct_write_ok && pf_direct_write) {
        int rc = pf_direct_write(fd, p, len, (size_t)offset);
        if (rc == 0) return 0;
        /* DirectWrite failed mid-stream — log it and fall back to pwrite for this chunk */
        pg_say("stream: DirectWrite failed mid-stream (0x%08x at offset %llu, %zu bytes), falling back",
               rc, (unsigned long long)offset, len);
        pf_direct_write_ok = 0;  /* don't try again */
    }
    while (len) {
        ssize_t w = pwrite(fd, p, len, (off_t)offset);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return errno ? errno : EIO;
        if (w == 0) return EIO;
        p += w;
        len -= (size_t)w;
        offset += (uint64_t)w;
    }
    return 0;
}

/* Pieces of [offset, offset + len) that were written whole are the stream's now, and not yet read back.
 * Only pieces written whole are marked (the sender's always are). */
static void pf_stream_mark(uint64_t offset, size_t len) {
    if (offset % PG_PIECE) return;
    for (size_t off = 0; off < len; off += PG_PIECE) {
        uint64_t pidx = (offset + off) / PG_PIECE;
        if (pidx >= pf_stream.n_pieces || off + sv_piece_len(pidx) > len) break;
        sv_clear(pf_stream.sv_ok, pidx);
        sv_set(pf_stream.sv_have, pidx);
    }
}

/* the stream's own write into app.pkg through the O_DIRECT fd: 0 or an errno */
static int sv_pwrite(const uint8_t *data, size_t len, uint64_t offset) {
#ifdef PLAYGO_TEST
    uint64_t first = offset / PG_PIECE, last = (offset + len - 1) / PG_PIECE;
    if (__atomic_load_n(&sv_test_refuse_times, __ATOMIC_RELAXED) > 0 && first < sv_test_refuse_to && last >= sv_test_refuse_from) {
        if (len <= PG_PIECE) __atomic_fetch_sub(&sv_test_refuse_times, 1, __ATOMIC_RELAXED);
        return EINVAL;
    }
    if (__atomic_load_n(&sv_test_garble_armed, __ATOMIC_RELAXED) && sv_test_garble_piece >= first && sv_test_garble_piece <= last &&
        __atomic_exchange_n(&sv_test_garble_armed, 0, __ATOMIC_RELAXED)) {
        int e = pf_pwrite_all(pf_stream.app_pkg_fd, data, len, offset);
        uint8_t junk[16] = "not what came";
        if (pwrite(pf_stream.app_pkg_fd, junk, sizeof(junk), (off_t)(sv_test_garble_piece * PG_PIECE + 100)) < 0) return EIO;
        return e;
    }
#endif
    return pf_pwrite_all(pf_stream.app_pkg_fd, data, len, offset);
}

/* app.pkg once more without O_DIRECT, for the pieces the direct fd refuses one by one: -1 when there is none */
static int pf_stream_plain_fd(void) {
    if (!pf_stream.stage_dir[0]) return -1;
    pthread_mutex_lock(&pf_stream_lock);
    if (!pf_stream.plain_tried) {
        pf_stream.plain_tried = 1;
        int direct = (fcntl(pf_stream.app_pkg_fd, F_GETFL) & O_DIRECT) != 0;
#ifdef PLAYGO_TEST
        direct = !pf_test_no_plain;                        /* the PC's drive may not take O_DIRECT at all */
#endif
        if (direct) {
            char staging_pkg[1100];
            snprintf(staging_pkg, sizeof(staging_pkg), "%s/%s.pkg", pf_stream.stage_dir,
                     pf_stream.pkg_base[0] ? pf_stream.pkg_base : "app");
            pf_stream.plain_fd = open(staging_pkg, O_WRONLY);
            pf_stream.plain_ok = pf_stream.plain_fd >= 0;
        }
    }
    int fd = pf_stream.plain_ok ? pf_stream.plain_fd : -1;
    pthread_mutex_unlock(&pf_stream_lock);
    return fd;
}

/* Phase 3: a chunk of the pkg into app.pkg, from any number of threads. data is 64 KB aligned.
 *   - Every whole piece's CRC32C is taken, written or not (app.crc is the whole pkg's, and the read-back
 *     compares with it).
 *   - Only what is below the FIH/SC tail is written: below the header's tail when the pkg's header was
 *     read, else below the lowest refusal. What comes for the tail is counted, not written: it is Sony's.
 *   - A write that fails or is refused, for any errno (stream verify v1; 0.43 only for a refusal), is tried
 *     piece by piece, and a piece the O_DIRECT fd refuses once more through a plain one (0.43).
 *   - A body piece that still doesn't go in is left unmarked and the chunk is answered as taken: the
 *     read-back lists the piece, the sender sends it again, and the install isn't finished without it.
 *     After SV_WRITE_FAIL_MAX such pieces the chunk is refused: a dead drive should stop the sender.
 *   - With no header, a refused piece is the tail's beginning, as before.
 * 0, or an errno. */
/* 0.56: crcs, when given, are the CRC32C values of the chunk's whole 64 KB pieces, taken by the lane thread that
 * brought it (crcs[i] is the piece at offset + i * 64 KB; offset is 64 KB aligned then): they are put into the
 * table here, at the write, and only a piece without one (the pkg's short last piece, a chunk with none) is
 * summed on this thread. wt, when given, takes the time this call spent summing and in pwrite. */
typedef struct {
    uint64_t crc_us, pwrite_us;
} pf_wt_t;

static int pf_stream_write_in(const uint8_t *p, size_t len, uint64_t offset, const uint32_t *crcs, size_t crc_n, pf_wt_t *wt) {
    /* Anything at or past originalFileSize is the app.si tail (already extracted by Sony in dopen) */
    if (offset >= pf_stream.file_size) return 0;
    if (offset + len > pf_stream.file_size) len = (size_t)(pf_stream.file_size - offset);

    uint64_t ours_end = offset + len;
    uint64_t ts = __atomic_load_n(&pf_stream.tail_start, __ATOMIC_RELAXED);
    if (pf_stream.sv_tail) {
        uint64_t tail_at = pf_stream.sv_tail * PG_PIECE;
        if (ours_end > tail_at) {
            uint64_t from = offset > tail_at ? offset : tail_at;
            __atomic_fetch_add(&pf_stream.sv_tail_skipped, ours_end - from, __ATOMIC_RELAXED);
            ours_end = from;
        }
    } else if (ts > 0 && offset >= ts * PG_PIECE) {
        ours_end = offset;
    }

    size_t body_whole = 0, body_dup = 0, body_covered = 0;
    if (pf_stream.crc_buf && offset % PG_PIECE == 0) {
        uint64_t c0 = 0;
        size_t i = 0;
        for (size_t off = 0; off < len; off += PG_PIECE, i++) {
            uint64_t pidx = (offset + off) / PG_PIECE;
            size_t plen = pidx < pf_stream.n_pieces ? sv_piece_len(pidx) : 0;
            if (pidx >= pf_stream.n_pieces || off + plen > len) break;                   /* a part of a piece: no CRC */
            uint32_t c;
            if (crcs && i < crc_n && plen == PG_PIECE) {
                c = crcs[i];
            } else {
                if (wt && !c0) c0 = pg_mono_us_sv();
                c = pg_crc32c(p + off, plen);
            }
            if (offset + off + plen <= ours_end) {
                body_whole++;
                body_covered += plen;
                if (sv_bit(pf_stream.sv_have, pidx) && pf_stream.crc_buf[pidx] == c) {
                    body_dup++;
                    continue;
                }
            }
            pf_stream.crc_buf[pidx] = c;
        }
        if (wt && c0) wt->crc_us += pg_mono_us_sv() - c0;
    }

    if (ours_end <= offset) return 0;                      /* all of it is the tail's: Sony's */
    size_t ours = (size_t)(ours_end - offset);

    /* Duplicate retransmission (e.g. after a link drop/failover): Sony's BFS container refuses
     * overwrites of already-written blocks with EINVAL (M.2) / EOPNOTSUPP (internal). If every
     * piece in this chunk is already written with the exact same CRC32C, skip pwrite cleanly. */
    if (body_whole > 0 && body_dup == body_whole && body_covered == ours) return 0;

    int e = 0;
    if (body_dup == 0) {
        uint64_t w0 = wt ? pg_mono_us_sv() : 0;
        e = sv_pwrite(p, ours, offset);
        if (wt) wt->pwrite_us += pg_mono_us_sv() - w0;
        if (!e) {
            pf_stream_mark(offset, ours);
            __atomic_fetch_add(&pf_stream.bytes_written, ours, __ATOMIC_RELAXED);
            return 0;
        }
    }
    uint64_t w0 = wt ? pg_mono_us_sv() : 0;                 /* 0.56: the piece-by-piece retry is write time too */

    /* the write failed, was refused, or mixed duplicate+new pieces: piece by piece */
    int first_error = e;
    for (size_t off = 0; off < ours; off += PG_PIECE) {
        uint64_t piece_off = offset + off;
        size_t plen = ours - off < PG_PIECE ? ours - off : PG_PIECE;
        uint64_t pidx = piece_off / PG_PIECE;
        if (piece_off % PG_PIECE == 0 && pidx < pf_stream.n_pieces && plen == sv_piece_len(pidx) &&
            sv_bit(pf_stream.sv_have, pidx) && pf_stream.crc_buf) {
            size_t ci = off / PG_PIECE;
            uint32_t c = (crcs && ci < crc_n && plen == PG_PIECE) ? crcs[ci] : pg_crc32c(p + off, plen);
            if (pf_stream.crc_buf[pidx] == c) continue;
        }
        e = sv_pwrite(p + off, plen, piece_off);
        if (e && PF_BFS_BOUNDARY(e) && piece_off % PG_PIECE == 0 && pidx < pf_stream.n_pieces &&
            plen == sv_piece_len(pidx) && sv_bit(pf_stream.sv_have, pidx) && pf_stream.crc_buf) {
            size_t ci = off / PG_PIECE;
            uint32_t c = (crcs && ci < crc_n && plen == PG_PIECE) ? crcs[ci] : pg_crc32c(p + off, plen);
            if (pf_stream.crc_buf[pidx] == c) continue;    /* concurrent writer already landed this piece */
        }
        if (e && PF_BFS_BOUNDARY(e)) {
            int plain = pf_stream_plain_fd();
            if (plain >= 0 && pf_pwrite_all(plain, p + off, plen, piece_off) == 0) {
                e = 0;
                __atomic_fetch_add(&pf_stream.by_plain, 1, __ATOMIC_RELAXED);
                fsync(plain);       /* 0.46: on the drive before it is marked, for the live read-back's O_DIRECT reads */
            }
        }
        if (!e) {
            pf_stream_mark(piece_off, plen);
            __atomic_fetch_add(&pf_stream.bytes_written, plen, __ATOMIC_RELAXED);
            continue;
        }
        if (!first_error) first_error = e;
        if (PF_BFS_BOUNDARY(e)) __atomic_fetch_add(&pf_stream.refused, 1, __ATOMIC_RELAXED);
        if (PF_BFS_BOUNDARY(e) && !pf_stream.sv_tail && pidx > 0) {
            /* No header to say where the tail begins: a refused write is taken for it, as before.
             * CAS minimum loop: out-of-order lanes always keep the lowest. */
            uint64_t old = __atomic_load_n(&pf_stream.tail_start, __ATOMIC_RELAXED);
            while (old == 0 || pidx < old) {
                if (__atomic_compare_exchange_n(&pf_stream.tail_start, &old, pidx, 1,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                    break;
            }
            continue;
        }
        /* a body piece that isn't on the drive: left unmarked */
        sv_clear(pf_stream.sv_have, pidx);
        sv_clear(pf_stream.sv_ok, pidx);
        uint64_t failed = __atomic_add_fetch(&pf_stream.sv_write_failed, 1, __ATOMIC_RELAXED);
        if (failed <= 8)
            pg_say("stream verify: piece %llu (byte %llu) didn't go into app.pkg: %s%s", (unsigned long long)pidx,
                   (unsigned long long)piece_off, strerror(e),
                   PF_BFS_BOUNDARY(e) ? " (refused, by the plain fd too; before 0.43 this was taken for the tail and marked in)" : "");
        if (failed > SV_WRITE_FAIL_MAX) {                        /* the drive isn't taking it: the sender is told */
            if (wt) wt->pwrite_us += pg_mono_us_sv() - w0;
            return first_error;
        }
    }
    if (wt) wt->pwrite_us += pg_mono_us_sv() - w0;
    return 0;
}

static int pf_stream_write_now(const void *data, size_t len, uint64_t offset, const uint32_t *crcs, size_t crc_n, pf_wt_t *wt) {
    __atomic_add_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    int rc;
    if (!__atomic_load_n(&pf_stream.ready, __ATOMIC_SEQ_CST) || __atomic_load_n(&pf_stream_closing, __ATOMIC_SEQ_CST)) {
        rc = EBADF;
    } else {
        rc = pf_stream_write_in((const uint8_t *)data, len, offset, crcs, crc_n, wt);
        __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    return rc;
}

/* ---- stream verify v1: the read-back ---- */
typedef struct {
    uint64_t from, to;              /* pieces */
    uint64_t read_bytes, wrong, unreadable;
    size_t window;                  /* 0.50: bytes read at a time (0: SV_WINDOW) */
    uint64_t *cursor, end;          /* 0.50: the final check: windows are taken in turn from *cursor up to end */
} sv_job_t;

static int sv_should_check(uint64_t piece_idx);  /* 0.54: forward decl */

/* one piece read back and compared; 1: right */
static int sv_piece_right(int fd, uint8_t *buf, uint64_t p, sv_job_t *job) {
    size_t plen = sv_piece_len(p);
    ssize_t r = pread(fd, buf, PG_PIECE, (off_t)(p * PG_PIECE));
#ifdef PLAYGO_TEST
    if (__atomic_load_n(&sv_test_unreadable_times, __ATOMIC_RELAXED) > 0 && p == sv_test_unreadable_piece) {
        __atomic_fetch_sub(&sv_test_unreadable_times, 1, __ATOMIC_RELAXED);
        r = -1;
    }
#endif
    if (r < (ssize_t)plen) { job->unreadable++; return 0; }
    job->read_bytes += plen;
    if (pg_crc32c(buf, plen) != pf_stream.crc_buf[p]) { job->wrong++; return 0; }
    return 1;
}

#ifndef O_DIRECT
#define O_DIRECT 0x00010000
#endif
/* the pieces of [job->from, job->to) that are written and not yet checked, read back through fd into buf
 * (SV_WINDOW bytes) and compared (0.46: apart from sv_worker, so the live read-back keeps its fd and buffer) */
static void sv_scan(int fd, uint8_t *buf, sv_job_t *job) {
    size_t window = job->window ? job->window : SV_WINDOW;
    for (uint64_t p = job->from; p < job->to; ) {
        if (!sv_bit(pf_stream.sv_have, p) || sv_bit(pf_stream.sv_ok, p)) { p++; continue; }
        /* 0.54: percentage sampling — skip this piece if it doesn't pass the hash */
        if (!sv_should_check(p)) { sv_set(pf_stream.sv_ok, p); p++; continue; }
        if (fd < 0 || !buf) {                        /* can't read back: not known to be right */
            sv_clear(pf_stream.sv_have, p), job->unreadable++, p++;
            continue;
        }
        uint64_t run = 1;
        while (run < window / PG_PIECE && p + run < job->to &&
               sv_bit(pf_stream.sv_have, p + run) && !sv_bit(pf_stream.sv_ok, p + run)) run++;
        uint64_t need = (run - 1) * PG_PIECE + sv_piece_len(p + run - 1);
        ssize_t r = pread(fd, buf, (size_t)(run * PG_PIECE), (off_t)(p * PG_PIECE));
#ifdef PLAYGO_TEST
        if (__atomic_load_n(&sv_test_unreadable_times, __ATOMIC_RELAXED) > 0 && sv_test_unreadable_piece >= p && sv_test_unreadable_piece < p + run) r = -1;
#endif
        if (r >= (ssize_t)need) {
            job->read_bytes += need;
            for (uint64_t i = 0; i < run; i++) {
                if (pg_crc32c(buf + i * PG_PIECE, sv_piece_len(p + i)) == pf_stream.crc_buf[p + i]) sv_set(pf_stream.sv_ok, p + i);
                else sv_clear(pf_stream.sv_have, p + i), job->wrong++;
            }
        } else {                                     /* the drive failed somewhere in it: piece by piece */
            for (uint64_t i = 0; i < run; i++) {
                if (sv_piece_right(fd, buf, p + i, job)) sv_set(pf_stream.sv_ok, p + i);
                else sv_clear(pf_stream.sv_have, p + i);
            }
        }
        p += run;
    }
}

static void *sv_worker(void *arg) {
    sv_job_t *job = arg;
    int fd = open(pf_stream.sv_pkg, O_RDONLY | O_DIRECT);
    if (fd < 0) fd = open(pf_stream.sv_pkg, O_RDONLY);
    uint8_t *buf = NULL;
    size_t window = job->window ? job->window : SV_WINDOW;
    if (posix_memalign((void **)&buf, 65536, window) != 0) buf = NULL;
    if (!buf && window > SV_WINDOW) {                      /* no memory for the large window: the small one */
        window = SV_WINDOW;
        if (posix_memalign((void **)&buf, 65536, window) != 0) buf = NULL;
    }
    job->window = window;
    if (!job->cursor) {
        sv_scan(fd, buf, job);
    } else {
        uint64_t step = window / PG_PIECE;
        for (;;) {                                         /* 0.50: the next window of the one front */
            uint64_t at = __atomic_fetch_add(job->cursor, step, __ATOMIC_SEQ_CST);
            if (at >= job->end) break;
            job->from = at;
            job->to = at + step < job->end ? at + step : job->end;
            sv_scan(fd, buf, job);
            __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
        }
    }
    free(buf);
    if (fd >= 0) close(fd);
    return NULL;
}

/* ---- 0.46: the live read-back ----
 * 0.45 read everything back after the last chunk had come: a 38 GB game sat for two and a half minutes
 * after its transfer had ended. Now reader threads follow the writers while the stream runs: whatever is
 * written and not yet checked is read back and compared at once, so "dverify" and the finish find little
 * left to read and the install ends with the transfer. A piece found wrong or unreadable loses its
 * "written" bit, exactly as in the final check: the sender is told to send it again.
 * receiver.conf: "dstream_verify_live = 0" turns it off (0.45's behaviour), "dstream_verify_threads = N"
 * (4 by default, at most 8). The readers stop for the final check (it uses its own threads) and are
 * joined before the stream's memory is freed.
 *
 * 0.54: "dstream_verify_pct = N" (0, 25, 50, 100; default 100): percentage of pieces the final
 * read-back checks. 100 = all (previous behaviour). 50 = every other piece (random skip).
 * 25 = one in four. 0 = skip read-back entirely (trust CRC32C from the write path alone).
 * Live verify follows the same percentage. Pieces that failed or were unreadable are always rechecked.
 * The percentage is sampled per-piece: a simple hash of the piece index decides if it's checked. */
#define SV_LIVE_MAX 8
static pthread_t sv_live_thread[SV_LIVE_MAX];
static int sv_live_n;                       /* threads running (0: none) */
static int sv_live_stop, sv_live_pause, sv_live_busy;
static unsigned sv_verify_pct = 100;        /* 0.54: 0/25/50/100 — percentage of pieces to verify */

/* 0.54: fast hash to decide if a piece should be verified at the current percentage.
 * Returns 1 if the piece should be checked. Always returns 1 for pct >= 100. */
static int sv_should_check(uint64_t piece_idx) {
    if (sv_verify_pct >= 100) return 1;
    if (sv_verify_pct == 0) return 0;
    /* Mix the piece index to get uniform distribution */
    uint64_t h = piece_idx * 0x9E3779B97F4A7C15ULL;
    h = (h >> 32) ^ h;
    /* Scale to 0..99 */
    unsigned bucket = (unsigned)(h % 100);
    return bucket < sv_verify_pct;
}
static pthread_mutex_t sv_live_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t sv_live_cursor;             /* sv_live_lock: where the next window is looked for */
static uint64_t sv_live_at[SV_LIVE_MAX][2]; /* sv_live_lock: the window each reader is in ([0] == [1]: none) */
static uint64_t sv_live_bytes, sv_live_wrong, sv_live_unreadable;

/* the next window of pieces that are written and not yet checked, and that no other reader is in:
 * 1 and [*from, *to), or 0. The window is this reader's (me) until sv_live_done. */
static int sv_live_claim(int me, uint64_t *from, uint64_t *to) {
    int found = 0;
    pthread_mutex_lock(&sv_live_lock);
    uint64_t end = sv_body_end();
    if (sv_live_cursor < 1 || sv_live_cursor >= end) sv_live_cursor = 1;
    uint64_t start = sv_live_cursor;
    for (int pass = 0; pass < 2 && !found; pass++) {
        uint64_t lo = pass ? 1 : start, hi = pass ? start : end;
        for (uint64_t p = lo; p < hi; p++) {
            /* a whole byte with nothing to do is stepped over at once */
            if (p % 8 == 0 && p + 8 <= hi) {
                uint8_t have = __atomic_load_n(&pf_stream.sv_have[p / 8], __ATOMIC_RELAXED);
                uint8_t ok = __atomic_load_n(&pf_stream.sv_ok[p / 8], __ATOMIC_RELAXED);
                if (!(have & (uint8_t)~ok)) { p += 7; continue; }
            }
            if (sv_bit(pf_stream.sv_have, p) && !sv_bit(pf_stream.sv_ok, p) && sv_should_check(p)) {
                uint64_t skip_to = 0, stop_at = hi;
                for (int k = 0; k < SV_LIVE_MAX; k++) {
                    if (sv_live_at[k][0] == sv_live_at[k][1]) continue;
                    if (p >= sv_live_at[k][0] && p < sv_live_at[k][1]) skip_to = sv_live_at[k][1];   /* another reader has it */
                    else if (sv_live_at[k][0] > p && sv_live_at[k][0] < stop_at) stop_at = sv_live_at[k][0];
                }
                if (skip_to) { p = skip_to - 1; continue; }
                *from = p;
                *to = p + SV_WINDOW / PG_PIECE < stop_at ? p + SV_WINDOW / PG_PIECE : stop_at;
                sv_live_at[me][0] = *from;
                sv_live_at[me][1] = *to;
                sv_live_cursor = *to;
                found = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&sv_live_lock);
    return found;
}

static void sv_live_done(int me) {
    pthread_mutex_lock(&sv_live_lock);
    sv_live_at[me][0] = sv_live_at[me][1] = 0;
    pthread_mutex_unlock(&sv_live_lock);
}

static void *sv_live_main(void *arg) {
    int me = (int)(intptr_t)arg;
    int fd = open(pf_stream.sv_pkg, O_RDONLY | O_DIRECT);
    if (fd < 0) fd = open(pf_stream.sv_pkg, O_RDONLY);
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, 65536, SV_WINDOW) != 0) buf = NULL;
    while (fd >= 0 && buf && !__atomic_load_n(&sv_live_stop, __ATOMIC_SEQ_CST)) {
        if (__atomic_load_n(&sv_live_pause, __ATOMIC_SEQ_CST)) {
            usleep(2000);
            continue;
        }
        __atomic_add_fetch(&sv_live_busy, 1, __ATOMIC_SEQ_CST);
        sv_job_t job;
        memset(&job, 0, sizeof(job));
        int work = !__atomic_load_n(&sv_live_pause, __ATOMIC_SEQ_CST) && !__atomic_load_n(&sv_live_stop, __ATOMIC_SEQ_CST) &&
                   sv_live_claim(me, &job.from, &job.to);
        if (work) {
            sv_scan(fd, buf, &job);
            sv_live_done(me);
            __atomic_fetch_add(&sv_live_bytes, job.read_bytes, __ATOMIC_RELAXED);
            __atomic_fetch_add(&sv_live_wrong, job.wrong, __ATOMIC_RELAXED);
            __atomic_fetch_add(&sv_live_unreadable, job.unreadable, __ATOMIC_RELAXED);
        }
        __atomic_sub_fetch(&sv_live_busy, 1, __ATOMIC_SEQ_CST);
        if (!work) usleep(20000);
    }
    free(buf);
    if (fd >= 0) close(fd);
    return NULL;
}

/* at the open's end: the bits and sv_pkg are set */
static void sv_live_start(void) {
    unsigned on = 1, threads = 4;
    char path[700], line[200];
    snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", pg_root);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            unsigned v;
            if (sscanf(line, " dstream_verify_live = %u", &v) == 1) on = v != 0;
            if (sscanf(line, " dstream_verify_threads = %u", &v) == 1 && v >= 1) threads = v > SV_LIVE_MAX ? SV_LIVE_MAX : v;
            if (sscanf(line, " dstream_verify_pct = %u", &v) == 1) sv_verify_pct = v > 100 ? 100 : v;
        }
        fclose(f);
    }
    sv_live_n = 0;
    __atomic_store_n(&sv_live_stop, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&sv_live_pause, 0, __ATOMIC_SEQ_CST);
    sv_live_cursor = 1;
    memset(sv_live_at, 0, sizeof(sv_live_at));
    sv_live_bytes = sv_live_wrong = sv_live_unreadable = 0;
    if (!on || !pf_stream.sv_have || !pf_stream.sv_ok || !pf_stream.crc_buf) {
        pg_say("stream verify: read back at the end only%s, verify %u%%",
               on ? "" : " (receiver.conf dstream_verify_live = 0)", sv_verify_pct);
        return;
    }
    for (unsigned i = 0; i < threads; i++) {
        if (pthread_create(&sv_live_thread[sv_live_n], NULL, sv_live_main, (void *)(intptr_t)sv_live_n) != 0) break;
        sv_live_n++;
    }
    pg_say("stream verify: %d threads read back what is written while the stream runs, verify %u%%", sv_live_n, sv_verify_pct);
}

/* the final check takes over: the live readers finish the window they are in and wait */
static void sv_live_hold(int hold) {
    __atomic_store_n(&sv_live_pause, hold, __ATOMIC_SEQ_CST);
    for (int i = 0; hold && i < 6000 && __atomic_load_n(&sv_live_busy, __ATOMIC_SEQ_CST) > 0; i++) usleep(1000);
}

/* a finish or an abort: the readers end before anything of the stream is freed */
static void sv_live_end(void) {
    __atomic_store_n(&sv_live_stop, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < sv_live_n; i++) pthread_join(sv_live_thread[i], NULL);
    sv_live_n = 0;
}

/* Reads back every piece in [from, to) that was written and not yet checked, then lists what isn't both
 * written and right (at most max ranges; *bad counts every such piece). 0, or an errno. */
static int sv_verify(uint64_t from, uint64_t to, sv_range_t *out, uint32_t max, uint32_t *count, uint64_t *bad) {
    *count = 0;
    *bad = 0;
    if (!pf_stream.sv_have || !pf_stream.sv_ok || !pf_stream.crc_buf) return ENOMEM;
    if (to > pf_stream.n_pieces) to = pf_stream.n_pieces;
    if (from >= to) return 0;
    sv_live_hold(1);                                        /* 0.46: the live readers wait while this runs */
    if (pf_stream.app_pkg_fd >= 0) fsync(pf_stream.app_pkg_fd);
    if (pf_stream.plain_ok) fsync(pf_stream.plain_fd);      /* 0.45: pieces that went in through the plain fd */
    uint64_t t0 = pg_mono_us_sv();
    sv_job_t jobs[SV_FINAL_THREADS];
    pthread_t threads[SV_FINAL_THREADS];
    int started[SV_FINAL_THREADS];
    uint64_t cursor = from;                                /* 0.50: one front, taken in turn */
    for (int i = 0; i < SV_FINAL_THREADS; i++) {
        memset(&jobs[i], 0, sizeof(jobs[i]));
        jobs[i].window = SV_FINAL_WINDOW;
        jobs[i].cursor = &cursor;
        jobs[i].end = to;
        started[i] = pthread_create(&threads[i], NULL, sv_worker, &jobs[i]) == 0;
        if (!started[i]) sv_worker(&jobs[i]);              /* no thread: done here */
    }
    uint64_t read_bytes = 0, wrong = 0, unreadable = 0, missing = 0;
    for (int i = 0; i < SV_FINAL_THREADS; i++) {
        if (started[i]) pthread_join(threads[i], NULL);
        read_bytes += jobs[i].read_bytes, wrong += jobs[i].wrong, unreadable += jobs[i].unreadable;
    }
    for (uint64_t p = from; p < to; p++) {
        if (sv_bit(pf_stream.sv_have, p) && sv_bit(pf_stream.sv_ok, p)) continue;
        (*bad)++;
        if (!sv_bit(pf_stream.sv_have, p)) missing++;
        uint64_t at = p * PG_PIECE, len = sv_piece_len(p);
        if (*count && out[*count - 1].off + out[*count - 1].len == at) out[*count - 1].len += len;
        else if (*count < max) out[*count].off = at, out[*count].len = len, (*count)++;
    }
    double secs = (double)(pg_mono_us_sv() - t0) / 1e6;
    pf_stream.sv_read_bytes += read_bytes;
    pf_stream.sv_rounds++;
    pg_say("stream verify: round %llu: pieces %llu..%llu, %.2f GB read back in %.1f s (%.0f MB/s): %llu not right "
           "(%llu read back wrong, %llu unreadable, the rest never written) in %u ranges%s",
           (unsigned long long)pf_stream.sv_rounds, (unsigned long long)from, (unsigned long long)(to - 1),
           (double)read_bytes / 1073741824.0, secs, secs > 0.001 ? (double)read_bytes / 1048576.0 / secs : 0.0,
           (unsigned long long)*bad, (unsigned long long)wrong, (unsigned long long)unreadable, *count,
           *bad ? "" : ": all of it is on the drive");
    (void)missing;
    sv_live_hold(0);
    for (uint32_t i = 0; i < *count && i < 8; i++)
        pg_say("stream verify:   bytes %llu..%llu (%llu KB)", (unsigned long long)out[i].off,
               (unsigned long long)(out[i].off + out[i].len - 1), (unsigned long long)(out[i].len >> 10));
    return 0;
}

/* A finish or an abort begins: no new writes, and those in flight are waited for. 0, or EBADF (no
 * stream) or EBUSY (another finish or abort is at it). */
static int pf_stream_close_begin(void) {
    pthread_mutex_lock(&pf_stream_lock);
    if (!pf_stream.ready || pf_stream_closing) {
        int rc = pf_stream.ready ? EBUSY : EBADF;
        pthread_mutex_unlock(&pf_stream_lock);
        return rc;
    }
    __atomic_store_n(&pf_stream_closing, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&pf_stream_lock);
    sv_live_end();                                         /* 0.46 */
    for (int i = 0; __atomic_load_n(&pf_stream_users, __ATOMIC_SEQ_CST) > 0; i++) {
        if (i == 6000) {                                   /* a minute: a write that never comes back */
            pg_say("stream: %d writes still haven't returned after a minute: going on without them",
                   __atomic_load_n(&pf_stream_users, __ATOMIC_SEQ_CST));
            break;
        }
        usleep(10000);
    }
    return 0;
}

static void pf_stream_close_end(void) {
    pthread_mutex_lock(&pf_stream_lock);
    if (pf_stream.app_pkg_fd >= 0) close(pf_stream.app_pkg_fd);
    if (pf_stream.plain_ok) close(pf_stream.plain_fd);
    pf_stream.app_pkg_fd = -1;
    pf_stream.plain_ok = 0;
    free(pf_stream.crc_buf);
    sv_free();
    pf_stream.crc_buf = NULL;
    __atomic_store_n(&pf_stream.ready, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&pf_stream_closing, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&pf_stream_lock);
}

/* A stream whose data is in, that Sony hadn't finished when "dfin" stopped waiting: watched on, so the
 * pkg, its note and the mount go when Sony is done (they stay while Sony may still read the tail). */
typedef struct {
    char uri[700], cid[64];
    long since;
} pf_watch_t;

static void *pf_stream_watch(void *arg) {
    pf_watch_t *w = arg;
    for (long waited = 0; waited < PF_STREAM_WATCH_S; waited += 5) {
        usleep(PF_SECOND * 5);
        pthread_mutex_lock(&pf_stream_lock);
        int again = (pf_stream.ready || pf_stream_opening) && !strcmp(pf_stream.uri, w->uri);
        pthread_mutex_unlock(&pf_stream_lock);
        if (again) {                                       /* the same pkg is being streamed anew: that one's now */
            free(w);
            return NULL;
        }
        if (pf_cid_installed_since(w->cid, w->since)) {
            pg_say("stream: Sony finished %s %ld s after the wait for it ended", w->cid, waited + 5);
            pf_cleanup_after_install(w->uri, NULL, 1, 1, NULL);
            free(w);
            return NULL;
        }
    }
    pg_say("stream: Sony hasn't finished %s in %d more minutes: its pkg stays (look in Downloads); the next start's sweep looks again",
           w->cid, PF_STREAM_WATCH_S / 60);
    free(w);
    return NULL;
}

/* Phase 4: finalize — write app.crc, fill piecemaps, resume BGFT.
 * Returns 0 on success. */
static int pf_stream_finish_now(void) {
    int busy = pf_stream_close_begin();
    if (busy) return busy;

    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double secs = (double)(t1.tv_sec - pf_stream.t0.tv_sec) +
                  (double)(t1.tv_nsec - pf_stream.t0.tv_nsec) / 1e9;
    if (secs < 0.001) secs = 0.001;

    uint64_t written = __atomic_load_n(&pf_stream.bytes_written, __ATOMIC_RELAXED);
    uint64_t tail = __atomic_load_n(&pf_stream.tail_start, __ATOMIC_RELAXED);

    if (pf_stream.plain_ok) {
        fsync(pf_stream.plain_fd);
        close(pf_stream.plain_fd);
        pf_stream.plain_ok = 0;
    }
    fsync(pf_stream.app_pkg_fd);
    close(pf_stream.app_pkg_fd);
    pf_stream.app_pkg_fd = -1;

    pg_say("stream: %.1f GB in %.1f s (%.0f MB/s), %llu pieces%s",
           (double)pf_stream.file_size / 1073741824.0, secs,
           (double)written / secs / 1048576.0,
           (unsigned long long)(written / PG_PIECE),
           tail || pf_stream.sv_tail ? " (FIH/SC tail left for Sony)" : "");
    pg_say("stream: write path: %s",
           pf_direct_write_ok ? "sceFsUfsDirectWrite (Sony fast path)" : "pwrite (standard)");

    /* 0.43: what is marked in is what was written, no more. limit: where the stream's pieces end (the
     * header's tail, else the lowest refusal); mark_end: the first piece below it that isn't in. */
    uint64_t limit = pf_stream.sv_tail ? pf_stream.sv_tail : tail;
    uint64_t mark_end = limit, missing = 0;
    if (pf_stream.sv_have) {
        /* with no tail known (no header, nothing refused) every piece is looked at: a sender that stopped
         * short of the end leaves its own "tail" */
        uint64_t upto = limit ? limit : pf_stream.n_pieces;
        mark_end = 0;
        for (uint64_t i = 1; i < upto; i++)
            if (!sv_bit(pf_stream.sv_have, i)) {
                if (!mark_end) mark_end = i;
                missing++;
            }
        if (!mark_end) mark_end = limit;                   /* 0 with no tail and nothing missing: the whole file is in */
    }
    if (pf_stream.refused || pf_stream.by_plain)
        pg_say("stream: %llu pieces were refused by the O_DIRECT fd one by one; %llu of them went in through a plain fd",
               (unsigned long long)(pf_stream.refused + pf_stream.by_plain), (unsigned long long)pf_stream.by_plain);
    if (missing) {
        uint64_t standin_from = pf_stream.file_size > pf_standin_tail_bytes ? pf_stream.file_size - pf_standin_tail_bytes : 0;
        if (pf_stream.sv_tail && pf_stream.sv_tail * PG_PIECE < standin_from) standin_from = pf_stream.sv_tail * PG_PIECE;
        pg_say("stream: %llu of the pieces below %s%llu are not in app.pkg, the first is piece %llu: "
               "pieces from there on are left for Sony, not marked in",
               (unsigned long long)missing, limit ? "the tail at piece " : "the file's end at piece ",
               (unsigned long long)(limit ? limit : pf_stream.n_pieces), (unsigned long long)mark_end);
        if (mark_end * PG_PIECE < standin_from) {
            /* Sony would copy them from a stand-in that has nothing there: zeros, installed as the game */
            pg_say("stream: piece %llu is before the stand-in's tail (from byte %llu): the pkg did not all arrive. "
                   "Nothing is marked in; the stream is aborted",
                   (unsigned long long)mark_end, (unsigned long long)standin_from);
            if (pf_resume) pf_resume(pf_stream.task_id);
            pf_cleanup_after_install(pf_stream.uri, NULL, 0, 1, "pieces of the pkg never arrived");
            pf_stream_close_end();
            return EIO;
        }
    }

    /* write app.crc */
    if (pf_stream.crc_buf && pf_stream.has_crc) {
        int cerr = pg_write_all(pf_stream.crc_path, (const uint8_t *)pf_stream.crc_buf,
                                pf_stream.n_pieces * sizeof(uint32_t));
        pg_say("stream: app.crc %s (%llu values)%s%s", cerr ? "NOT written" : "written", (unsigned long long)pf_stream.n_pieces,
               cerr ? ": " : "", cerr ? strerror(cerr) : "");
    }

    /* fill piecemaps (<base>.pbm + .pbm.backup or .pbm.org for patches, falling back to app.pbm) */
    char pbm[1100], backup[1100];
    const char *base = pf_stream.pkg_base[0] ? pf_stream.pkg_base : "app";
    snprintf(pbm, sizeof(pbm), "%s/%s.pbm", pf_stream.stage_dir, base);
    snprintf(backup, sizeof(backup), "%s/%s.pbm.backup", pf_stream.stage_dir, base);
    {
        struct stat pst;
        if (stat(backup, &pst) != 0) {
            char org[1100];
            snprintf(org, sizeof(org), "%s/%s.pbm.org", pf_stream.stage_dir, base);
            if (stat(org, &pst) == 0) snprintf(backup, sizeof(backup), "%s", org);
        }
        if (stat(pbm, &pst) != 0 && strcmp(base, "app") != 0) {
            snprintf(pbm, sizeof(pbm), "%s/app.pbm", pf_stream.stage_dir);
            snprintf(backup, sizeof(backup), "%s/app.pbm.backup", pf_stream.stage_dir);
        }
    }
    pg_map(pbm, pf_stream.file_size, 0);     /* read layout */
    pg_map(backup, pf_stream.file_size, 0);
    pg_map_keep(pbm, 0);
    pg_map_keep(backup, 0);

    /* fill = 2 (the pieces below mark_end) when there is a tail, or the sender stopped short of the
     * end; fill = 1 (all pieces) only when the whole file was written and nothing was refused */
    int fill;
    if (mark_end) {
        pf_pwrite_skip_start = mark_end;
        pg_fih_sc_tail_start = mark_end;
        fill = 2;
    } else if (written + PG_PIECE < pf_stream.file_size) {
        pg_fih_sc_tail_start = 0;
        fill = 2;
        pg_say("stream: no tail seen but only %llu/%llu written, using fill=2",
               (unsigned long long)written, (unsigned long long)pf_stream.file_size);
    } else {
        fill = 1;
    }
    pg_map(pbm, pf_stream.file_size, fill);
    pg_map(backup, pf_stream.file_size, fill);

    /* resume */
    int rc = pf_resume ? pf_resume(pf_stream.task_id) : -1;
    pg_say("stream: resume task %d answered 0x%08x", pf_stream.task_id, (unsigned)rc);

    /* wait for Sony to finish, then the pkg, its note and the mount go */
    long since = (long)time(NULL) - (long)secs - 10;
    int installed = 0;
    for (unsigned s = 0; s < pf_stream_sony_wait_s; s++) {
        if (pf_installed(&pf_stream.task, since)) {
            installed = 1;
            pg_say("stream: installed in %.0f s total (%.0f s pwrite + %.0f s Sony)",
                   secs + (double)s, secs, (double)s);
            break;
        }
        usleep(PF_SECOND);
    }
    if (installed) {
        pf_cleanup_after_install(pf_stream.uri, NULL, 1, 1, NULL);
    } else {
        /* 0.42 unmounted the pkg here, under an install Sony may only have been slow with */
        pg_say("stream: Sony hasn't finished in %u s: the pkg and the mount stay for it; it is watched for %d min more",
               pf_stream_sony_wait_s, PF_STREAM_WATCH_S / 60);
        pf_note_stream_done(pf_stream.uri, pf_stream.task.t.cid, since);
#ifndef PLAYGO_TEST
        pf_watch_t *w = calloc(1, sizeof(*w));
        if (w) {
            snprintf(w->uri, sizeof(w->uri), "%s", pf_stream.uri);
            snprintf(w->cid, sizeof(w->cid), "%s", pf_stream.task.t.cid);
            w->since = since;
            pthread_t t;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 512 * 1024);  /* the cleanup's path buffers are on the stack */
            int made = pthread_create(&t, &attr, pf_stream_watch, w) == 0;
            pthread_attr_destroy(&attr);
            if (made) pthread_detach(t);
            else free(w);
        }
#endif
    }

    pf_stream_close_end();
    return 0;
}

/* Abort: resume without filling; the mount and the stand-in pkg go. */
static int pf_stream_abort_in(const char *why) {
    if (pf_stream_close_begin()) return 0;                 /* no stream, or one already being ended */
    if (pf_resume) pf_resume(pf_stream.task_id);
    pf_cleanup_after_install(pf_stream.uri, NULL, 0, 1, why);
    pf_stream_close_end();
    pg_say("stream: aborted (%s)", why);
    return 0;
}

static int pf_stream_abort_now(void) {
    return pf_stream_abort_in("the sender or the receiver gave it up");
}

/* pg_thread, every second: a stream nobody has written to for a quarter of an hour was left by its
 * sender (the PC went away mid-install). 0.42 kept app.pkg open, the task paused and every later
 * "dopen" refused (EBUSY) until the app was restarted. */
static void pf_stream_watchdog(void) {
    pthread_mutex_lock(&pf_stream_lock);
    long idle = pf_stream.ready && !pf_stream_closing ? pf_mono_s() - __atomic_load_n(&pf_stream_touched, __ATOMIC_RELAXED) : 0;
    pthread_mutex_unlock(&pf_stream_lock);
    if (idle < PF_STREAM_IDLE_ABORT_S) return;
    pg_say("stream: no data for %ld s and no \"dfin\" or \"dabort\": the sender left; the stream is aborted", idle);
    extern int playgo_stream_abort(void);                 /* the public one: it drops what the stream buffer holds too */
    playgo_stream_abort();
}

/* ---- asked through receiver.conf ---- */
static int pg_conf(long *go, long *op) {
    char path[700];
    snprintf(path, sizeof(path), "%s%s", pg_root, PG_CONF_NAME);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[200], key[40];
    long v;
    *go = *op = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, " %39[a-z_0-9] = %ld", key, &v) != 2) continue;
        if (!strcmp(key, "playgo_go")) *go = v;
        else if (!strcmp(key, "playgo_op")) *op = v;
    }
    fclose(f);
    return 0;
}

__attribute__((unused)) static void *pg_thread(void *arg) {
    (void)arg;
    pf_startup_sweep();                     /* installed pkgs and dead streams' stand-ins an earlier run left */
    long seen = 0, op = 0, go = 0;
    pg_conf(&seen, &op);                    /* what is there at the start was asked for before: not done again */
    for (;;) {
        sleep(1);
        pf_stream_watchdog();               /* 0.43: a stream its sender left without a word */
        if (pg_conf(&go, &op) == 0 && go != seen) {
            seen = go;
            pg_act((int)op);
        }
    }
    return NULL;
}

/* ==== stream buffer v1: /@dstream/ chunks held in memory, written behind ====
 * Before: each chunk was pwritten into app.pkg on the lane's own thread and answered only once the write
 * was done, so one slow write (5-10 s seen on a filling M.2) held that lane's sender, and nothing could
 * arrive before app.pkg was open (3-6 s at the start of every install, while Sony sets it up).
 * Now: a chunk is copied into memory and answered at once. Writer threads write what is held, lowest
 * offset first, once app.pkg is open. At most dstream_buffer_mb (receiver.conf; 6144 by default) is held;
 * with that much held, a lane waits for room, so the sender slows down only when the drive is that far behind.
 * "darm" (svc_port.c) arms it for one pkg before "dopen", so chunks may come while Sony sets up the install.
 * playgo_stream_finish waits until every chunk held is written, and fails if any write did: nothing is
 * marked in that wasn't written. playgo_stream_abort, or an open that fails, drops what is held, and chunks
 * are refused after that until the next arm or open. A sender that never says "darm" gets the write-behind
 * too, from its "dopen" on. */
#include <sys/time.h>

/* 0.48: 4096, was 6144, and at most DSB_DEFAULT_EARLY_MB before app.pkg is open. On 2026-11-28 a 220 GB pkg
 * (Sony's set-up: 14 s) had all 6144 MB held (566 chunks) when the stream came to take 13 MB for its CRC values,
 * and that was refused: "no memory for 3387402 CRC values", the open failed, Sony gave the install up. The
 * installs that worked had held 660 to 4284 MB at the open. What is held when an open fails or a stream is
 * aborted is now given back at once instead of kept as spares (dsb_fail). */
#define DSB_DEFAULT_MB 4096u
#define DSB_DEFAULT_EARLY_MB 2048u
#define DSB_DEFAULT_WRITERS 2           /* 0.47: was 8. With gathering, one writes while the other gathers its next run */
#define DSB_WRITERS_MAX 16
/* 0.47: gathering. Measured on the M.2 (m2-bigwrite-bench 0.2, console in game mode), one file, one writer:
 * 12 MB writes 953 MB/s, 64 MB 1015, 128 MB 1054, 512 MB 1111; a second writer on the file adds nothing.
 * So a writer now takes the lowest chunk held and every chunk held that follows it without a gap, up to
 * dstream_gather_mb (receiver.conf; 128 by default, 0: off, each chunk written by itself as before), copies
 * them into one buffer and writes them with one call. The buffers are the writers' own, outside the budget. */
#define DSB_DEFAULT_GATHER_MB 128u
#define DSB_GATHER_MAX_MB 512u
/* 0.56: what the writers do when app.pkg is written through the system's cache ("dstream_direct = 0").
 * 0.55 kept the O_DIRECT settings there: two writers, each copying up to 128 MB into its gather buffer and
 * summing it (CRC32C) before one pwrite. GTA VI, 210 GB, 2026-11-30: the buffer stayed full (3836 of 4096 MB),
 * the lanes waited for room 19211 times (20307 s: some 88 lane threads waiting at any moment), 939 MB/s, where
 * 16 MB cached writes from one thread of this app had measured 1384-1506 MB/s. A cached write is copied by
 * the kernel anyway, so the gather copy only costs there, and one file takes one writer at a time. So, cached:
 *   - one writer, and no gathering: each chunk (8-12 MB) is written as it is, lowest offset first;
 *   - (both ways) the CRC32C values are taken by the lane thread that brought the chunk, as it copies it in,
 *     and travel with the chunk: the writer only writes.
 * With O_DIRECT nothing changes but who sums: two writers, 128 MB gathered. receiver.conf's dstream_writers
 * and dstream_gather_mb still set either, both ways. */
#define DSB_CACHED_WRITERS 1
#define DSB_CACHED_GATHER_MB 0u
#define DSB_ARM_WAIT_S 60               /* armed, and no open for this long: what is held is dropped */
#define DSB_GRAIN (1u << 20)            /* buffers are whole MB, 64 KB aligned (O_DIRECT) */

typedef struct dsb_chunk {
    uint8_t *data;
    size_t cap, len;
    uint64_t off;
    uint32_t *crc;                      /* 0.56: room for a CRC32C a 64 KB piece of cap (NULL: none could be had) */
    size_t crc_n;                       /* 0.56: values in crc: the chunk's whole pieces, from its first (0: none taken) */
    struct dsb_chunk *next;             /* in the spare list */
} dsb_chunk_t;

enum { DSB_IDLE, DSB_ARMED, DSB_OPEN, DSB_FAILED };

static struct {
    pthread_mutex_t lock;
    pthread_cond_t work, room, idle;
    int state;
    char name[256];                     /* the pkg's file name: chunks come to /@dstream/<name>; "": any */
    dsb_chunk_t **heap;                 /* held, waiting for a writer: a min-heap on the offset */
    size_t n, heap_cap;
    dsb_chunk_t *spare;                 /* buffers to use again */
    uint64_t held;                      /* bytes of every buffer there is: held, being written and spare */
    uint64_t budget;
    uint64_t early;                     /* 0.48: the most held while app.pkg isn't open yet */
    int writers, busy, want;
    size_t gather;                      /* 0.47: bytes one write may gather; 0: off */
    uint64_t runs, run_chunks_max, run_bytes_max;   /* 0.47, for the report: writes made, the largest */
    int gather_no_memory;               /* 0.47: writers that got no gather buffer */
    int err;                            /* the first write that failed */
    uint64_t armed_us, opened_us;
    /* for the report */
    uint64_t peak, early_bytes, early_chunks, waits, waited_us, bytes, chunks;
    /* 0.56, for the report: where the writers' time went since app.pkg opened (summed over the writers), and
     * what the lane threads spent on each chunk (summed over the lanes; atomics, taken outside the lock) */
    uint64_t t_gather_us, t_crc_us, t_pwrite_us, t_idle_us;
    uint64_t lane_copy_us, lane_crc_us, lane_crc_chunks;
    int cached;                         /* 0.56: this install writes app.pkg through the system's cache */
} dsb = {.lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .room = PTHREAD_COND_INITIALIZER,
         .idle = PTHREAD_COND_INITIALIZER};

#ifdef PLAYGO_TEST
static unsigned dsb_test_delay_us;      /* tests: a slow drive, from this offset on */
static uint64_t dsb_test_slow_from = UINT64_MAX;
static int dsb_test_no_memory;          /* tests: every new buffer refused */
static unsigned dsb_test_arm_wait_ms;   /* tests: in place of DSB_ARM_WAIT_S */
static uint64_t dsb_test_order[8192];   /* tests: the offsets in the order they were written */
static size_t dsb_test_order_n;
#endif

static uint64_t dsb_arm_wait_us(void) {
#ifdef PLAYGO_TEST
    if (dsb_test_arm_wait_ms) return (uint64_t)dsb_test_arm_wait_ms * 1000u;
#endif
    return (uint64_t)DSB_ARM_WAIT_S * 1000000u;
}

static uint64_t dsb_now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void dsb_wait(pthread_cond_t *cond, unsigned ms) {            /* dsb.lock held */
    struct timeval now;
    gettimeofday(&now, NULL);
    struct timespec until;
    uint64_t ns = (uint64_t)now.tv_usec * 1000u + (uint64_t)ms * 1000000u;
    until.tv_sec = now.tv_sec + (time_t)(ns / 1000000000u);
    until.tv_nsec = (long)(ns % 1000000000u);
    pthread_cond_timedwait(cond, &dsb.lock, &until);
}

static const char *dsb_base(const char *path) {
    const char *slash = path ? strrchr(path, '/') : NULL;
    return slash ? slash + 1 : path ? path : "";
}

/* receiver.conf: "dstream_buffer_mb = N" (0: no buffer, every chunk written as it comes, as before),
 * "dstream_writers = N", "dstream_gather_mb = N", and how app.pkg is opened:
 *   "dstream_direct = 0" (0.56): through the system's cache; "dstream_direct = 1": O_DIRECT.
 *   0.55's "direct = 0" is still taken when there is no dstream_direct line, but that key is also the
 *   receiver's own (mux_receiver.c, live_keys: O_DIRECT for an ordinary send's big files), so one line
 *   switched both. dstream_direct is the stream's alone.
 * 0.56: read afresh at every install: a line taken out is back at its default (0.55 kept "direct = 0" until
 * the app was started again). */
unsigned playgo_dstream_default_mb = DSB_DEFAULT_MB;   /* 0.43: the payload receiver has ~600 MB in all: its main() sets this lower */
static void dsb_conf(void) {                                         /* dsb.lock held */
    unsigned mb = playgo_dstream_default_mb, writers = DSB_DEFAULT_WRITERS, gather_mb = DSB_DEFAULT_GATHER_MB;
    unsigned early_mb = DSB_DEFAULT_EARLY_MB;
    int writers_set = 0, gather_set = 0, direct_old = -1, direct_new = -1;
    char path[700], line[200];
    snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", pg_root);
    FILE *f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            unsigned v;
            if (sscanf(line, " dstream_buffer_mb = %u", &v) == 1) mb = v > 65536 ? 65536 : v;
            if (sscanf(line, " dstream_writers = %u", &v) == 1 && v >= 1) writers = v > DSB_WRITERS_MAX ? DSB_WRITERS_MAX : v, writers_set = 1;
            if (sscanf(line, " dstream_gather_mb = %u", &v) == 1) gather_mb = v > DSB_GATHER_MAX_MB ? DSB_GATHER_MAX_MB : v, gather_set = 1;
            if (sscanf(line, " dstream_early_mb = %u", &v) == 1 && v >= 16) early_mb = v;
            if (sscanf(line, " direct = %u", &v) == 1) direct_old = v != 0;
            if (sscanf(line, " dstream_direct = %u", &v) == 1) direct_new = v != 0;
            if (sscanf(line, " staging_probe = %u", &v) == 1) pf_staging_probe = v;
        }
        fclose(f);
    }
    int direct = direct_new >= 0 ? direct_new : direct_old >= 0 ? direct_old : 1;
    pf_no_odirect = !direct;
    dsb.cached = !direct;
    if (!direct) {                      /* 0.56: cached writes: one writer, nothing gathered, unless the file says */
        if (!writers_set) writers = DSB_CACHED_WRITERS;
        if (!gather_set) gather_mb = DSB_CACHED_GATHER_MB;
    }
    dsb.budget = (uint64_t)mb << 20;
    if (mb <= 256 && early_mb == DSB_DEFAULT_EARLY_MB) early_mb = mb / 3;
    dsb.early = (uint64_t)(early_mb < mb ? early_mb : mb) << 20;
    dsb.want = (int)writers;
    /* a small buffer (the payload receiver: 192 MB) can't feed large runs, and its memory is short: an
     * eighth of the budget at most, and no gathering below 32 MB */
    if (gather_mb > mb / 8) gather_mb = mb / 8;
    if (gather_mb < 32) gather_mb = 0;
    __atomic_store_n(&dsb.gather, (size_t)gather_mb << 20, __ATOMIC_RELAXED);
}

static void dsb_push(dsb_chunk_t *c) {                               /* dsb.lock held; room in heap made by caller */
    size_t i = dsb.n++;
    while (i > 0) {
        size_t up = (i - 1) / 2;
        if (dsb.heap[up]->off <= c->off) break;
        dsb.heap[i] = dsb.heap[up];
        i = up;
    }
    dsb.heap[i] = c;
}

static dsb_chunk_t *dsb_pop(void) {                                  /* dsb.lock held; n > 0 */
    dsb_chunk_t *top = dsb.heap[0], *last = dsb.heap[--dsb.n];
    size_t i = 0;
    for (;;) {
        size_t a = 2 * i + 1, b = a + 1, low = i;
        uint64_t lo = last->off;
        if (a < dsb.n && dsb.heap[a]->off < lo) low = a, lo = dsb.heap[a]->off;
        if (b < dsb.n && dsb.heap[b]->off < lo) low = b;
        if (low == i) break;
        dsb.heap[i] = dsb.heap[low];
        i = low;
    }
    if (dsb.n) dsb.heap[i] = last;
    return top;
}

static void dsb_free_chunk(dsb_chunk_t *c) {                         /* dsb.lock held */
    dsb.held -= c->cap;
    free(c->data);
    free(c->crc);
    free(c);
}

static void dsb_free_spares(void) {                                  /* dsb.lock held */
    while (dsb.spare) {
        dsb_chunk_t *c = dsb.spare;
        dsb.spare = c->next;
        dsb_free_chunk(c);
    }
}

static void dsb_drop_held(void) {                                    /* dsb.lock held */
    while (dsb.n) {
        dsb_chunk_t *c = dsb_pop();
        c->next = dsb.spare;
        dsb.spare = c;
    }
    pthread_cond_broadcast(&dsb.room);
}

static void dsb_fail(const char *why) {                              /* dsb.lock held */
    size_t dropped = dsb.n;
    dsb_drop_held();
    dsb_free_spares();                  /* 0.48: given back now: whatever comes next (a retry, another send) needs it */
    dsb.state = DSB_FAILED;
    pg_say("stream buffer: %s: %zu chunks held dropped; chunks refused until the next install", why, dropped);
}

/* A buffer for len bytes: a spare one, or a new one if the budget has room. NULL: none now (*hard: none
 * can be had, memory refused). dsb.lock held; may drop it while memory is taken. */
static uint64_t dsb_limit(void) {                                    /* dsb.lock held */
    return dsb.state == DSB_ARMED && dsb.early < dsb.budget ? dsb.early : dsb.budget;
}

static dsb_chunk_t *dsb_take(size_t len, int *hard) {
    *hard = 0;
    for (dsb_chunk_t **at = &dsb.spare; *at; at = &(*at)->next)
        if ((*at)->cap >= len) {
            dsb_chunk_t *c = *at;
            *at = c->next;
            return c;
        }
    size_t cap = (len + DSB_GRAIN - 1) / DSB_GRAIN * DSB_GRAIN;
    while (dsb.held + cap > dsb_limit() && dsb.spare) {              /* spares too small: let one go */
        dsb_chunk_t *c = dsb.spare;
        dsb.spare = c->next;
        dsb_free_chunk(c);
    }
    if (dsb.held + cap > dsb_limit()) return NULL;
    dsb.held += cap;                                                 /* taken now, so no one else takes it */
    pthread_mutex_unlock(&dsb.lock);
    dsb_chunk_t *c = calloc(1, sizeof(*c));
    void *data = NULL;
    int bad = !c;
#ifdef PLAYGO_TEST
    bad = bad || dsb_test_no_memory;
#endif
    if (!bad) bad = posix_memalign(&data, 65536, cap) != 0;
    /* 0.56: room for its pieces' CRC32C values (4 bytes a 64 KB piece: 768 bytes for 12 MB). Without it the
     * chunk is still taken, and the writer sums it as before. */
    uint32_t *crc = bad ? NULL : malloc((cap / PG_PIECE + 1) * sizeof(uint32_t));
    pthread_mutex_lock(&dsb.lock);
    if (bad) {
        dsb.held -= cap;
        free(c);
        *hard = 1;
        return NULL;
    }
    c->data = data;
    c->cap = cap;
    c->crc = crc;
    return c;
}

/* one chunk into app.pkg (the tests' pretend drive is slow here, whoever writes) */
static int dsb_write(const void *data, size_t len, uint64_t offset, const uint32_t *crcs, size_t crc_n, pf_wt_t *wt) {
#ifdef PLAYGO_TEST
    if (dsb_test_delay_us && offset >= dsb_test_slow_from) usleep(dsb_test_delay_us);
#endif
    return pf_stream_write_now(data, len, offset, crcs, crc_n, wt);
}

static void *dsb_writer(void *arg) {
    int me = (int)(intptr_t)arg;        /* 0.56: its number: only writers below dsb.want take chunks */
    uint8_t *gbuf = NULL;               /* 0.47: this writer's gather buffer */
    uint32_t *gcrc = NULL;              /* 0.56: the CRC32C values of the run gathered in it */
    size_t gcap = 0;
    int g_refused = 0;
    pthread_mutex_lock(&dsb.lock);
    for (;;) {
        while (!(dsb.state == DSB_OPEN && dsb.n > 0 && me < dsb.want)) {
            if (gbuf && (dsb.state == DSB_IDLE || dsb.state == DSB_FAILED)) {   /* the install is over: not kept */
                free(gbuf);
                free(gcrc);
                gbuf = NULL;
                gcrc = NULL;
                gcap = 0;
            }
            if (dsb.state == DSB_IDLE) g_refused = 0;
            /* 0.56: app.pkg is open and nothing is held: the writer waits for the lanes. Counted for the report,
             * unless another install was armed meanwhile (the wait began in the one before it). */
            int counted = dsb.state == DSB_OPEN && me < dsb.want;
            uint64_t i0 = counted ? dsb_now_us() : 0, install = dsb.armed_us;
            dsb_wait(&dsb.work, 1000);
            if (counted && install == dsb.armed_us) dsb.t_idle_us += dsb_now_us() - i0;
        }
        size_t gather = __atomic_load_n(&dsb.gather, __ATOMIC_RELAXED);
        if (gather > gcap && !g_refused) {                           /* the first run, or the conf asked for more */
            pthread_mutex_unlock(&dsb.lock);
            void *fresh = NULL;
            int bad = posix_memalign(&fresh, 65536, gather) != 0;
#ifdef PLAYGO_TEST
            if (!bad && dsb_test_no_memory) { free(fresh); bad = 1; }
#endif
            uint32_t *fresh_crc = bad ? NULL : malloc((gather / PG_PIECE + 1) * sizeof(uint32_t));   /* NULL: the run is summed here */
            pthread_mutex_lock(&dsb.lock);
            if (bad) {
                g_refused = 1;
                dsb.gather_no_memory++;
            } else {
                free(gbuf);
                free(gcrc);
                gbuf = fresh;
                gcrc = fresh_crc;
                gcap = gather;
            }
            continue;                                                /* the lock was let go: look again */
        }
        if (gather > gcap) gather = gcap;
        /* the lowest chunk held, and what is held that follows it without a gap */
        dsb_chunk_t *first = dsb_pop(), *last = first;
        first->next = NULL;
        size_t run_len = first->len, run_n = 1;
        while (dsb.n > 0 && dsb.heap[0]->off == first->off + run_len && run_len + dsb.heap[0]->len <= gather) {
            dsb_chunk_t *c = dsb_pop();
            c->next = NULL;
            last->next = c;
            last = c;
            run_len += c->len;
            run_n++;
        }
        dsb.busy++;
        pthread_cond_broadcast(&dsb.room);
#ifdef PLAYGO_TEST
        for (dsb_chunk_t *c = first; c; c = c->next)
            if (dsb_test_order_n < sizeof(dsb_test_order) / sizeof(dsb_test_order[0])) dsb_test_order[dsb_test_order_n++] = c->off;
#endif
        pthread_mutex_unlock(&dsb.lock);
        const uint8_t *from = first->data;
        /* 0.56: the CRC32C values the lane threads took travel with the chunks. One chunk: its own. A gathered
         * run: one after another while each chunk is whole pieces from the run's start; from the first that
         * isn't, the pieces are summed at the write, as all were before. */
        const uint32_t *crcs = first->crc_n ? first->crc : NULL;
        size_t crc_n = first->crc_n;
        uint64_t gather_us = 0;
        if (run_n > 1) {
            uint64_t g0 = dsb_now_us();
            size_t at = 0;
            int more = gcrc != NULL;
            crc_n = 0;
            for (dsb_chunk_t *c = first; c; c = c->next) {
                memcpy(gbuf + at, c->data, c->len);
                if (more && at == crc_n * PG_PIECE && c->crc_n) {
                    memcpy(gcrc + crc_n, c->crc, c->crc_n * sizeof(uint32_t));
                    crc_n += c->crc_n;
                    if (c->crc_n * PG_PIECE != c->len) more = 0;
                } else {
                    more = 0;
                }
                at += c->len;
            }
            from = gbuf;
            crcs = crc_n ? gcrc : NULL;
            gather_us = dsb_now_us() - g0;
        }
        pf_wt_t wt = {0, 0};
        int rc = dsb_write(from, run_len, first->off, crcs, crc_n, &wt);
        pthread_mutex_lock(&dsb.lock);
        dsb.busy--;
        if (rc && !dsb.err) {
            dsb.err = rc;
            pg_say("stream buffer: writing %zu bytes at %llu into app.pkg failed: %s", run_len, (unsigned long long)first->off, strerror(rc));
        }
        dsb.bytes += run_len;
        dsb.chunks += run_n;
        dsb.runs++;
        dsb.t_gather_us += gather_us;
        dsb.t_crc_us += wt.crc_us;
        dsb.t_pwrite_us += wt.pwrite_us;
        if (run_n > dsb.run_chunks_max) dsb.run_chunks_max = run_n;
        if (run_len > dsb.run_bytes_max) dsb.run_bytes_max = run_len;
        while (first) {
            dsb_chunk_t *next = first->next;
            first->next = dsb.spare;
            dsb.spare = first;
            first = next;
        }
        pthread_cond_broadcast(&dsb.room);
        if (!dsb.n && !dsb.busy) pthread_cond_broadcast(&dsb.idle);
    }
    return NULL;
}

static void dsb_start_writers(void) {                                /* dsb.lock held */
    while (dsb.writers < dsb.want) {
        pthread_t t;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 1024 * 1024);             /* the writes' own buffers may be on the stack (0.24's crash) */
        int ok = pthread_create(&t, &attr, dsb_writer, (void *)(intptr_t)dsb.writers) == 0;   /* 0.56: its number */
        pthread_attr_destroy(&attr);
        if (!ok) break;
        pthread_detach(t);
        dsb.writers++;
    }
}

static void dsb_begin(int state, const char *name) {                 /* dsb.lock held */
    dsb_drop_held();
    dsb_conf();
    dsb.state = state;
    snprintf(dsb.name, sizeof(dsb.name), "%s", name ? name : "");
    dsb.err = 0;
    dsb.armed_us = dsb_now_us();
    dsb.opened_us = 0;
    dsb.peak = dsb.early_bytes = dsb.early_chunks = dsb.waits = dsb.waited_us = dsb.bytes = dsb.chunks = 0;
    dsb.runs = dsb.run_chunks_max = dsb.run_bytes_max = 0;
    dsb.t_gather_us = dsb.t_crc_us = dsb.t_pwrite_us = dsb.t_idle_us = 0;                    /* 0.56 */
    __atomic_store_n(&dsb.lane_copy_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&dsb.lane_crc_us, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&dsb.lane_crc_chunks, 0, __ATOMIC_RELAXED);
    if (dsb.budget) dsb_start_writers();
}

/* "darm": the next chunks to /@dstream/<the pkg's name> are held until app.pkg is open */
/* 0.44: a stream install is open, opening or closing (the lane parking asks: bug2_suspend_exit.cpp) */
int playgo_stream_busy(void) {
    return pf_stream.ready || pf_stream_opening || pf_stream_closing;
}

#ifdef RECEIVER_PAYLOAD
extern void payload_smu_boost(int on);
#endif

int playgo_stream_arm(const char *path) {
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state == DSB_OPEN) {
        pthread_mutex_unlock(&dsb.lock);
        return EBUSY;
    }
    dsb_begin(DSB_ARMED, dsb_base(path));
    int none = dsb.budget == 0 || dsb.writers == 0;
    if (none) dsb.state = DSB_IDLE;
    int taking = dsb.want < dsb.writers ? dsb.want : dsb.writers;
    char gathering[64];
    if (dsb.gather) snprintf(gathering, sizeof(gathering), "up to %zu MB gathered a write", dsb.gather >> 20);
    else snprintf(gathering, sizeof(gathering), "each chunk written as it is");
    pg_say("stream buffer: %s for %s: up to %llu MB held (%llu MB until app.pkg is open), %d writer%s, %s, app.pkg %s, "
           "CRC32C taken on the lane threads",
           none ? "off" : "armed", dsb_base(path), (unsigned long long)(dsb.budget >> 20), (unsigned long long)(dsb.early >> 20),
           taking, taking == 1 ? "" : "s", gathering, dsb.cached ? "through the system's cache" : "with O_DIRECT");
    pthread_mutex_unlock(&dsb.lock);
#ifdef RECEIVER_PAYLOAD
    if (!none) payload_smu_boost(1);
#endif
    return none ? ENOTSUP : 0;
}

/* A chunk from a lane: held (answered at once) or, with no buffer, written as it comes. path: the lane's
 * /@dstream/<name> (NULL: from a lane that doesn't say). */
int playgo_stream_write_path(const char *path, const void *data, size_t len, uint64_t offset) {
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state == DSB_IDLE || dsb.budget == 0) {
        pthread_mutex_unlock(&dsb.lock);
        return dsb_write(data, len, offset, NULL, 0, NULL);
    }
    uint64_t t0 = 0;
    dsb_chunk_t *c = NULL;
    for (;;) {
        if (dsb.state == DSB_FAILED || dsb.state == DSB_IDLE) {
            pthread_mutex_unlock(&dsb.lock);
            return EIO;
        }
        if (path && dsb.name[0] && strcmp(dsb_base(path), dsb.name)) {
            pthread_mutex_unlock(&dsb.lock);
            return EBADF;
        }
        if (dsb.state == DSB_ARMED && dsb_now_us() - dsb.armed_us > dsb_arm_wait_us()) {
            dsb_fail("armed for a minute and app.pkg never opened");
            pthread_mutex_unlock(&dsb.lock);
            return ETIMEDOUT;
        }
        int hard;
        c = dsb_take(len, &hard);
        if (c) break;
        if (hard && dsb.state == DSB_OPEN && !dsb.n && !dsb.busy) {  /* no memory, nothing behind it: written as it comes */
            pthread_mutex_unlock(&dsb.lock);
            return dsb_write(data, len, offset, NULL, 0, NULL);
        }
        if (!t0) t0 = dsb_now_us(), dsb.waits++;
        dsb_wait(&dsb.room, 200);
    }
    if (t0) dsb.waited_us += dsb_now_us() - t0;
    pthread_mutex_unlock(&dsb.lock);
    uint64_t l0 = dsb_now_us();
    memcpy(c->data, data, len);
    c->len = len;
    c->off = offset;
    /* 0.56: the chunk's whole pieces are summed here, on the lane's own thread, from the copy that will be
     * written (0.55 summed them on the writer, the one thread everything waits for, while some 88 lane threads
     * waited for room). A chunk that doesn't begin on a piece gets none, and is summed at the write as before. */
    uint64_t l1 = dsb_now_us();
    c->crc_n = 0;
    if (c->crc && offset % PG_PIECE == 0) {
        size_t n = len / PG_PIECE;
        for (size_t i = 0; i < n; i++) c->crc[i] = pg_crc32c(c->data + i * PG_PIECE, PG_PIECE);
        c->crc_n = n;
        if (n) {
            __atomic_fetch_add(&dsb.lane_crc_us, dsb_now_us() - l1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&dsb.lane_crc_chunks, 1, __ATOMIC_RELAXED);
        }
    }
    __atomic_fetch_add(&dsb.lane_copy_us, l1 - l0, __ATOMIC_RELAXED);
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state == DSB_FAILED || dsb.state == DSB_IDLE) {         /* aborted while it was copied */
        dsb_free_chunk(c);                                           /* 0.48: not kept */
        pthread_mutex_unlock(&dsb.lock);
        return EIO;
    }
    if (dsb.n == dsb.heap_cap) {
        size_t cap = dsb.heap_cap ? dsb.heap_cap * 2 : 1024;
        dsb_chunk_t **grown = realloc(dsb.heap, cap * sizeof(*grown));
        if (!grown) {
            c->next = dsb.spare;
            dsb.spare = c;
            int state = dsb.state;
            pthread_mutex_unlock(&dsb.lock);
            return state == DSB_OPEN ? dsb_write(data, len, offset, NULL, 0, NULL) : ENOMEM;
        }
        dsb.heap = grown;
        dsb.heap_cap = cap;
    }
    if (dsb.state == DSB_ARMED) dsb.early_bytes += len, dsb.early_chunks++;
    dsb_push(c);
    uint64_t queued = 0;
    for (size_t i = 0; i < dsb.n; i++) queued += dsb.heap[i]->len;
    if (queued > dsb.peak) dsb.peak = queued;
    if (dsb.state == DSB_OPEN) pthread_cond_broadcast(&dsb.work);     /* 0.56: all of them: a signal could wake only a writer past dsb.want */
    pthread_mutex_unlock(&dsb.lock);
    return 0;
}

int playgo_stream_write(const void *data, size_t len, uint64_t offset) {
    return playgo_stream_write_path(NULL, data, len, offset);
}

static void dsb_before_open(const char *uri) {
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state != DSB_ARMED || (dsb.name[0] && strcmp(dsb.name, dsb_base(uri))))
        dsb_begin(DSB_ARMED, dsb_base(uri));        /* a sender that didn't arm it, or armed it for another pkg: nothing held kept */
    else if (!dsb.name[0]) snprintf(dsb.name, sizeof(dsb.name), "%s", dsb_base(uri));
    if (dsb.budget == 0 || dsb.writers == 0) dsb.state = DSB_IDLE;
    pthread_mutex_unlock(&dsb.lock);
}

static void dsb_after_open(int rc) {
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state == DSB_ARMED) {
        if (rc) {
            dsb_fail("app.pkg didn't open");
        } else {
            dsb.state = DSB_OPEN;
            dsb.opened_us = dsb_now_us();
            if (dsb.early_chunks)
                pg_say("stream buffer: app.pkg open after %.1f s; %.0f MB in %llu chunks came meanwhile, held, being written now",
                       (double)(dsb.opened_us - dsb.armed_us) / 1e6, (double)dsb.early_bytes / 1048576.0,
                       (unsigned long long)dsb.early_chunks);
            pthread_cond_broadcast(&dsb.work);
            pthread_cond_broadcast(&dsb.room);                       /* 0.48: lanes held at the early limit go on */
        }
    }
    pthread_mutex_unlock(&dsb.lock);
}

int playgo_stream_open(const char *uri, long asked_at) {
    /* 0.43: a "dopen" while a stream is open and still getting data is refused here, before the buffer
     * is touched. As it was, the second "dopen" re-armed the buffer (dropping what was held), was then
     * answered EBUSY, and that marked the buffer failed: the stream in progress lost its chunks and had
     * every later one refused. */
    pthread_mutex_lock(&pf_stream_lock);
    int in_use = pf_stream_opening || pf_stream_closing ||
                 (pf_stream.ready && pf_mono_s() - __atomic_load_n(&pf_stream_touched, __ATOMIC_RELAXED) <= PF_STREAM_IDLE_TAKEN_S);
    pthread_mutex_unlock(&pf_stream_lock);
    if (in_use) {
        pg_say("stream: %s: another stream is in use (EBUSY)", uri);
        return EBUSY;
    }
    dsb_before_open(uri);
    int rc = pf_stream_open_now(uri, asked_at);
    dsb_after_open(rc);
    return rc;
}

/* every chunk held written; returns the first write's error (0: all written) */
static int dsb_drain(void) {
    pthread_mutex_lock(&dsb.lock);
    while (dsb.state == DSB_OPEN && (dsb.n || dsb.busy)) dsb_wait(&dsb.idle, 1000);
    int err = dsb.err;
    if (dsb.state == DSB_ARMED) err = EBADF;                                  /* never opened */
    if (dsb.state == DSB_FAILED && !err) err = EIO;
    pthread_mutex_unlock(&dsb.lock);
    return err;
}

static void dsb_end(void) {
    pthread_mutex_lock(&dsb.lock);
    while (dsb.busy) dsb_wait(&dsb.idle, 1000);
    dsb_drop_held();
    dsb_free_spares();
    dsb.state = DSB_IDLE;
    dsb.name[0] = '\0';
    pthread_mutex_unlock(&dsb.lock);
}

/* stream verify v1, "dverify": everything held is written first, then what the stream wrote in bytes
 * [from_byte, to_byte) (0, 0: its whole body) is read back and compared. out takes up to max_ranges pairs of
 * u64 (offset, length), little-endian, of what must be sent again; *bad_pieces counts every piece not right
 * (more than the ranges hold: ask again after sending those). 0, or an errno (nothing listed then). The stream
 * stays open: chunks for the ranges are taken as any others. */
static int playgo_stream_verify_in(uint64_t from_byte, uint64_t to_byte, uint8_t *out, uint32_t max_ranges,
                                   uint32_t *count, uint32_t *bad_pieces);
int playgo_stream_verify(uint64_t from_byte, uint64_t to_byte, uint8_t *out, uint32_t max_ranges,
                         uint32_t *count, uint32_t *bad_pieces) {
    *count = *bad_pieces = 0;
    if (!pf_stream.ready) return EBADF;
    /* 0.45: counted like a write in flight, so a finish or an abort (the idle watchdog's too) waits for it */
    __atomic_add_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&pf_stream.ready, __ATOMIC_SEQ_CST) || __atomic_load_n(&pf_stream_closing, __ATOMIC_SEQ_CST)) {
        __atomic_sub_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
        return EBADF;
    }
    __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
    int rc = playgo_stream_verify_in(from_byte, to_byte, out, max_ranges, count, bad_pieces);
    __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
    __atomic_sub_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    return rc;
}

static int playgo_stream_verify_in(uint64_t from_byte, uint64_t to_byte, uint8_t *out, uint32_t max_ranges,
                                   uint32_t *count, uint32_t *bad_pieces) {
    pthread_mutex_lock(&dsb.lock);
    int buffered = dsb.state != DSB_IDLE;
    pthread_mutex_unlock(&dsb.lock);
    if (buffered) {
        int err = dsb_drain();
        if (err) return err;
    }
    uint64_t end = sv_body_end();
    uint64_t from = from_byte / PG_PIECE, to = to_byte ? (to_byte + PG_PIECE - 1) / PG_PIECE : end;
    if (from < 1) from = 1;                                  /* piece 0 is Sony's */
    if (to > end) to = end;
    sv_range_t *ranges = calloc(max_ranges ? max_ranges : 1, sizeof(*ranges));
    if (!ranges) return ENOMEM;
    uint64_t bad = 0;
    int rc = sv_verify(from, to, ranges, max_ranges, count, &bad);
    for (uint32_t i = 0; !rc && i < *count; i++) {
        memcpy(out + (size_t)i * 16, &ranges[i].off, 8);
        memcpy(out + (size_t)i * 16 + 8, &ranges[i].len, 8);
    }
    free(ranges);
    *bad_pieces = bad > 0xffffffffu ? 0xffffffffu : (uint32_t)bad;
    return rc;
}

/* the finish's own check: 0 when every body piece is written and read back right */
static int sv_finish_check(void) {
    if (!pf_stream.ready) return 0;                          /* pf_stream_finish_now answers that */
    sv_range_t first[8];
    uint32_t count = 0;
    uint64_t bad = 0;
    int rc = sv_verify(1, sv_body_end(), first, 8, &count, &bad);
    if (rc) {
        pg_say("stream verify: what landed couldn't be checked (%s): the install isn't finished, the stream is aborted", strerror(rc));
        return rc;
    }
    if (bad) {
        pg_say("stream verify: %llu body pieces aren't on the drive as they were sent (the first at byte %llu): "
               "nothing is marked in, the install isn't finished, the stream is aborted",
               (unsigned long long)bad, (unsigned long long)first[0].off);
        return EILSEQ;
    }
    pg_say("stream verify: every body piece is on the drive and reads back right (%.2f GB read back over %llu rounds, "
           "%llu piece writes failed on the way and were made good)", (double)pf_stream.sv_read_bytes / 1073741824.0,
           (unsigned long long)pf_stream.sv_rounds, (unsigned long long)pf_stream.sv_write_failed);
    if (sv_live_n)                                           /* 0.46 */
        pg_say("stream verify: %.2f GB of that was read back while the stream ran (%d threads; %llu pieces found wrong and "
               "%llu unreadable then, each sent again or the install would not have finished)",
               (double)__atomic_load_n(&sv_live_bytes, __ATOMIC_RELAXED) / 1073741824.0, sv_live_n,
               (unsigned long long)__atomic_load_n(&sv_live_wrong, __ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&sv_live_unreadable, __ATOMIC_RELAXED));
    return 0;
}

int playgo_stream_finish(void) {
    pthread_mutex_lock(&dsb.lock);
    int buffered = dsb.state != DSB_IDLE;
    pthread_mutex_unlock(&dsb.lock);
    if (buffered) {
        uint64_t t0 = dsb_now_us();
        int err = dsb_drain();
        pthread_mutex_lock(&dsb.lock);
        pg_say("stream buffer: %.1f GB written from memory by %d writers; the most held at once %.0f MB of %llu MB; "
               "the last of it written %.1f s after the sender's end; lanes waited for room %llu times, %.1f s in all",
               (double)dsb.bytes / 1073741824.0, dsb.writers, (double)dsb.peak / 1048576.0, (unsigned long long)(dsb.budget >> 20),
               (double)(dsb_now_us() - t0) / 1e6, (unsigned long long)dsb.waits, (double)dsb.waited_us / 1e6);
        if (dsb.opened_us) {                                /* 0.51: the write rate by itself (the stream's own line has the read-back in it) */
            double wrote_s = (double)(dsb_now_us() - dsb.opened_us) / 1e6;
            pg_say("stream buffer: writing took %.1f s from app.pkg's opening to the last write: %.0f MB/s",
                   wrote_s, wrote_s > 0.001 ? (double)dsb.bytes / 1048576.0 / wrote_s : 0.0);
        }
        if (dsb.opened_us) {                                /* 0.56: where the time went */
            double open_s = (double)(dsb_now_us() - dsb.opened_us) / 1e6;
            int taking = dsb.want < dsb.writers ? dsb.want : dsb.writers;
            double in_pwrite = (double)dsb.t_pwrite_us / 1e6;
            pg_say("stream buffer: the writer's time, app.pkg open %.1f s, %d writer%s (their seconds added up), app.pkg written %s: "
                   "in pwrite %.1f s (%.0f MB/s while in it%s), gathering %.1f s, CRC32C on the writer %.1f s, waiting for a chunk %.1f s",
                   open_s, taking, taking == 1 ? "" : "s", dsb.cached ? "through the system's cache" : "with O_DIRECT",
                   in_pwrite, in_pwrite > 0.001 ? (double)dsb.bytes / 1048576.0 / in_pwrite : 0.0,
                   taking == 1 ? "" : "; with more than one writer that has their waits for each other in it",
                   (double)dsb.t_gather_us / 1e6, (double)dsb.t_crc_us / 1e6, (double)dsb.t_idle_us / 1e6);
            pg_say("stream buffer: on the lane threads (their seconds added up): copying the chunks in %.1f s, their CRC32C %.1f s "
                   "(%llu of %llu chunks summed there)",
                   (double)__atomic_load_n(&dsb.lane_copy_us, __ATOMIC_RELAXED) / 1e6,
                   (double)__atomic_load_n(&dsb.lane_crc_us, __ATOMIC_RELAXED) / 1e6,
                   (unsigned long long)__atomic_load_n(&dsb.lane_crc_chunks, __ATOMIC_RELAXED), (unsigned long long)dsb.chunks);
        }
        if (dsb.gather)
            pg_say("stream buffer: gathering up to %zu MB a write: %llu chunks went in as %llu writes, %.1f MB a write on average; "
                   "the largest %.0f MB of %llu chunks%s",
                   dsb.gather >> 20, (unsigned long long)dsb.chunks, (unsigned long long)dsb.runs,
                   dsb.runs ? (double)dsb.bytes / 1048576.0 / (double)dsb.runs : 0.0, (double)dsb.run_bytes_max / 1048576.0,
                   (unsigned long long)dsb.run_chunks_max, dsb.gather_no_memory ? "; a writer had no memory for its gather buffer and wrote chunk by chunk" : "");
        else
            pg_say("stream buffer: gathering off: %llu chunks, each written by itself", (unsigned long long)dsb.chunks);
        pthread_mutex_unlock(&dsb.lock);
        if (err) {
            pg_say("stream buffer: not every chunk was written (%s): the install isn't finished, the stream is aborted", strerror(err));
            dsb_end();
            pf_stream_abort_now();
            return err;
        }
    }
    /* stream verify v1. Counted like a write in flight (0.45), so an abort from elsewhere (the sender's
     * "dabort", the idle watchdog) waits for the read-back instead of freeing the bits under it. */
    int bad = 0;
    __atomic_add_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&pf_stream.ready, __ATOMIC_SEQ_CST) && !__atomic_load_n(&pf_stream_closing, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
        bad = sv_finish_check();
        __atomic_store_n(&pf_stream_touched, pf_mono_s(), __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&pf_stream_users, 1, __ATOMIC_SEQ_CST);
    if (bad) {
        dsb_end();
        pf_stream_abort_in(bad == EILSEQ ? "body pieces are missing from the drive or read back wrong"
                                         : "what landed couldn't be checked");
#ifdef RECEIVER_PAYLOAD
        payload_smu_boost(0);
#endif
        return bad;
    }
    int rc = pf_stream_finish_now();
    dsb_end();
#ifdef RECEIVER_PAYLOAD
    payload_smu_boost(0);
#endif
    return rc;
}

int playgo_stream_abort(void) {
    pthread_mutex_lock(&dsb.lock);
    if (dsb.state != DSB_IDLE) dsb_fail("aborted");
    while (dsb.busy) dsb_wait(&dsb.idle, 1000);
    dsb_free_spares();
    pthread_mutex_unlock(&dsb.lock);
#ifdef RECEIVER_PAYLOAD
    payload_smu_boost(0);
#endif
    return pf_stream_abort_now();
}
/* ==== end of stream buffer v1 ==== */

#if defined(PLAYGO_TEST) && !defined(PLAYGO_HARNESS)
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    snprintf(pg_root, sizeof(pg_root), "%s", argv[1]);
    pg_act(atoi(argv[2]));
    return 0;
}
#elif !defined(PLAYGO_TEST)
void playgo_start(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, pg_thread, NULL) == 0) pthread_detach(thread);
}
#endif
