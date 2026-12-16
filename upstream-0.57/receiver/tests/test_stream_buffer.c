/* Stream buffer v1: /@dstream/ chunks held in memory and written behind (src/playgo_fill.c), on the PC.
 * Build and run (WSL, or any Linux), from the source tree's folder (the one holding src/ and tests/):
 *   cd <source folder> && gcc -std=gnu11 -O1 -msse4.2 -Wall -Wextra -pthread -o /tmp/test_stream_buffer tests/test_stream_buffer.c && /tmp/test_stream_buffer
 * Four pretend lanes send a pkg's body in 4 MB chunks to /@dstream/game.pkg. app.pkg is opened only a while
 * after they begin (as Sony's set-up takes 3-6 s on the PS5), and the pretend drive stalls on part of it.
 * Checks the bytes and the CRC32C values that land, the order they are written in, the memory budget, and
 * the ways it ends: finished, aborted, an open that fails, a write that fails, an arm never opened. */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"

static int failures;
#define CHECK(cond, what) do { if (cond) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); failures++; } } while (0)

#define CHUNK (4u << 20)
#define CHUNKS 48u                       /* 192 MB of body, from offset 65536 */
#define BODY_AT 65536ull
static char dir[64], pkg_path[200];
static uint8_t *source;                  /* the pkg's bytes */
static uint64_t pkg_size;

static uint8_t byte_at(uint64_t at) {
    uint32_t x = (uint32_t)(at / 7) ^ 0x5bd1e995u;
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

/* app.pkg opened, as playgo_stream_open leaves it (the install and the pause are Sony's, not here) */
static void fake_open(int read_only) {
    int fd = open(pkg_path, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (ftruncate(fd, (off_t)pkg_size) != 0) perror("ftruncate");
    if (read_only) {
        close(fd);
        fd = open(pkg_path, O_RDONLY);
    }
    pthread_mutex_lock(&pf_stream_lock);
    memset(&pf_stream, 0, sizeof(pf_stream));
    pf_stream.app_pkg_fd = fd;
    pf_stream.file_size = pkg_size;
    pf_stream.n_pieces = (pkg_size + PG_PIECE - 1) / PG_PIECE;
    pf_stream.crc_buf = calloc(pf_stream.n_pieces, sizeof(uint32_t));
    pf_stream.has_crc = 1;
    snprintf(pf_stream.uri, sizeof(pf_stream.uri), "/user/data/prospero-sender/install/game.pkg");
    clock_gettime(CLOCK_MONOTONIC, &pf_stream.t0);
    sv_begin(pkg_path, NULL);                /* stream verify v1: the piece bits, as playgo_stream_open makes them */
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

/* every body byte landed, and every body piece's CRC32C is the one its bytes give */
static int body_right(void) {
    int fd = open(pkg_path, O_RDONLY);
    uint8_t *got = malloc(CHUNK);
    int right = fd >= 0;
    for (uint64_t at = BODY_AT; right && at < BODY_AT + (uint64_t)CHUNKS * CHUNK; at += CHUNK)
        right = pread(fd, got, CHUNK, (off_t)at) == CHUNK && !memcmp(got, source + at, CHUNK);
    for (uint64_t p = BODY_AT / PG_PIECE; right && p < (BODY_AT + (uint64_t)CHUNKS * CHUNK) / PG_PIECE; p++)
        right = pf_stream.crc_buf[p] == pg_crc32c(source + p * PG_PIECE, PG_PIECE);
    free(got);
    if (fd >= 0) close(fd);
    return right;
}

/* the lanes: lane i sends chunks i, i+4, ... (each lane in order, the four interleaved, as the sender does) */
typedef struct {
    int lane, refused, first_error;
    const char *path;
    double busy_s;                       /* time spent in the write calls: what holds a lane's sender */
} lane_t;

static double now_s(void) { return (double)dsb_now_us() / 1e6; }

static void *lane_run(void *arg) {
    lane_t *l = arg;
    for (unsigned k = (unsigned)l->lane; k < CHUNKS; k += 4) {
        uint64_t at = BODY_AT + (uint64_t)k * CHUNK;
        double t0 = now_s();
        int rc = playgo_stream_write_path(l->path, source + at, CHUNK, at);
        l->busy_s += now_s() - t0;
        if (rc) {
            l->refused++;
            if (!l->first_error) l->first_error = rc;
        }
    }
    return NULL;
}

/* four lanes; app.pkg opened open_after_ms after they begin (-1: opened before) */
static double run_lanes(lane_t lanes[4], const char *path, int open_after_ms, int open_fails, int read_only) {
    pthread_t t[4];
    double t0 = now_s();
    if (open_after_ms < 0) {
        dsb_before_open("/user/data/prospero-sender/install/game.pkg");
        fake_open(read_only);
        dsb_after_open(0);
    }
    for (int i = 0; i < 4; i++) {
        memset(&lanes[i], 0, sizeof(lanes[i]));
        lanes[i].lane = i;
        lanes[i].path = path;
        pthread_create(&t[i], NULL, lane_run, &lanes[i]);
    }
    if (open_after_ms >= 0) {
        usleep((useconds_t)open_after_ms * 1000);
        dsb_before_open("/user/data/prospero-sender/install/game.pkg");
        if (!open_fails) fake_open(read_only);
        dsb_after_open(open_fails ? EIO : 0);
    }
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    return now_s() - t0;
}

static int refused(lane_t lanes[4]) { return lanes[0].refused + lanes[1].refused + lanes[2].refused + lanes[3].refused; }
static double busiest(lane_t lanes[4]) {
    double most = 0;
    for (int i = 0; i < 4; i++) if (lanes[i].busy_s > most) most = lanes[i].busy_s;
    return most;
}

int main(void) {
    snprintf(dir, sizeof(dir), "/tmp/stream-buffer-XXXXXX");
    if (!mkdtemp(dir)) return 2;
    snprintf(pg_root, sizeof(pg_root), "%s", dir);
    char sub[300];
    snprintf(sub, sizeof(sub), "%s/data", dir);
    mkdir(sub, 0777);
    snprintf(sub, sizeof(sub), "%s/data/prospero-sender", dir);
    mkdir(sub, 0777);
    snprintf(pkg_path, sizeof(pkg_path), "%s/app.pkg", dir);
    pkg_size = BODY_AT + (uint64_t)CHUNKS * CHUNK + 3 * PG_PIECE;
    source = malloc(pkg_size);
    for (uint64_t i = 0; i < pkg_size; i++) source[i] = byte_at(i);
    lane_t lanes[4];
    char line[200];

    printf("chunks before app.pkg is open (Sony's set-up), then a drive that stalls:\n");
    conf("dstream_buffer_mb = 256\ndstream_writers = 4\n");
    CHECK(playgo_stream_arm("/data/prospero-sender/install/game.pkg") == 0, "darm arms it");
    dsb_test_delay_us = 120000;                         /* the last half: 120 ms a chunk, about 33 MB/s */
    dsb_test_slow_from = BODY_AT + (uint64_t)CHUNKS / 2 * CHUNK;
    double took = run_lanes(lanes, "/@dstream/game.pkg", 400, 0, 0);
    CHECK(refused(lanes) == 0, "every chunk answered as taken");
    CHECK(dsb.early_chunks > 0, "chunks that came before app.pkg was open were held, not refused");
    snprintf(line, sizeof(line), "the lanes were done in %.2f s, and none spent more than %.2f s in the write calls", took, busiest(lanes));
    CHECK(busiest(lanes) < 0.9, line);
    CHECK(dsb_drain() == 0, "the finish's drain: every chunk written, no error");
    CHECK(body_right(), "every byte in app.pkg, and every piece's CRC32C right");
    CHECK(dsb.peak <= dsb.budget, "never more held than the budget");
    /* 0.47: gathering (256 MB buffer: up to 32 MB a write) */
    snprintf(line, sizeof(line), "0.47 gathering: %llu chunks went in as %llu writes, the largest %.1f MB of %llu chunks",
             (unsigned long long)dsb.chunks, (unsigned long long)dsb.runs, (double)dsb.run_bytes_max / 1048576.0, (unsigned long long)dsb.run_chunks_max);
    CHECK(dsb.gather == (32u << 20) && dsb.chunks == CHUNKS && dsb.runs < dsb.chunks && dsb.run_chunks_max > 1 && dsb.run_bytes_max <= dsb.gather, line);
    int ordered = 1;
    for (size_t i = 1; i < dsb_test_order_n && i < 12; i++) ordered &= dsb_test_order[i] > dsb_test_order[0];
    CHECK(dsb_test_order_n == CHUNKS && dsb_test_order[0] == BODY_AT, "what came before the open is written from the lowest offset up");
    dsb_end();
    CHECK(dsb.held == 0 && dsb.state == DSB_IDLE, "afterwards: no memory kept, idle");
    fake_close();

    printf("the same drive without the buffer (dstream_buffer_mb = 0), for comparison:\n");
    conf("dstream_buffer_mb = 0\n");
    CHECK(playgo_stream_arm("/data/prospero-sender/install/game.pkg") == ENOTSUP, "darm answers ENOTSUP: the sender streams the old way");
    double unbuffered = run_lanes(lanes, "/@dstream/game.pkg", -1, 0, 0);
    snprintf(line, sizeof(line), "written as they came: a lane spent up to %.2f s in the write calls (%.2f s in all)", busiest(lanes), unbuffered);
    CHECK(refused(lanes) == 0 && busiest(lanes) > 0.6 && body_right(), line);
    dsb_end();
    fake_close();
    dsb_test_delay_us = 0;

    printf("a budget smaller than the backlog: the lanes wait for room, nothing is lost:\n");
    conf("dstream_buffer_mb = 24\ndstream_writers = 2\n");
    dsb_test_order_n = 0;
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    dsb_test_delay_us = 20000;
    dsb_test_slow_from = 0;
    run_lanes(lanes, "/@dstream/game.pkg", 200, 0, 0);
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "all answered, all written, all right");
    CHECK(dsb.waits > 0 && dsb.peak <= dsb.budget, "the lanes waited for room; never more than 24 MB held");
    dsb_end();
    fake_close();
    dsb_test_delay_us = 0;

    printf("a sender that never says darm (Sender Ultra 0.36 and older):\n");
    conf("");
    run_lanes(lanes, "/@dstream/game.pkg", -1, 0, 0);
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "from dopen on it is held and written behind too");
    dsb_end();
    fake_close();

    printf("chunks for another pkg:\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    run_lanes(lanes, "/@dstream/other.pkg", 100, 0, 0);
    CHECK(refused(lanes) == (int)CHUNKS && lanes[0].first_error == EBADF, "refused (EBADF), none held");
    dsb_end();
    fake_close();

    printf("the open fails:\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    run_lanes(lanes, "/@dstream/game.pkg", 200, 1, 0);
    CHECK(dsb.state == DSB_FAILED && dsb.n == 0, "what was held is dropped");
    CHECK(playgo_stream_write_path("/@dstream/game.pkg", source + BODY_AT, CHUNK, BODY_AT) == EIO,
          "chunks after it are refused (EIO), so the sender stops");
    CHECK(dsb_drain() != 0, "a finish now fails: nothing gets marked in");
    playgo_stream_abort();
    CHECK(dsb.held == 0, "the abort lets the memory go");
    dsb_end();

    printf("abort while chunks are held:\n");
    conf("dstream_buffer_mb = 256\ndstream_writers = 2\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    dsb_test_delay_us = 50000;
    dsb_test_slow_from = 0;
    {
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            memset(&lanes[i], 0, sizeof(lanes[i]));
            lanes[i].lane = i;
            lanes[i].path = "/@dstream/game.pkg";
            pthread_create(&t[i], NULL, lane_run, &lanes[i]);
        }
        usleep(100000);
        dsb_before_open("/user/data/prospero-sender/install/game.pkg");
        fake_open(0);
        dsb_after_open(0);
        usleep(150000);
        playgo_stream_abort();
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    }
    CHECK(dsb.state == DSB_FAILED && dsb.n == 0 && dsb.busy == 0 && dsb.held == 0, "aborted: nothing held, no writer busy, memory gone");
    CHECK(playgo_stream_write_path("/@dstream/game.pkg", source + BODY_AT, CHUNK, BODY_AT) == EIO, "and later chunks refused");
    dsb_end();
    dsb_test_delay_us = 0;

    printf("a write that fails:\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    run_lanes(lanes, "/@dstream/game.pkg", -1, 0, 1);
    CHECK(refused(lanes) == 0, "the chunks were taken (the failure isn't known yet)");
    CHECK(dsb_drain() != 0, "the finish's drain reports it: the install isn't finished, nothing marked in");
    dsb_end();
    fake_close();

    printf("armed, and app.pkg never opens:\n");
    dsb_test_arm_wait_ms = 300;
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    CHECK(playgo_stream_write_path("/@dstream/game.pkg", source + BODY_AT, CHUNK, BODY_AT) == 0, "held at first");
    usleep(400000);
    CHECK(playgo_stream_write_path("/@dstream/game.pkg", source + BODY_AT + CHUNK, CHUNK, BODY_AT + CHUNK) == ETIMEDOUT,
          "after the wait: dropped, refused (ETIMEDOUT)");
    CHECK(dsb.n == 0, "nothing left held");
    dsb_end();
    dsb_test_arm_wait_ms = 0;

    printf("no memory for a buffer:\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    dsb_test_no_memory = 1;
    run_lanes(lanes, "/@dstream/game.pkg", -1, 0, 0);
    dsb_test_no_memory = 0;
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "written as they came, as before; all right");
    dsb_end();
    fake_close();

    printf("0.48: no more than dstream_early_mb held before app.pkg is open; a failed open gives the memory back:\n");
    conf("dstream_buffer_mb = 256\ndstream_writers = 2\ndstream_early_mb = 32\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    {
        pthread_t t[4];
        for (int i = 0; i < 4; i++) {
            memset(&lanes[i], 0, sizeof(lanes[i]));
            lanes[i].lane = i;
            lanes[i].path = "/@dstream/game.pkg";
            pthread_create(&t[i], NULL, lane_run, &lanes[i]);
        }
        usleep(500000);
        pthread_mutex_lock(&dsb.lock);
        uint64_t held_early = dsb.held;
        size_t n_early = dsb.n;
        pthread_mutex_unlock(&dsb.lock);
        snprintf(line, sizeof(line), "after 0.5 s without an open: %.0f MB held in %zu chunks, the limit 32 MB; the lanes wait",
                 (double)held_early / 1048576.0, n_early);
        CHECK(held_early <= (32u << 20) && n_early > 0 && n_early < CHUNKS, line);
        dsb_before_open("/user/data/prospero-sender/install/game.pkg");
        fake_open(0);
        dsb_after_open(0);
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    }
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "once open, the rest comes: every byte and CRC right");
    dsb_end();
    fake_close();
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    for (int i = 0; i < 6; i++)
        playgo_stream_write_path("/@dstream/game.pkg", source + BODY_AT + (uint64_t)i * CHUNK, CHUNK, BODY_AT + (uint64_t)i * CHUNK);
    pthread_mutex_lock(&dsb.lock);
    uint64_t held_before = dsb.held;
    pthread_mutex_unlock(&dsb.lock);
    dsb_before_open("/user/data/prospero-sender/install/game.pkg");
    dsb_after_open(ENOMEM);
    CHECK(held_before > 0 && dsb.held == 0 && dsb.spare == NULL && dsb.state == DSB_FAILED, "an open that fails: what was held is freed, not kept as spares");
    dsb_end();

    printf("0.47 gathering switched off (dstream_gather_mb = 0), and at its largest:\n");
    conf("dstream_buffer_mb = 256\ndstream_writers = 2\ndstream_gather_mb = 0\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    run_lanes(lanes, "/@dstream/game.pkg", 200, 0, 0);
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "off: every byte and CRC right");
    CHECK(dsb.gather == 0 && dsb.runs == dsb.chunks && dsb.run_chunks_max == 1, "off: each chunk written by itself");
    dsb_end();
    fake_close();
    conf("dstream_buffer_mb = 4096\ndstream_writers = 1\ndstream_gather_mb = 512\n");
    playgo_stream_arm("/data/prospero-sender/install/game.pkg");
    run_lanes(lanes, "/@dstream/game.pkg", 300, 0, 0);
    CHECK(refused(lanes) == 0 && dsb_drain() == 0 && body_right(), "512 MB, one writer: every byte and CRC right");
    snprintf(line, sizeof(line), "512 MB, one writer: %llu chunks as %llu writes, the largest %.1f MB",
             (unsigned long long)dsb.chunks, (unsigned long long)dsb.runs, (double)dsb.run_bytes_max / 1048576.0);
    CHECK(dsb.gather == (512u << 20) && dsb.runs < dsb.chunks, line);
    dsb_end();
    fake_close();

    printf(failures ? "\n%d FAILED\n" : "\nALL CHECKS PASSED\n", failures);
    return failures ? 1 : 0;
}
