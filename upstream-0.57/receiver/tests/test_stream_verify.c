/* Stream verify v1: what the stream wrote is read back, and what is missing or wrong is listed to be sent
 * again (src/playgo_fill.c), on the PC.
 * Build and run (WSL, or any Linux), from the source tree's folder (the one holding src/ and tests/):
 *   cd <source folder> && gcc -std=gnu11 -O1 -msse4.2 -Wall -Wextra -pthread -o /tmp/test_stream_verify tests/test_stream_verify.c && /tmp/test_stream_verify
 * A pretend FIH pkg (a header that says where its tail begins) is streamed in 4 MB chunks, the tail's
 * chunks included, as the sender does. The pretend drive refuses writes, lands a piece wrong, and fails
 * to read one back; each time the check must list exactly that, take it again, and only then pass. */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"

static int failures;
#define CHECK(cond, what) do { if (cond) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); failures++; } } while (0)

#define CHUNK (4u << 20)
#define BODY_CHUNKS 24u                  /* 96 MB of body */
#define TAIL_BYTES (5u << 20)            /* then a 5 MB tail, and 1000 bytes more (a short last piece) */
static char dir[64], pkg_path[200], staging_path[300];
static uint8_t *source;
static uint64_t pkg_size, tail_at;

static uint8_t byte_at(uint64_t at) {
    uint32_t x = (uint32_t)(at / 5) ^ 0x9e3779b9u;
    x ^= x >> 15, x *= 0x2c1b3c6du, x ^= x >> 12;
    return (uint8_t)(x >> 8);
}

static void conf(const char *text) {
    char path[300];
    snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", dir);
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
}

static void fake_open(void) {
    int fd = open(pkg_path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (ftruncate(fd, (off_t)pkg_size) != 0) perror("ftruncate");
    pthread_mutex_lock(&pf_stream_lock);
    memset(&pf_stream, 0, sizeof(pf_stream));
    pf_stream.app_pkg_fd = fd;
    pf_stream.file_size = pkg_size;
    pf_stream.n_pieces = (pkg_size + PG_PIECE - 1) / PG_PIECE;
    pf_stream.crc_buf = calloc(pf_stream.n_pieces, sizeof(uint32_t));
    pf_stream.has_crc = 1;
    snprintf(pf_stream.uri, sizeof(pf_stream.uri), "/user/data/prospero-sender/install/game.pkg");
    clock_gettime(CLOCK_MONOTONIC, &pf_stream.t0);
    sv_begin(pkg_path, staging_path);
    pf_stream.ready = 1;
    pthread_mutex_unlock(&pf_stream_lock);
}

static void fake_close(void) {
    if (pf_stream.app_pkg_fd >= 0) close(pf_stream.app_pkg_fd);
    free(pf_stream.crc_buf);
    sv_free();
    memset(&pf_stream, 0, sizeof(pf_stream));
    pf_stream.app_pkg_fd = -1;
}

/* the sender's body: every chunk from 65536 to the pkg's last whole piece (the tail's too), but `skip` */
static int send_body(const char *path, int skip_chunk) {
    int refused = 0;
    uint64_t end = pkg_size & ~65535ull;
    unsigned k = 0;
    for (uint64_t at = PG_PIECE; at < end; at += CHUNK, k++) {
        size_t len = end - at < CHUNK ? (size_t)(end - at) : CHUNK;
        if ((int)k == skip_chunk) continue;
        if (playgo_stream_write_path(path, source + at, len, at)) refused++;
    }
    return refused;
}

/* the drive's bytes against the pkg's, for bytes [from, to) */
static int same(uint64_t from, uint64_t to) {
    int fd = open(pkg_path, O_RDONLY);
    uint8_t *got = malloc((size_t)(to - from));
    int right = fd >= 0 && pread(fd, got, (size_t)(to - from), (off_t)from) == (ssize_t)(to - from) &&
                !memcmp(got, source + from, (size_t)(to - from));
    free(got);
    if (fd >= 0) close(fd);
    return right;
}
static int zero(uint64_t from, uint64_t to) {
    int fd = open(pkg_path, O_RDONLY);
    uint8_t *got = malloc((size_t)(to - from));
    int right = fd >= 0 && pread(fd, got, (size_t)(to - from), (off_t)from) == (ssize_t)(to - from);
    for (uint64_t i = 0; right && i < to - from; i++) right = got[i] == 0;
    free(got);
    if (fd >= 0) close(fd);
    return right;
}

static uint8_t answer[1024 * 16];
static uint32_t n_ranges, n_bad;
static uint64_t r_off(uint32_t i) { uint64_t v; memcpy(&v, answer + i * 16, 8); return v; }
static uint64_t r_len(uint32_t i) { uint64_t v; memcpy(&v, answer + i * 16 + 8, 8); return v; }
static int verify(void) { return playgo_stream_verify(PG_PIECE, tail_at, answer, 1024, &n_ranges, &n_bad); }

/* what the sender does with the answer: those bytes again */
static void resend(void) {
    uint32_t n = n_ranges;
    uint64_t off[1024], len[1024];
    for (uint32_t i = 0; i < n; i++) off[i] = r_off(i), len[i] = r_len(i);
    for (uint32_t i = 0; i < n; i++)
        for (uint64_t at = off[i]; at < off[i] + len[i]; at += CHUNK) {
            size_t part = off[i] + len[i] - at < CHUNK ? (size_t)(off[i] + len[i] - at) : CHUNK;
            playgo_stream_write_path("/@dstream/game.pkg", source + at, part, at);
        }
}

int main(void) {
    snprintf(dir, sizeof(dir), "/tmp/stream-verify-XXXXXX");
    if (!mkdtemp(dir)) return 2;
    snprintf(pg_root, sizeof(pg_root), "%s", dir);
    char sub[300];
    snprintf(sub, sizeof(sub), "%s/data", dir);
    mkdir(sub, 0777);
    snprintf(sub, sizeof(sub), "%s/data/prospero-sender", dir);
    mkdir(sub, 0777);
    snprintf(pkg_path, sizeof(pkg_path), "%s/app.pkg", dir);
    snprintf(staging_path, sizeof(staging_path), "%s/staging.pkg", dir);
    tail_at = PG_PIECE + (uint64_t)BODY_CHUNKS * CHUNK;
    pkg_size = tail_at + TAIL_BYTES + 1000;
    source = malloc(pkg_size);
    for (uint64_t i = 0; i < pkg_size; i++) source[i] = byte_at(i);
    uint64_t chunk_len = tail_at - PG_PIECE;
    memcpy(source, "\x7f" "FIH", 4);
    memcpy(source + 0x18, &chunk_len, 8);
    memcpy(source + 0x58, &tail_at, 8);
    FILE *f = fopen(staging_path, "wb");                 /* the sparse staging file: the head is enough here */
    fwrite(source, 1, 1 << 20, f);
    fclose(f);
    uint64_t tail_piece = tail_at / PG_PIECE;

    for (int buffered = 0; buffered < 2; buffered++) {
        printf("%s\n", buffered ? "---- with the stream buffer (chunks answered before they are written) ----"
                                : "---- without the stream buffer (dstream_buffer_mb = 0) ----");
        conf(buffered ? "dstream_buffer_mb = 64\ndstream_writers = 4\n" : "dstream_buffer_mb = 0\n");

        printf("a clean send:\n");
        playgo_stream_arm("/data/prospero-sender/install/game.pkg");
        dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
        CHECK(pf_stream.sv_tail == tail_piece, "the tail's place is read from the pkg's header at the open");
        CHECK(send_body("/@dstream/game.pkg", -1) == 0, "every chunk taken, the tail's too");
        CHECK(verify() == 0 && n_ranges == 0 && n_bad == 0, "the check: nothing to send again");
        CHECK(same(PG_PIECE, tail_at), "the body is on the drive");
        CHECK(zero(tail_at, pkg_size) && zero(0, PG_PIECE), "piece 0 and the tail weren't touched: they are Sony's");
        CHECK(pf_stream.sv_tail_skipped == (pkg_size & ~65535ull) - tail_at, "what came for the tail was counted, not written");
        uint64_t read_before = pf_stream.sv_read_bytes;
        CHECK(verify() == 0 && n_bad == 0 && pf_stream.sv_read_bytes == read_before, "asked again: nothing is read twice");
        CHECK(sv_finish_check() == 0, "the finish's own check passes");
        dsb_end(), fake_close();

        printf("writes refused in the body (what was taken for the tail before):\n");
        playgo_stream_arm("/data/prospero-sender/install/game.pkg");
        dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
        sv_test_refuse_from = 200, sv_test_refuse_to = 230;      /* 30 pieces across a chunk's edge */
        sv_test_refuse_times = 30;
        CHECK(send_body("/@dstream/game.pkg", -1) == 0, "the chunks are still taken (the sender isn't stopped)");
        CHECK(verify() == 0 && n_ranges == 1 && n_bad == 30 && r_off(0) == 200ull * PG_PIECE && r_len(0) == 30ull * PG_PIECE,
              "the check lists exactly the 30 pieces that never went in");
        CHECK(sv_finish_check() == EILSEQ, "a finish now is refused: nothing would be marked in");
        resend();
        CHECK(verify() == 0 && n_ranges == 0 && n_bad == 0, "sent again: the check passes");
        CHECK(same(PG_PIECE, tail_at) && sv_finish_check() == 0, "the body is whole, the finish's check passes");
        dsb_end(), fake_close();

        printf("a piece that lands on the drive wrong, and one the drive can't read back:\n");
        playgo_stream_arm("/data/prospero-sender/install/game.pkg");
        dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
        sv_test_garble_piece = 700, sv_test_garble_armed = 1;
        sv_test_unreadable_piece = 1100, sv_test_unreadable_times = 1;      /* its window fails, then the piece alone */
        send_body("/@dstream/game.pkg", -1);
        CHECK(verify() == 0 && n_ranges == 2 && n_bad == 2 && r_off(0) == 700ull * PG_PIECE && r_len(0) == PG_PIECE &&
              r_off(1) == 1100ull * PG_PIECE && r_len(1) == PG_PIECE, "the check lists those two pieces and no others");
        resend();
        CHECK(verify() == 0 && n_bad == 0 && same(PG_PIECE, tail_at), "sent again: both right");
        dsb_end(), fake_close();

        printf("a chunk that never came:\n");
        playgo_stream_arm("/data/prospero-sender/install/game.pkg");
        dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
        send_body("/@dstream/game.pkg", 5);
        CHECK(verify() == 0 && n_ranges == 1 && r_off(0) == PG_PIECE + 5ull * CHUNK && r_len(0) == CHUNK && n_bad == CHUNK / PG_PIECE,
              "the check lists it");
        resend();
        CHECK(verify() == 0 && n_bad == 0 && same(PG_PIECE, tail_at), "sent: whole");
        dsb_end(), fake_close();

        printf("a sender that doesn't ask (Sender Ultra 0.38 and older), with a piece refused:\n");
        playgo_stream_arm("/data/prospero-sender/install/game.pkg");
        dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
        sv_test_refuse_from = 400, sv_test_refuse_to = 401, sv_test_refuse_times = 1;
        send_body("/@dstream/game.pkg", -1);
        CHECK(playgo_stream_finish() == EILSEQ, "the finish fails (EILSEQ) instead of marking the install complete");
        CHECK(!pf_stream.ready && pf_stream.sv_have == NULL, "the stream is aborted, its memory gone");
        CHECK(playgo_stream_verify(0, 0, answer, 1024, &n_ranges, &n_bad) == EBADF, "a check with no stream open: EBADF");
        sv_test_refuse_times = 0;
    }

    printf("---- a drive that takes nothing ----\n");
    conf("dstream_buffer_mb = 0\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
    sv_test_refuse_from = 1, sv_test_refuse_to = tail_piece, sv_test_refuse_times = 1 << 30;
    CHECK(send_body("/@dstream/game.pkg", -1) > 0, "after 256 pieces that didn't go in, chunks are refused: the sender stops");
    sv_test_refuse_times = 0;
    dsb_end(), fake_close();

    printf("---- a pkg with no FIH header: as before, the tail is where a write is first refused ----\n");
    source[0] = 'X';
    f = fopen(staging_path, "wb");
    fwrite(source, 1, 1 << 20, f);
    fclose(f);
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    dsb_before_open("/user/data/prospero-sender/install/game.pkg"), fake_open(), dsb_after_open(0);
    CHECK(pf_stream.sv_tail == 0, "no tail known at the open");
    sv_test_refuse_from = tail_piece, sv_test_refuse_to = pf_stream.n_pieces, sv_test_refuse_times = 1 << 30;
    CHECK(send_body("/@dstream/game.pkg", -1) == 0, "the refused tail writes aren't errors");
    sv_test_refuse_times = 0;
    CHECK(pf_stream.tail_start == tail_piece && sv_body_end() == tail_piece, "the tail begins at the first refused piece");
    CHECK(playgo_stream_verify(0, 0, answer, 1024, &n_ranges, &n_bad) == 0 && n_bad == 0 && same(PG_PIECE, tail_at),
          "the check covers the body up to it, and passes");
    dsb_end(), fake_close();

    printf(failures ? "\n%d CHECKS FAILED\n" : "\nALL CHECKS PASSED\n", failures);
    return failures != 0;
}
