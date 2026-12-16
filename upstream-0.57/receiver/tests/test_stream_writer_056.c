/* Receiver app 0.56: the stream buffer's writer (PC test).
 *
 * What 0.56 changed in src/playgo_fill.c and what is checked here:
 *   - the CRC32C values are taken on the lane threads and travel with the chunks: app.crc's table must be
 *     exactly what an independent CRC32C of the pkg gives, for every piece a chunk covered whole, whichever
 *     way the chunk was written (by itself, gathered, with no buffer at all, past the FIH/SC tail);
 *   - written through the system's cache (dstream_direct = 0, or 0.55's direct = 0): one writer, nothing gathered,
 *     unless receiver.conf says otherwise; with O_DIRECT: two writers, 128 MB gathered, as 0.47-0.55;
 *   - a writer past dstream_writers takes nothing, and the one that may is woken;
 *   - what lands in app.pkg is byte for byte what was sent, below the tail, and nothing at or past it.
 *
 * It stands in for pf_stream_open_in (which needs Sony's download task): the stream's fields are set here.
 *
 * From the folder that holds src/ and fixes/ (the receiver-app-0.56 tree):
 *   gcc -std=gnu11 -O1 -msse4.2 -Wall -Wextra -pthread -o /tmp/test_stream_writer_056 tests/test_stream_writer_056.c && /tmp/test_stream_writer_056
 */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"

static int checks, failed;
#define CHECK(ok, ...) do { checks++; if (!(ok)) { failed++; printf("FAIL  "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* CRC32C a bit at a time: nothing in common with pg_crc32c_hw */
static uint32_t ref_crc32c(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

#define MB (1024u * 1024u)
static uint8_t *pkg;                    /* the pkg as the sender has it */
static uint64_t pkg_size, tail_piece;
static uint32_t *ref_crc;
static char root[400], app_pkg[600];

typedef struct { uint64_t off; size_t len; } piece_t;
static piece_t *pieces;
static size_t n_pieces_sent, next_piece;
static pthread_mutex_t next_lock = PTHREAD_MUTEX_INITIALIZER;
static int lane_errors;

static void *lane(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&next_lock);
        size_t i = next_piece < n_pieces_sent ? next_piece++ : (size_t)-1;
        pthread_mutex_unlock(&next_lock);
        if (i == (size_t)-1) return NULL;
        /* a lane's buffer is its own, 64 KB aligned, as in serve() */
        void *buf = NULL;
        if (posix_memalign(&buf, 65536, pieces[i].len + 65536)) { __atomic_fetch_add(&lane_errors, 1, __ATOMIC_RELAXED); return NULL; }
        memcpy(buf, pkg + pieces[i].off, pieces[i].len);
        int rc = playgo_stream_write_path("/@dstream/test.pkg", buf, pieces[i].len, pieces[i].off);
        if (rc) __atomic_fetch_add(&lane_errors, 1, __ATOMIC_RELAXED);
        free(buf);
    }
}

static void conf(const char *text) {
    char path[700];
    snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", root);
    if (!text) { unlink(path); return; }
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
}

/* the body from 64 KB to the pkg's end, in chunk_a / chunk_b pieces turn about, handed out in a stirred order */
static void cut(size_t chunk_a, size_t chunk_b, int odd) {
    free(pieces);
    pieces = calloc(pkg_size / 65536 + 8, sizeof(*pieces));
    n_pieces_sent = 0;
    uint64_t at = 65536;
    for (int k = 0; at < pkg_size; k++) {
        size_t len = k % 2 ? chunk_b : chunk_a;
        if (odd && k == 3) len += 1000;                 /* not whole pieces: its last part has no CRC of its own */
        if (at + len > pkg_size) len = (size_t)(pkg_size - at);
        pieces[n_pieces_sent].off = at;
        pieces[n_pieces_sent++].len = len;
        at += len;
        if (odd && k == 3) at = (at + 65535) / 65536 * 65536 + 65536;   /* and a gap after it */
    }
    unsigned seed = 12345;
    for (size_t i = n_pieces_sent; i > 1; i--) {        /* stirred, but never far from in order (as lanes bring them) */
        seed = seed * 1103515245u + 12345u;
        size_t a = i - 1, b = a - (seed >> 16) % (a < 6 ? a + 1 : 6);
        piece_t t = pieces[a]; pieces[a] = pieces[b]; pieces[b] = t;
    }
    next_piece = 0;
}

/* what pf_stream_open_in leaves behind, without Sony */
static void open_stream(void) {
    int fd = open(app_pkg, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (ftruncate(fd, (off_t)pkg_size) != 0) abort();
    memset(&pf_stream, 0, sizeof(pf_stream));
    pf_stream.app_pkg_fd = fd;
    pf_stream.plain_fd = -1;
    pf_stream.file_size = pkg_size;
    pf_stream.n_pieces = (pkg_size + PG_PIECE - 1) / PG_PIECE;
    pf_stream.crc_buf = calloc(pf_stream.n_pieces, sizeof(uint32_t));
    pf_stream.sv_have = calloc(pf_stream.n_pieces / 8 + 1, 1);
    pf_stream.sv_ok = calloc(pf_stream.n_pieces / 8 + 1, 1);
    pf_stream.sv_tail = tail_piece;
    pf_direct_write_probed = 1;
    __atomic_store_n(&pf_stream.ready, 1, __ATOMIC_SEQ_CST);
}

static void close_stream(void) {
    __atomic_store_n(&pf_stream.ready, 0, __ATOMIC_SEQ_CST);
    close(pf_stream.app_pkg_fd);
    free(pf_stream.crc_buf);
    sv_free();
    pf_stream.crc_buf = NULL;
}

typedef struct {
    const char *name, *conf;
    size_t chunk_a, chunk_b;
    int odd;                            /* one chunk that isn't whole pieces, and a gap */
    int early;                          /* chunks sent before app.pkg is open */
    int want, gather_mb, cached, buffered;
} run_t;

static void run(const run_t *r) {
    printf("-- %s\n", r->name);
    conf(r->conf);
    cut(r->chunk_a, r->chunk_b, r->odd);
    lane_errors = 0;
    int armed = playgo_stream_arm("/data/prospero-sender/install/test.pkg");
    CHECK(armed == (r->buffered ? 0 : ENOTSUP), "%s: arm answered %d", r->name, armed);
    if (r->buffered) {
        CHECK(dsb.want == r->want, "%s: %d writers asked for, expected %d", r->name, dsb.want, r->want);
        CHECK((int)(dsb.gather >> 20) == r->gather_mb, "%s: gathering %zu MB, expected %d", r->name, dsb.gather >> 20, r->gather_mb);
        CHECK(dsb.cached == r->cached && pf_no_odirect == r->cached, "%s: cached %d / no O_DIRECT %d, expected %d", r->name, dsb.cached, pf_no_odirect, r->cached);
    }
    enum { LANES = 8 };
    pthread_t t[LANES];
    uint64_t t0 = dsb_now_us();
    if (r->buffered && r->early) {
        /* a few chunks before app.pkg is open: held, their CRC32C taken, nothing written */
        for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, lane, NULL);
        usleep(200000);
        CHECK(pf_stream.ready == 0 && dsb.bytes == 0, "%s: nothing is written before app.pkg is open", r->name);
        open_stream();
        dsb_after_open(0);
        for (int i = 3; i < LANES; i++) pthread_create(&t[i], NULL, lane, NULL);
    } else {
        open_stream();
        if (r->buffered) dsb_after_open(0);
        for (int i = 0; i < LANES; i++) pthread_create(&t[i], NULL, lane, NULL);
    }
    for (int i = 0; i < LANES; i++) pthread_join(t[i], NULL);
    int err = r->buffered ? dsb_drain() : 0;
    double took = (double)(dsb_now_us() - t0) / 1e6;
    CHECK(err == 0 && lane_errors == 0, "%s: drain %d, lane errors %d", r->name, err, lane_errors);
    CHECK(took < 60.0, "%s: took %.1f s (a writer that wasn't woken?)", r->name, took);

    /* app.pkg: what was sent below the tail, nothing at or past it, nothing where nothing was sent */
    uint8_t *got = malloc(pkg_size), *sent = calloc(pkg_size, 1);
    uint8_t *crc_due = calloc(pf_stream.n_pieces, 1);
    uint64_t tail_at = tail_piece * PG_PIECE, sent_bytes = 0, whole_chunks = 0;
    for (size_t i = 0; i < n_pieces_sent; i++) {
        uint64_t off = pieces[i].off, end = off + pieces[i].len, upto = end < tail_at ? end : tail_at;
        if (off < upto) memcpy(sent + off, pkg + off, (size_t)(upto - off));
        sent_bytes += pieces[i].len;
        if (off % PG_PIECE == 0) {
            whole_chunks++;
            for (uint64_t p = off / PG_PIECE; p < pf_stream.n_pieces && p * PG_PIECE + sv_piece_len(p) <= end; p++) crc_due[p] = 1;
        }
    }
    ssize_t n = pread(pf_stream.app_pkg_fd, got, pkg_size, 0);
    CHECK(n == (ssize_t)pkg_size && !memcmp(got, sent, pkg_size), "%s: app.pkg is what was sent, below the tail only", r->name);
    uint64_t wrong = 0, extra = 0, unmarked = 0, due = 0;
    for (uint64_t p = 0; p < pf_stream.n_pieces; p++) {
        if (crc_due[p]) {
            due++;
            if (pf_stream.crc_buf[p] != ref_crc[p]) wrong++;
            if (p < tail_piece && !sv_bit(pf_stream.sv_have, p)) unmarked++;
        } else if (pf_stream.crc_buf[p]) {
            extra++;
        }
    }
    CHECK(wrong == 0, "%s: %llu of %llu CRC32C values differ from the pkg's own", r->name, (unsigned long long)wrong, (unsigned long long)due);
    CHECK(extra == 0, "%s: %llu pieces no chunk covered whole have a CRC32C", r->name, (unsigned long long)extra);
    CHECK(unmarked == 0, "%s: %llu body pieces written whole aren't marked", r->name, (unsigned long long)unmarked);
    CHECK(due > tail_piece && crc_due[pf_stream.n_pieces - 1], "%s: the tail's pieces and the short last one were sent (%llu due)", r->name, (unsigned long long)due);
    if (r->buffered) {
        uint64_t on_lanes = __atomic_load_n(&dsb.lane_crc_chunks, __ATOMIC_RELAXED);
        CHECK(dsb.bytes == sent_bytes && dsb.chunks == n_pieces_sent, "%s: %llu bytes in %llu chunks went through the buffer, %llu in %zu sent",
              r->name, (unsigned long long)dsb.bytes, (unsigned long long)dsb.chunks, (unsigned long long)sent_bytes, n_pieces_sent);
        CHECK(on_lanes == whole_chunks, "%s: %llu chunks summed on the lanes, %llu began on a piece", r->name,
              (unsigned long long)on_lanes, (unsigned long long)whole_chunks);
        if (!r->gather_mb) CHECK(dsb.runs == dsb.chunks && dsb.t_gather_us == 0, "%s: nothing gathered: %llu writes for %llu chunks", r->name,
                                 (unsigned long long)dsb.runs, (unsigned long long)dsb.chunks);
        CHECK(dsb.t_pwrite_us > 0, "%s: the time in pwrite was taken", r->name);
        /* the writer sums only what the lanes couldn't: the pkg's short last piece (one piece), not 128 MB runs */
        printf("   %.2f s; writers %d, %llu writes for %llu chunks; pwrite %.3f s, gather %.3f s, CRC on the writer %.4f s, idle %.3f s; lanes: copy %.3f s, CRC %.3f s\n",
               took, dsb.want, (unsigned long long)dsb.runs, (unsigned long long)dsb.chunks, (double)dsb.t_pwrite_us / 1e6,
               (double)dsb.t_gather_us / 1e6, (double)dsb.t_crc_us / 1e6, (double)dsb.t_idle_us / 1e6,
               (double)dsb.lane_copy_us / 1e6, (double)dsb.lane_crc_us / 1e6);
        if (!r->odd) CHECK(dsb.t_crc_us < dsb.lane_crc_us / 20 + 2000, "%s: the writer summed for %.4f s, the lanes for %.3f s", r->name,
                           (double)dsb.t_crc_us / 1e6, (double)dsb.lane_crc_us / 1e6);
    }
    free(got);
    free(sent);
    free(crc_due);
    if (r->buffered) dsb_end();
    close_stream();
}

int main(void) {
    snprintf(root, sizeof(root), "/tmp/test_stream_writer_056.%d", (int)getpid());
    char cmd[900];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s/data/prospero-sender'", root);
    if (system(cmd) != 0) return 2;
    snprintf(pg_root, sizeof(pg_root), "%s", root);
    snprintf(app_pkg, sizeof(app_pkg), "%s/app.pkg", root);

    pkg_size = 200ull * MB + 30000;                     /* a short last piece */
    tail_piece = (168ull * MB) / PG_PIECE;              /* the FIH/SC tail: Sony's */
    pkg = malloc(pkg_size);
    uint64_t x = 0x9E3779B97F4A7C15ull;
    for (uint64_t i = 0; i + 8 <= pkg_size; i += 8) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        memcpy(pkg + i, &x, 8);
    }
    for (uint64_t i = pkg_size & ~7ull; i < pkg_size; i++) pkg[i] = (uint8_t)i;
    uint64_t np = (pkg_size + PG_PIECE - 1) / PG_PIECE;
    ref_crc = calloc(np, sizeof(uint32_t));
    for (uint64_t p = 0; p < np; p++) {
        uint64_t at = p * PG_PIECE;
        ref_crc[p] = ref_crc32c(pkg + at, at + PG_PIECE <= pkg_size ? PG_PIECE : (size_t)(pkg_size - at));
    }

    static const run_t runs[] = {
        {"O_DIRECT (no conf line): two writers, 128 MB gathered, as 0.47-0.55", NULL, 8 * MB, 8 * MB, 0, 1, 2, 128, 0, 1},
        {"dstream_direct = 0: one writer, nothing gathered (after a run that started two)", "dstream_direct = 0\n", 8 * MB, 8 * MB, 0, 1, 1, 0, 1, 1},
        {"0.55's direct = 0 still switches it", "dstream_verify_live = 0\ndirect = 0\n", 12 * MB, 8 * MB, 0, 0, 1, 0, 1, 1},
        {"dstream_direct = 1 wins over direct = 0", "direct = 0\ndstream_direct = 1\n", 12 * MB, 8 * MB, 0, 1, 2, 128, 0, 1},
        {"the line taken out: O_DIRECT again", "dstream_verify_pct = 0\n", 12 * MB, 12 * MB, 0, 0, 2, 128, 0, 1},
        {"cached, but receiver.conf asks for 2 writers and 64 MB", "dstream_direct = 0\ndstream_writers = 2\ndstream_gather_mb = 64\n", 12 * MB, 8 * MB, 0, 1, 2, 64, 1, 1},
        {"cached, a small buffer: the lanes wait for room", "dstream_direct = 0\ndstream_buffer_mb = 48\n", 8 * MB, 8 * MB, 0, 1, 1, 0, 1, 1},
        {"gathered, with a chunk that isn't whole pieces and a gap", "dstream_direct = 1\n", 8 * MB, 12 * MB, 1, 1, 2, 128, 0, 1},
        {"cached, with a chunk that isn't whole pieces and a gap", "dstream_direct = 0\n", 8 * MB, 12 * MB, 1, 0, 1, 0, 1, 1},
        {"no buffer at all (dstream_buffer_mb = 0): summed at the write, as before", "dstream_buffer_mb = 0\n", 8 * MB, 12 * MB, 0, 0, 0, 0, 0, 0},
    };
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) run(&runs[i]);

    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0) printf("(left %s)\n", root);
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}
