/* Receiver App 0.43: a stream install from "dopen" to the cleanup (src/playgo_fill.c, fixes/pkg_cleanup.c),
 * against a pretend PS5 in a folder. Build and run (WSL, or any Linux), from the folder holding src/ and tests/:
 *   cd ~/ps5-build/receiver-app-0.43 && gcc -std=gnu11 -O1 -msse4.2 -Wall -Wextra -pthread -o /tmp/test_stream_install tests/test_stream_install.c && /tmp/test_stream_install
 * A pretend Sony: on resume it copies every piece the map doesn't have from the pkg it was given (the
 * sender's stand-in: head and tail only), moves app.pkg to /user/app/<title>/ and writes app.json. So an
 * installed app.pkg that is the real pkg, byte for byte, means: every piece marked in was written, and every
 * piece left for Sony was one the stand-in has. 0.42 failed that for every stream (pieces just below the
 * FIH/SC tail were marked in and never written).
 * The pretend drive refuses what a PS5's BFS container refuses: a write that reaches into the tail, and
 * (as the O_DIRECT fd did) single pieces. */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"

#define CID "UP9000-PPSA07571_00-STREAMTEST000000"
#define TID "PPSA07571"
#define PIECES 600u
#define SIZE ((uint64_t)PIECES * PG_PIECE - 4321)       /* the last piece is short, as a real pkg's */
#define TAIL 520u                                        /* the FIH/SC tail's first piece (the header's) */
#define STANDIN_TAIL 480u                                /* the stand-in has the pkg from this piece on */
#define STANDIN_HEAD 16u
#define CHUNK_PIECES 32u
#define URI "/user/data/prospero-sender/install/test.pkg"

static int failures;
#define CHECK(cond, what) do { if (cond) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); failures++; } } while (0)

static char root[300], stage_dir[500], staging[600], standin[600], note[640], task_dir[500], installed_pkg[600];
static uint8_t *pkg;
static pthread_mutex_t fake_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    uint32_t run, phase;
    int stop, finished, slow, resumed, paused, copy_failed;
    uint64_t copied;                 /* pieces Sony copied itself */
} fake;

static void mkdirs(const char *path) {
    char tmp[900];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    mkdir(tmp, 0777);
}

static void put_entry(FILE *f, uint32_t key, const void *v, uint32_t len) {
    fwrite(&key, 4, 1, f); fwrite(&len, 4, 1, f); fwrite(&len, 4, 1, f); fwrite(v, 1, len, f);
}

static void write_task(void) {                 /* fake_lock held */
    for (int c = 0; c < 2; c++) {
        char path[800], tmp[820];
        snprintf(path, sizeof(path), "%s/d%d.pdb", task_dir, c);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        uint32_t zero = 0, six = 6;
        uint64_t total = SIZE, done = PG_PIECE;
        fwrite(&zero, 4, 1, f);
        put_entry(f, 0x64, &fake.phase, 4);
        put_entry(f, 0x65, &fake.run, 4);
        put_entry(f, 0x6b, &six, 4);
        put_entry(f, 0x7b, &total, 8);
        put_entry(f, 0x7a, &done, 8);
        put_entry(f, 0x1388, URI, (uint32_t)strlen(URI));
        put_entry(f, 0x138a, &total, 8);
        put_entry(f, 0x138b, &done, 8);
        put_entry(f, 0x74, CID, (uint32_t)strlen(CID));
        fclose(f);
        rename(tmp, path);
    }
}

static void write_map(const char *path, int pieces_in) {
    size_t bits = (PIECES + 7) / 8, len = PG_MAP_HEAD + bits + 32;
    uint8_t *d = calloc(1, len);
    memcpy(d, "pdbm", 4);
    for (int i = 0; i < pieces_in; i++) d[PG_MAP_HEAD + i / 8] |= (uint8_t)(0x80u >> (i % 8));
    pg_sha256(d, len - 32, d + len - 32);
    FILE *f = fopen(path, "wb"); fwrite(d, 1, len, f); fclose(f);
    free(d);
}

static int map_bit(const uint8_t *d, uint64_t i) { return (d[PG_MAP_HEAD + i / 8] >> (7 - i % 8)) & 1; }

/* pieces in, by the map; *first_out: the first piece from 1 on that isn't */
static uint64_t map_count(uint64_t *first_out) {
    char pbm[700];
    snprintf(pbm, sizeof(pbm), "%s/app.pbm", stage_dir);
    size_t len = 0;
    uint8_t *d = pg_read_all(pbm, &len);
    uint64_t in = 0, first = 0;
    for (uint64_t i = 0; d && i < PIECES; i++) {
        if (map_bit(d, i)) in++;
        else if (!first && i) first = i;
    }
    free(d);
    if (first_out) *first_out = first;
    return in;
}

static size_t piece_len(uint64_t i) { return i == PIECES - 1 ? (size_t)(SIZE - (uint64_t)i * PG_PIECE) : PG_PIECE; }

/* Sony: once resumed, every piece the map hasn't got comes from the pkg it was asked to install */
static void *fake_sony(void *arg) {
    (void)arg;
    for (;;) {
        usleep(20000);
        pthread_mutex_lock(&fake_lock);
        if (fake.stop) { pthread_mutex_unlock(&fake_lock); return NULL; }
        if (fake.finished || fake.run == 0 || !fake.resumed || fake.slow) { pthread_mutex_unlock(&fake_lock); continue; }
        char pbm[700];
        snprintf(pbm, sizeof(pbm), "%s/app.pbm", stage_dir);
        size_t len = 0;
        uint8_t *d = pg_read_all(pbm, &len);
        char source[700];
        snprintf(source, sizeof(source), "%s%s", root, URI);
        int in = open(source, O_RDONLY), out = open(staging, O_WRONLY);
        uint8_t *buf = malloc(PG_PIECE);
        for (uint64_t i = 0; d && i < PIECES; i++) {
            if (map_bit(d, i)) continue;
            size_t n = piece_len(i);
            if (in < 0 || pread(in, buf, n, (off_t)(i * PG_PIECE)) != (ssize_t)n ||
                pwrite(out, buf, n, (off_t)(i * PG_PIECE)) != (ssize_t)n) fake.copy_failed = 1;
            fake.copied++;
        }
        free(buf);
        free(d);
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        char app_dir[600], json[700];
        snprintf(app_dir, sizeof(app_dir), "%s/mnt/ext1/user/app/%s", root, TID);
        mkdirs(app_dir);
        rename(staging, installed_pkg);
        snprintf(json, sizeof(json), "%s/app.json", app_dir);
        FILE *j = fopen(json, "w"); fputs("{}\n", j); fclose(j);
        fake.finished = 1;
        fake.phase = 3;
        write_task();
        pthread_mutex_unlock(&fake_lock);
    }
}

static int fake_pause(int id) {
    (void)id;
    pthread_mutex_lock(&fake_lock);
    fake.paused++;
    fake.run = 0; fake.phase = 1; write_task();
    pthread_mutex_unlock(&fake_lock);
    return 0;
}

static int fake_resume(int id) {
    (void)id;
    pthread_mutex_lock(&fake_lock);
    fake.resumed++;
    fake.run = 2; fake.phase = 2; write_task();
    pthread_mutex_unlock(&fake_lock);
    return 0;
}

static pthread_t sony;

/* the PS5 as the sender leaves it before "dopen": the stand-in pkg on the M.2 (seen in /user/data through
 * the mount, here a link), Sony's task running, its staging file with piece 0 in */
static void set_up(const char *name, int header) {
    printf("%s\n", name);
    snprintf(root, sizeof(root), "/tmp/pg-stream-%d", (int)getpid());
    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd)) {}
    snprintf(pg_root, sizeof(pg_root), "%s", root);
    memset(&fake, 0, sizeof(fake));
    memset(&pf, 0, sizeof(pf));
    pf_bgft_tried = 0;
    pf_test_quick = 1;
    pf_pause = fake_pause;
    pf_resume = fake_resume;
    pf_stream_sony_wait_s = 30;                           /* 3 s here */
    pf_standin_tail_bytes = SIZE - (uint64_t)STANDIN_TAIL * PG_PIECE;
    pf_test_refuse_from = (uint64_t)TAIL * PG_PIECE;      /* the container ends where the tail begins */
    pf_test_direct_refuse_from = 0;
    pf_test_no_single = 1;
    pf_test_no_plain = 0;

    if (header) {
        memcpy(pkg, "\x7f" "FIH", 4);
        uint64_t chunk = (uint64_t)TAIL * PG_PIECE - PG_PIECE, tail = (uint64_t)TAIL * PG_PIECE;
        memcpy(pkg + 0x18, &chunk, 8);
        memcpy(pkg + 0x58, &tail, 8);
    } else {
        memcpy(pkg, "NOPE", 4);
    }

    char m2dir[500], datadir[500], link_at[560], conf_dir[500];
    snprintf(m2dir, sizeof(m2dir), "%s/mnt/ext1/prospero-sender/install", root);
    snprintf(datadir, sizeof(datadir), "%s/user/data/prospero-sender", root);
    snprintf(conf_dir, sizeof(conf_dir), "%s/data/prospero-sender", root);
    mkdirs(m2dir);
    mkdirs(datadir);
    mkdirs(conf_dir);
    snprintf(link_at, sizeof(link_at), "%s/install", datadir);
    if (symlink(m2dir, link_at)) perror("symlink");       /* the nullfs mount */
    snprintf(standin, sizeof(standin), "%s/test.pkg", m2dir);
    snprintf(note, sizeof(note), "%s.m2", standin);
    int fd = open(standin, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (ftruncate(fd, (off_t)SIZE)) perror("ftruncate");
    if (pwrite(fd, pkg, (size_t)STANDIN_HEAD * PG_PIECE, 0) < 0) perror("pwrite");
    if (pwrite(fd, pkg + (size_t)STANDIN_TAIL * PG_PIECE, (size_t)(SIZE - (uint64_t)STANDIN_TAIL * PG_PIECE),
               (off_t)((uint64_t)STANDIN_TAIL * PG_PIECE)) < 0) perror("pwrite");
    close(fd);

    snprintf(task_dir, sizeof(task_dir), "%s/mnt/ext1/user/bgft/task/20000001", root);
    snprintf(stage_dir, sizeof(stage_dir), "%s/mnt/ext1/user/playgo/app/%s/00", root, CID);
    snprintf(staging, sizeof(staging), "%s/app.pkg", stage_dir);
    snprintf(installed_pkg, sizeof(installed_pkg), "%s/mnt/ext1/user/app/%s/app.pkg", root, TID);
    mkdirs(task_dir);
    mkdirs(stage_dir);
    fd = open(staging, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (ftruncate(fd, (off_t)SIZE)) perror("ftruncate");
    if (pwrite(fd, pkg, PG_PIECE, 0) < 0) perror("pwrite");   /* Sony's own piece 0 */
    close(fd);
    char path[700];
    snprintf(path, sizeof(path), "%s/app.pbm", stage_dir);
    write_map(path, 1);
    snprintf(path, sizeof(path), "%s/app.pbm.backup", stage_dir);
    write_map(path, 1);
    snprintf(path, sizeof(path), "%s/app.crc", stage_dir);
    uint32_t *crc = calloc(PIECES, 4);
    crc[0] = pg_crc32c(pkg, PG_PIECE);
    FILE *f = fopen(path, "wb"); fwrite(crc, 4, PIECES, f); fclose(f);
    free(crc);
    snprintf(path, sizeof(path), "%s/receiver.conf", conf_dir);
    f = fopen(path, "w"); fputs("dstream_buffer_mb = 64\ndstream_writers = 4\n", f); fclose(f);

    pthread_mutex_lock(&fake_lock);
    fake.run = 2;
    fake.phase = 2;
    write_task();
    pthread_mutex_unlock(&fake_lock);
    pthread_create(&sony, NULL, fake_sony, NULL);
}

static void tear_down(void) {
    pthread_mutex_lock(&fake_lock);
    fake.stop = 1;
    pthread_mutex_unlock(&fake_lock);
    pthread_join(sony, NULL);
    dsb_end();
}

/* the sender's body: pieces 1 up to the file's aligned end, in chunks, over four lanes; skip_chunk: one
 * chunk that never arrives (-1: none) */
typedef struct { int lane, skip_chunk, errors; } lane_t;

static void *lane_run(void *arg) {
    lane_t *l = arg;
    uint64_t end = SIZE & ~(uint64_t)(PG_PIECE - 1);
    uint8_t *buf = NULL;
    if (posix_memalign((void **)&buf, PG_PIECE, CHUNK_PIECES * PG_PIECE)) return NULL;
    int k = 0;
    for (uint64_t at = PG_PIECE; at < end; at += (uint64_t)CHUNK_PIECES * PG_PIECE, k++) {
        if (k % 4 != l->lane || k == l->skip_chunk) continue;
        size_t len = end - at < (uint64_t)CHUNK_PIECES * PG_PIECE ? (size_t)(end - at) : CHUNK_PIECES * PG_PIECE;
        memcpy(buf, pkg + at, len);
        if (playgo_stream_write_path("/@dstream/test.pkg", buf, len, at)) l->errors++;
    }
    free(buf);
    return NULL;
}

static int send_body(int skip_chunk) {
    pthread_t t[4];
    lane_t lanes[4];
    for (int i = 0; i < 4; i++) {
        lanes[i] = (lane_t){i, skip_chunk, 0};
        pthread_create(&t[i], NULL, lane_run, &lanes[i]);
    }
    int errors = 0;
    for (int i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
        errors += lanes[i].errors;
    }
    return errors;
}

static int installed_right(void) {
    size_t len = 0;
    uint8_t *got = malloc(SIZE + 1);                      /* (pg_read_all stops at 16 MB) */
    int fd = open(installed_pkg, O_RDONLY);
    ssize_t n = fd >= 0 ? read(fd, got, SIZE + 1) : -1;
    if (fd >= 0) close(fd);
    if (n < 0) { free(got); got = NULL; } else len = (size_t)n;
    int right = got && len == SIZE && !memcmp(got, pkg, SIZE);
    if (!got || len != SIZE) printf("       (app.pkg there: %s, %zu bytes of %llu)\n", got ? "yes" : "no", len, (unsigned long long)SIZE);
    if (got && len == SIZE && !right) {
        uint64_t bad = 0, first = 0;
        for (uint64_t i = 0; i < PIECES; i++)
            if (memcmp(got + i * PG_PIECE, pkg + i * PG_PIECE, piece_len(i))) { if (!bad) first = i; bad++; }
        printf("       (%llu pieces differ, the first is piece %llu)\n", (unsigned long long)bad, (unsigned long long)first);
    }
    free(got);
    return right;
}

static int gone(const char *path) { struct stat st; return lstat(path, &st) < 0; }

static void wait_finished(void) {
    for (int i = 0; i < 500; i++) {
        pthread_mutex_lock(&fake_lock);
        int done = fake.finished;
        pthread_mutex_unlock(&fake_lock);
        if (done) return;
        usleep(10000);
    }
}

static void put_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return; }
    fputs(text, f);
    fclose(f);
}

int main(void) {
    pkg = malloc(SIZE);
    srand(11);
    for (uint64_t i = 0; i < SIZE; i++) pkg[i] = (uint8_t)rand();
    char line[300];
    uint64_t first = 0;

    set_up("a stream install, the pkg's header read (the tail begins at piece 520):", 1);
    CHECK(playgo_stream_arm("/data/prospero-sender/install/test.pkg") == 0, "darm");
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen: Sony's task found and paused, app.pkg open");
    CHECK(pf_stream.sv_tail == TAIL, "the tail's first piece is the header's");
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == EBUSY, "a second dopen meanwhile: EBUSY");
    CHECK(send_body(-1) == 0, "the body: every chunk taken");
    CHECK(playgo_stream_finish() == 0, "dfin");
    wait_finished();
    snprintf(line, sizeof(line), "the map has pieces 0..%u and no other (%llu in, the first not in: %llu)", TAIL - 1,
             (unsigned long long)map_count(&first), (unsigned long long)first);
    CHECK(map_count(&first) == TAIL && first == TAIL, line);
    CHECK(installed_right(), "the installed app.pkg is the pkg, byte for byte");
    snprintf(line, sizeof(line), "Sony copied only the tail itself (%llu pieces)", (unsigned long long)fake.copied);
    CHECK(fake.copied == PIECES - TAIL && !fake.copy_failed, line);
    CHECK(gone(standin) && gone(note), "the stand-in pkg and its note are gone from the M.2");
    CHECK(!pf_stream.ready && playgo_stream_write_path("/@dstream/test.pkg", pkg, PG_PIECE, PG_PIECE) != 0, "the stream is closed: a late chunk is refused");
    tear_down();

    set_up("no header read, single pieces refused by the O_DIRECT fd (a plain fd takes them):", 0);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0 && pf_stream.sv_tail == 0, "dopen (no header: the tail is where the drive refuses)");
    CHECK(send_body(-1) == 0, "the body");
    uint64_t by_plain = 0;
    pthread_mutex_lock(&dsb.lock);
    while (dsb.n || dsb.busy) dsb_wait(&dsb.idle, 100);
    by_plain = pf_stream.by_plain;
    pthread_mutex_unlock(&dsb.lock);
    CHECK(playgo_stream_finish() == 0, "dfin");
    wait_finished();
    snprintf(line, sizeof(line), "the pieces of the chunk that crossed into the tail went in one by one through the plain fd (%llu)", (unsigned long long)by_plain);
    CHECK(by_plain > 0, line);
    CHECK(map_count(&first) == TAIL && first == TAIL, "the map has every piece below the tail, found at the piece the drive refused");
    CHECK(installed_right(), "the installed app.pkg is the pkg, byte for byte");
    tear_down();

    /* 0.45 (stream verify v1): 0.43 left such pieces to Sony when the stand-in covered them; now every body
     * piece must be written by the stream and read back right, or the install isn't finished */
    set_up("the header read, but the drive refuses writes reaching piece 500, and has no plain fd (0.42 marked those pieces in by the header):", 1);
    pf_test_direct_refuse_from = 500ull * PG_PIECE;
    pf_test_no_plain = 1;
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(send_body(-1) == 0, "the body (the chunks are taken: the sender isn't stopped)");
    {
        static uint8_t ranges[64 * 16];
        uint32_t n = 0, bad = 0;
        uint64_t off = 0, len = 0;
        CHECK(playgo_stream_verify(0, 0, ranges, 64, &n, &bad) == 0 && n == 1 && bad == 39, "dverify lists one range of 39 pieces");
        memcpy(&off, ranges, 8);
        memcpy(&len, ranges + 8, 8);
        /* the chunk that reaches piece 500 is refused whole, and this drive takes no single piece through the
         * O_DIRECT fd (as the PS5 did in 0.42's log): its pieces from 481 on never went in */
        CHECK(off == 481ull * PG_PIECE && len == 39ull * PG_PIECE, "it is pieces 481..519: the refused chunk's, up to the tail");
    }
    CHECK(playgo_stream_finish() == EILSEQ, "dfin answers EILSEQ: the install isn't finished with pieces missing");
    CHECK(map_count(NULL) == 1, "nothing was marked in");
    CHECK(fake.resumed == 1 && !pf_stream.ready, "the task is resumed and the stream closed");
    CHECK(gone(standin) && gone(note), "the stand-in and its note are gone");
    tear_down();

    set_up("the same drive, and a plain fd that takes those pieces (0.43's fallback):", 1);
    pf_test_direct_refuse_from = 500ull * PG_PIECE;
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(send_body(-1) == 0, "the body");
    CHECK(playgo_stream_finish() == 0, "dfin: every body piece is on the drive and read back right");
    wait_finished();
    map_count(&first);
    CHECK(first == TAIL, "the map is filled up to the header's tail, no further");
    CHECK(installed_right(), "the installed app.pkg is the pkg, byte for byte");
    CHECK(gone(standin) && gone(note), "the stand-in and its note are gone");
    tear_down();

    set_up("a chunk that never arrives (pieces 129..160):", 1);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(send_body(4) == 0, "the rest of the body");
    CHECK(playgo_stream_finish() == EILSEQ, "dfin answers EILSEQ: the install isn't finished on a pkg with a hole");
    CHECK(map_count(NULL) == 1, "nothing was marked in");
    CHECK(fake.resumed == 1 && !pf_stream.ready, "the task is resumed and the stream closed");
    CHECK(gone(standin) && gone(note), "the stand-in and its note are gone");
    tear_down();

    /* 0.46: the read-back follows the writers, so the finish has nothing left to read */
    set_up("the live read-back (0.46): what is written is read back while the stream runs:", 1);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0 && sv_live_n > 0, "dopen starts the reader threads");
    CHECK(send_body(-1) == 0, "the body");
    {
        uint64_t body = (uint64_t)(TAIL - 1) * PG_PIECE;
        for (int i = 0; i < 500 && __atomic_load_n(&sv_live_bytes, __ATOMIC_RELAXED) < body; i++) usleep(10000);
        CHECK(__atomic_load_n(&sv_live_bytes, __ATOMIC_RELAXED) == body, "every body piece was read back before the sender asked");
        static uint8_t ranges[64 * 16];
        uint32_t n = 9, bad = 9;
        CHECK(playgo_stream_verify(0, 0, ranges, 64, &n, &bad) == 0 && n == 0 && bad == 0, "dverify: nothing to send again");
        CHECK(pf_stream.sv_read_bytes == 0, "and nothing was left for it to read");
    }
    CHECK(playgo_stream_finish() == 0, "dfin");
    wait_finished();
    CHECK(sv_live_n == 0, "the reader threads are gone with the stream");
    CHECK(installed_right(), "the installed app.pkg is the pkg, byte for byte");
    tear_down();

    set_up("the live read-back finds a piece that landed wrong:", 1);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    sv_test_garble_piece = 77, sv_test_garble_armed = 1;
    CHECK(send_body(-1) == 0, "the body");
    {
        for (int i = 0; i < 500 && !__atomic_load_n(&sv_live_wrong, __ATOMIC_RELAXED); i++) usleep(10000);
        CHECK(__atomic_load_n(&sv_live_wrong, __ATOMIC_RELAXED) == 1, "the readers found it while the stream ran");
        static uint8_t ranges[64 * 16];
        uint32_t n = 0, bad = 0;
        uint64_t off = 0, len = 0;
        CHECK(playgo_stream_verify(0, 0, ranges, 64, &n, &bad) == 0 && n == 1 && bad == 1, "dverify lists one piece");
        memcpy(&off, ranges, 8);
        memcpy(&len, ranges + 8, 8);
        CHECK(off == 77ull * PG_PIECE && len == PG_PIECE, "it is piece 77");
    }
    CHECK(playgo_stream_finish() == EILSEQ, "dfin without sending it again: EILSEQ, nothing marked in");
    CHECK(!pf_stream.ready && sv_live_n == 0, "the stream and its readers are gone");
    tear_down();

    set_up("receiver.conf dstream_verify_live = 0: read back at the end only, as 0.45:", 1);
    {
        char path[700];
        snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", root);
        put_file(path, "dstream_verify_live = 0\n");
        CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0 && sv_live_n == 0, "dopen starts no reader threads");
        CHECK(send_body(-1) == 0, "the body");
        CHECK(playgo_stream_finish() == 0, "dfin (its own check reads everything back)");
        wait_finished();
        CHECK(installed_right(), "the installed app.pkg is the pkg, byte for byte");
    }
    tear_down();

    set_up("Sony slower than the wait for it:", 1);
    fake.slow = 1;
    pf_stream_sony_wait_s = 5;
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(send_body(-1) == 0, "the body");
    CHECK(playgo_stream_finish() == 0, "dfin");
    CHECK(!gone(standin), "the stand-in stays: Sony still reads its tail");
    pf_note_t n;
    CHECK(pf_note_read(note, &n) && n.stream && n.stream_done > 0 && !strcmp(n.cid, CID) && !n.installed,
          "its note says: a stream's, whose data was in at such a time, for this content id");
    pf_startup_sweep();
    CHECK(!gone(standin), "a sweep before Sony is done keeps it");
    pthread_mutex_lock(&fake_lock);
    fake.slow = 0;
    pthread_mutex_unlock(&fake_lock);
    wait_finished();
    CHECK(installed_right(), "Sony finishes: the installed app.pkg is the pkg, byte for byte");
    pf_startup_sweep();
    CHECK(gone(standin) && gone(note), "the next sweep takes the stand-in and its note");
    tear_down();

    set_up("an abort mid-stream:", 1);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(playgo_stream_write_path("/@dstream/test.pkg", pkg + PG_PIECE, CHUNK_PIECES * PG_PIECE, PG_PIECE) == 0, "one chunk");
    CHECK(playgo_stream_abort() == 0, "dabort");
    CHECK(fake.resumed == 1 && !pf_stream.ready && map_count(NULL) == 1, "the task is resumed, the stream closed, nothing marked in");
    CHECK(gone(standin) && gone(note), "the stand-in and its note are gone");
    CHECK(playgo_stream_abort() == 0 && playgo_stream_finish() != 0, "a second dabort is nothing; a dfin now is refused");
    tear_down();

    set_up("a stream its sender left, and another pkg asked for:", 1);
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
    CHECK(playgo_stream_open(URI, (long)time(NULL)) == EBUSY, "a dopen while it is fresh: EBUSY");
    __atomic_store_n(&pf_stream_touched, pf_mono_s() - 3600, __ATOMIC_RELAXED);
    pf_stream_watchdog();
    CHECK(!pf_stream.ready && fake.resumed == 1, "an hour without a chunk: the watchdog aborts it and resumes the task");
    tear_down();

    set_up("chunks still being written when the finish comes (no buffer: the lanes write themselves):", 1);
    {
        char path[700];
        snprintf(path, sizeof(path), "%s/data/prospero-sender/receiver.conf", root);
        put_file(path, "dstream_buffer_mb = 0\n");
        CHECK(playgo_stream_open(URI, (long)time(NULL)) == 0, "dopen");
        pthread_t t[4];
        lane_t lanes[4];
        for (int i = 0; i < 4; i++) {
            lanes[i] = (lane_t){i, -1, 0};
            pthread_create(&t[i], NULL, lane_run, &lanes[i]);
        }
        usleep(2000);
        int rc = playgo_stream_finish();                   /* too soon: most of the pkg hasn't come */
        for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
        CHECK(rc == EILSEQ || rc == EIO || rc == 0, "the finish waited for the writes in flight and ended in one piece");   /* 0.45: EILSEQ from the read-back */
        CHECK(!pf_stream.ready && pf_stream.crc_buf == NULL, "the stream is closed; later chunks were refused, not written into freed memory");
    }
    tear_down();

    printf("the start's sweep:\n");
    {
        snprintf(root, sizeof(root), "/tmp/pg-stream-%d-sweep", (int)getpid());
        char cmd[400], dir[500], p[700], q[760];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
        if (system(cmd)) {}
        snprintf(pg_root, sizeof(pg_root), "%s", root);
        snprintf(dir, sizeof(dir), "%s/mnt/ext1/prospero-sender/install", root);
        mkdirs(dir);
        snprintf(p, sizeof(p), "%s/data/prospero-sender", root);
        mkdirs(p);
        #define PKG(name) (snprintf(p, sizeof(p), "%s/" name ".pkg", dir), p)
        #define NOTE(name) (snprintf(q, sizeof(q), "%s/" name ".pkg.m2", dir), q)
        put_file(PKG("done"), "pkg");
        put_file(NOTE("done"), "/mnt/ext1/prospero-sender/install/done.pkg\ninstalled=1\n");
        put_file(PKG("old042"), "pkg");
        put_file(NOTE("old042"), "/mnt/ext1/prospero-sender/install/old042.pkginstalled=1\n");
        put_file(NOTE("orphan"), "/mnt/ext1/prospero-sender/install/orphan.pkg\n");
        put_file(PKG("whole"), "pkg");
        put_file(NOTE("whole"), "/mnt/ext1/prospero-sender/install/whole.pkg\n");
        put_file(PKG("bare"), "pkg");
        put_file(PKG("dead"), "pkg");
        put_file(NOTE("dead"), "/mnt/ext1/prospero-sender/install/dead.pkg\nstream=1\n");
        put_file(PKG("again"), "pkg");
        put_file(NOTE("again"), "/mnt/ext1/prospero-sender/install/again.pkg\nstream=1\nstream=0\n");
        char recent[300];
        snprintf(recent, sizeof(recent), "/mnt/ext1/prospero-sender/install/busy.pkg\nstream=1\ncid=UP9000-PPSA00001_00-NOTYET0000000000\nstream_done=%ld\n",
                 (long)time(NULL) - 100);
        put_file(PKG("busy"), "pkg");
        put_file(NOTE("busy"), recent);
        snprintf(recent, sizeof(recent), "/mnt/ext1/prospero-sender/install/never.pkg\nstream=1\ncid=UP9000-PPSA00002_00-NEVER00000000000\nstream_done=%ld\n",
                 (long)time(NULL) - 7 * 3600);
        put_file(PKG("never"), "pkg");
        put_file(NOTE("never"), recent);
        pf_startup_sweep();
        CHECK(gone(PKG("done")) && gone(NOTE("done")), "a pkg whose note says installed=1: gone, and the note");
        CHECK(gone(PKG("old042")) && gone(NOTE("old042")), "0.42's note with the mark run into the path: the same");
        CHECK(gone(NOTE("orphan")), "a note without its pkg: gone");
        CHECK(!gone(PKG("whole")) && !gone(NOTE("whole")), "a whole pkg not marked installed: kept for another try");
        CHECK(!gone(PKG("bare")), "a pkg without a note: not touched");
        CHECK(gone(PKG("dead")) && gone(NOTE("dead")), "a stream's stand-in never finished: gone");
        CHECK(!gone(PKG("again")), "a stand-in that became a whole pkg (stream=0 after stream=1): kept");
        CHECK(!gone(PKG("busy")), "a stream's stand-in whose data was in 100 s ago: kept (Sony may be finishing)");
        CHECK(gone(PKG("never")) && gone(NOTE("never")), "one from 7 hours ago that Sony never finished: gone");
        put_file(PKG("kept"), "pkg");
        put_file(NOTE("kept"), "/mnt/ext1/prospero-sender/install/kept.pkg\ninstalled=1\n");
        snprintf(q, sizeof(q), "%s/data/prospero-sender/keep-pkgs.conf", root);
        put_file(q, "");
        pf_startup_sweep();
        CHECK(!gone(PKG("kept")), "keep-pkgs.conf: nothing is swept");
    }

    printf(failures ? "\n%d FAILED\n" : "\nALL CHECKS PASSED\n", failures);
    return failures ? 1 : 0;
}
