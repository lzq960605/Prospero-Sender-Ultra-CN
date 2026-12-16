/* Receiver App 0.15: the fast install (src/playgo_fill.c) against a pretend PS5 in a folder.
 * Build and run (WSL, or any Linux):
 *   cd ~/ps5-build/receiver-app-0.15 && \
 *   gcc -std=c11 -O1 -Wall -Wextra -pthread -o /tmp/test_fast_install tests/test_fast_install.c && /tmp/test_fast_install
 * A pretend download service plays Sony: it copies the pkg slowly into the staging file, follows
 * pause and resume, and once every piece is in moves the file to /user/app/<title id>/ and writes app.json. */
#define PLAYGO_TEST 1
#define PLAYGO_HARNESS 1
#include "../src/playgo_fill.c"
#include <assert.h>

#define CID "UP6758-CUSA26506_00-1032205193267430"
#define TID "CUSA26506"
#define SIZE (65536u * 5 + 1234)

static char root[400];
static pthread_mutex_t fake_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char task_dir[700], url[300];
    uint64_t done;
    uint32_t run, phase;
    int accept_id, finished, stop, hand_user, pause_calls, resume_calls;
    int fast_sony;           /* the copy finishes by itself at once: a small pkg */
    int on_m2;
} fake;

static int failures;
#define CHECK(cond, what) do { if (cond) printf("  ok   %s\n", what); else { printf("  FAIL %s\n", what); failures++; } } while (0)

static void put_entry(FILE *f, uint32_t key, const void *v, uint32_t len) {
    fwrite(&key, 4, 1, f); fwrite(&len, 4, 1, f); fwrite(&len, 4, 1, f); fwrite(v, 1, len, f);
}

static void write_task(void) {                 /* fake_lock held */
    for (int c = 0; c < 2; c++) {
        char path[800], tmp[820];
        snprintf(path, sizeof(path), "%s/d%d.pdb", fake.task_dir, c);
        snprintf(tmp, sizeof(tmp), "%s.tmp", path);
        FILE *f = fopen(tmp, "wb");
        uint32_t zero = 0, six = 6;
        uint64_t total = SIZE;
        fwrite(&zero, 4, 1, f);
        put_entry(f, 0x64, &fake.phase, 4);
        put_entry(f, 0x65, &fake.run, 4);
        put_entry(f, 0x6b, &six, 4);
        put_entry(f, 0x7b, &total, 8);
        put_entry(f, 0x7a, &fake.done, 8);
        put_entry(f, 0x1388, fake.url, (uint32_t)strlen(fake.url));
        put_entry(f, 0x138a, &total, 8);
        put_entry(f, 0x138b, &fake.done, 8);
        put_entry(f, 0x74, CID, (uint32_t)strlen(CID));
        fclose(f);
        rename(tmp, path);
    }
}

static void write_map(const char *path, int pieces_in) {
    uint64_t pieces = (SIZE + PG_PIECE - 1) / PG_PIECE;
    size_t bits = (size_t)((pieces + 7) / 8), len = PG_MAP_HEAD + bits + 32;
    uint8_t *d = calloc(1, len);
    memcpy(d, "pdbm", 4);
    for (int i = 0; i < pieces_in; i++) d[PG_MAP_HEAD + i / 8] |= (uint8_t)(0x80u >> (i % 8));
    pg_sha256(d, len - 32, d + len - 32);
    FILE *f = fopen(path, "wb"); fwrite(d, 1, len, f); fclose(f);
    free(d);
}

static int map_all_in(const char *path) {
    size_t len = 0;
    uint8_t *d = pg_read_all(path, &len);
    if (!d) return 0;
    uint64_t pieces = (SIZE + PG_PIECE - 1) / PG_PIECE;
    int all = 1;
    for (uint64_t i = 0; i < pieces; i++) all &= (d[PG_MAP_HEAD + i / 8] >> (7 - i % 8)) & 1;
    uint8_t h[32];
    pg_sha256(d, len - 32, h);
    all &= !memcmp(h, d + len - 32, 32);
    free(d);
    return all;
}

static void mkdirs(const char *path) {
    char tmp[900];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    mkdir(tmp, 0777);
}

static uint8_t pkg[SIZE];
static char stage_dir[700], staging[800];

static void *fake_sony(void *arg) {
    (void)arg;
    for (;;) {
        usleep(20000);
        pthread_mutex_lock(&fake_lock);
        if (fake.stop) { pthread_mutex_unlock(&fake_lock); return NULL; }
        if (fake.finished || fake.run == 0) { pthread_mutex_unlock(&fake_lock); continue; }
        char pbm[800];
        snprintf(pbm, sizeof(pbm), "%s/app.pbm", stage_dir);
        if (map_all_in(pbm) || fake.fast_sony) {          /* every piece in: Sony finishes */
            char app_dir[700], dest[800], json[800];
            snprintf(app_dir, sizeof(app_dir), "%s%s/user/app/%s", root, fake.on_m2 ? "/mnt/ext1" : "", TID);
            mkdirs(app_dir);
            snprintf(dest, sizeof(dest), "%s/app.pkg", app_dir);
            if (fake.fast_sony) {                          /* it copied everything itself */
                int in = open(staging, O_WRONLY);
                if (pwrite(in, pkg, SIZE, 0) != SIZE) perror("pwrite");
                close(in);
            }
            rename(staging, dest);
            snprintf(json, sizeof(json), "%s/app.json", app_dir);
            FILE *j = fopen(json, "w"); fputs("{}\n", j); fclose(j);
            fake.done = SIZE;
            fake.phase = 3;
            fake.finished = 1;
            write_task();
        } else if (fake.done < SIZE / 3) {                 /* a slow copy: a third, then it waits (for the pause) */
            int out = open(staging, O_WRONLY);
            uint64_t n = 4096;
            if (pwrite(out, pkg + fake.done, n, (off_t)fake.done) != (ssize_t)n) perror("pwrite");
            close(out);
            fake.done += n;
            write_task();
        }
        pthread_mutex_unlock(&fake_lock);
    }
}

static int fake_pause(int id) {
    pthread_mutex_lock(&fake_lock);
    fake.pause_calls++;
    if (id == fake.accept_id) { fake.run = 0; fake.phase = 1; write_task(); }
    pthread_mutex_unlock(&fake_lock);
    return 0;
}

static int fake_resume(int id) {
    pthread_mutex_lock(&fake_lock);
    fake.resume_calls++;
    if (id == fake.accept_id) { fake.run = 2; fake.phase = 2; write_task(); }
    pthread_mutex_unlock(&fake_lock);
    return 0;
}

/* a person at the PS5: pauses when asked, resumes when asked */
static void *fake_user(void *arg) {
    (void)arg;
    for (int i = 0; i < 4000; i++) {
        usleep(10000);
        uint32_t state, detail;
        playgo_fast_status(fake.url, &state, &detail);
        pthread_mutex_lock(&fake_lock);
        if (state == PF_PAUSE_BY_HAND && fake.run) { fake.run = 0; write_task(); }
        if (state == PF_RESUME_BY_HAND && !fake.run) { fake.run = 2; write_task(); }
        int stop = fake.stop;
        pthread_mutex_unlock(&fake_lock);
        if (stop || state == PF_DONE || state == PF_FAILED || state == PF_SLOW) return NULL;
    }
    return NULL;
}

typedef struct {
    const char *name;
    const char *task;          /* the task folder's name */
    int accept_id;             /* the id the pretend service pauses (-1: no calls at all) */
    int by_hand, copy, m2, bad_map, fast_sony;
    uint32_t want;
    int stand_in;              /* 0.20 */
    int exdev;                 /* 0.21: the rename answers EXDEV */
    int on_m2;                 /* 0.22: Sony's task and staging file on the M.2 */
} scenario_t;

static uint32_t run(const scenario_t *sc) {
    printf("%s\n", sc->name);
    snprintf(root, sizeof(root), "/tmp/pg-fast-%d-%s", (int)getpid(), sc->task);
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd)) {}
    snprintf(pg_root, sizeof(pg_root), "%s", root);
    memset(&fake, 0, sizeof(fake));
    memset(&pf, 0, sizeof(pf));
    pf_bgft_tried = 0;
    pf_test_quick = 1;
    pf_test_copy = sc->copy;
    pf_test_exdev = sc->exdev;
    pf_pause = sc->accept_id < 0 ? NULL : fake_pause;
    pf_resume = sc->accept_id < 0 ? NULL : fake_resume;
    fake.accept_id = sc->accept_id;
    fake.fast_sony = sc->fast_sony;
    fake.on_m2 = sc->on_m2;
    snprintf(fake.url, sizeof(fake.url), "/user/data/prospero-sender/install/test.pkg");
    snprintf(fake.task_dir, sizeof(fake.task_dir), "%s%s/user/bgft/task/%s", root, sc->on_m2 ? "/mnt/ext1" : "", sc->task);
    snprintf(stage_dir, sizeof(stage_dir), "%s%s/user/playgo/app/%s/00", root, sc->on_m2 ? "/mnt/ext1" : "", CID);
    snprintf(staging, sizeof(staging), "%s/app.pkg", stage_dir);
    mkdirs(fake.task_dir);
    mkdirs(stage_dir);
    char inst[700], src[800], m2dir[700], m2src[800];
    snprintf(inst, sizeof(inst), "%s/user/data/prospero-sender/install", root);
    mkdirs(inst);
    snprintf(src, sizeof(src), "%s/test.pkg", inst);
    snprintf(m2dir, sizeof(m2dir), "%s/mnt/ext1/prospero-sender/install", root);
    snprintf(m2src, sizeof(m2src), "%s/test.pkg", m2dir);
    FILE *f;
    if (sc->stand_in) {                    /* 0.20: the M.2's pkg, stood in for in /data */
        mkdirs(m2dir);
        f = fopen(m2src, "wb"); fwrite(pkg, 1, SIZE, f); fclose(f);
        pf_stand_pin = pf_stand_head = 65536;
        CHECK(playgo_stand_in(m2src, src) == 0, "the stand-in is made");
        size_t got_len = 0;
        uint8_t *got = pg_read_all(src, &got_len);
        int zeros = 1;
        for (size_t i = 65536; got && i < SIZE - 65536; i++) zeros &= got[i] == 0;
        CHECK(got && got_len == SIZE && !memcmp(got, pkg, 65536) && !memcmp(got + SIZE - 65536, pkg + SIZE - 65536, 65536) && zeros,
              "it is the pkg's size, with its first and last bytes and nothing between");
        free(got);
        pf_stand_pin = 64ull << 20;
        pf_stand_head = 256ull << 20;
    } else if (sc->m2) {
        mkdirs(m2dir);
        f = fopen(m2src, "wb"); fwrite(pkg, 1, SIZE, f); fclose(f);
        if (symlink(m2src, src)) perror("symlink");
    } else {
        f = fopen(src, "wb"); fwrite(pkg, 1, SIZE, f); fclose(f);
    }
    f = fopen(staging, "wb"); fclose(f);
    if (truncate(staging, SIZE)) perror("truncate");
    char pbm[800], backup[800];
    snprintf(pbm, sizeof(pbm), "%s/app.pbm", stage_dir);
    snprintf(backup, sizeof(backup), "%s/app.pbm.backup", stage_dir);
    write_map(pbm, 0);
    if (sc->bad_map) { f = fopen(backup, "wb"); fputs("not a map", f); fclose(f); }
    else write_map(backup, 0);
    pthread_mutex_lock(&fake_lock);
    fake.run = 2;                       /* Sony's copy starts */
    fake.phase = 2;
    write_task();
    pthread_mutex_unlock(&fake_lock);

    pthread_t sony, user;
    pthread_create(&sony, NULL, fake_sony, NULL);
    pthread_create(&user, NULL, fake_user, NULL);
    for (int i = 0; sc->fast_sony && i < 500; i++) {     /* Sony done before the request is even looked at */
        pthread_mutex_lock(&fake_lock);
        int done = fake.finished;
        pthread_mutex_unlock(&fake_lock);
        if (done) break;
        usleep(10000);
    }
    int began = playgo_fast_begin(fake.url, (long)time(NULL));
    CHECK(began == 0, "the fast install starts");
    CHECK(playgo_fast_begin(fake.url, (long)time(NULL)) == EBUSY, "a second one waits its turn (EBUSY)");
    uint32_t state = 0, detail = 0;
    for (int i = 0; i < 3000; i++) {
        usleep(10000);
        playgo_fast_status(fake.url, &state, &detail);
        pthread_mutex_lock(&pf_lock);
        int running = pf.running;
        pthread_mutex_unlock(&pf_lock);
        if (!running) break;
    }
    pthread_mutex_lock(&fake_lock);
    fake.stop = 1;
    pthread_mutex_unlock(&fake_lock);
    pthread_join(sony, NULL);
    pthread_join(user, NULL);
    printf("  (state %u: %s)\n", state, pf.message);
    CHECK(state == sc->want, "it ends in the state expected");

    char dest[800];
    snprintf(dest, sizeof(dest), "%s%s/user/app/%s/app.pkg", root, sc->on_m2 ? "/mnt/ext1" : "", TID);
    if (state == PF_DONE) {
        size_t len = 0;
        uint8_t *got = pg_read_all(dest, &len);
        CHECK(got && len == SIZE && !memcmp(got, pkg, SIZE), "the installed app.pkg is the pkg, byte for byte");
        free(got);
        struct stat st;
        CHECK(lstat(src, &st) < 0, "the sent pkg is gone from the install folder (moved, not left as a second copy)");
        if (sc->m2 || sc->stand_in) CHECK(lstat(m2src, &st) < 0, "the M.2's copy is gone too");
        char note[900];
        snprintf(note, sizeof(note), "%s.m2", src);
        if (sc->stand_in) CHECK(lstat(note, &st) < 0, "and the stand-in's note");
        char save[900];
        snprintf(save, sizeof(save), "%s.pgsave", pbm);
        if (!sc->fast_sony) CHECK(stat(save, &st) < 0, "no saved maps left behind");
    }
    if (state == PF_SLOW) {
        struct stat st;
        CHECK(stat(src, &st) == 0, "the pkg is still where it was sent (Sony reads it)");
        CHECK(fake.run == 2, "Sony's own copy was resumed");
        if (sc->stand_in) {
            size_t whole_len = 0;
            uint8_t *whole = pg_read_all(src, &whole_len);
            CHECK(whole && whole_len == SIZE && !memcmp(whole, pkg, SIZE), "the stand-in is the whole pkg now, so Sony copies real bytes");
            free(whole);
        }
    }
    char status[800];
    snprintf(status, sizeof(status), "%s/fast-install.txt", root);
    size_t len = 0;
    uint8_t *text = pg_read_all(status, &len);
    unsigned st_state = 0;
    CHECK(text && sscanf((char *)text, "%u", &st_state) == 1 && st_state == state, "fast-install.txt has the state");
    free(text);
    printf("  (pause calls %d, resume calls %d)\n", fake.pause_calls, fake.resume_calls);
    return state;
}

int main(void) {
    srand(7);
    for (size_t i = 0; i < SIZE; i++) pkg[i] = (uint8_t)rand();
    scenario_t all[] = {
        {"rename, paused and resumed by the download service (task 00000026 = id 0x26)", "00000026", 0x26, 0, 0, 0, 0, 0, PF_DONE},
        {"the task's id is its folder's number in decimal (the hex guess is tried first)", "00000030", 30, 0, 0, 0, 0, 0, PF_DONE},
        {"no download service calls: paused and resumed by hand", "00000027", -1, 1, 0, 0, 0, 0, PF_DONE},
        {"across drives: copied onto the staging file", "00000028", 0x28, 0, 1, 0, 0, 0, PF_DONE},
        {"the M.2's pkg through a link in /data (rename of the real file)", "00000029", 0x29, 0, 0, 1, 0, 0, PF_DONE},
        {"a map that isn't the layout known: nothing moves, Sony's own install goes on", "0000002a", 0x2a, 0, 0, 0, 1, 0, PF_SLOW},
        {"a small pkg Sony finishes before the pause (its copy of the pkg isn't kept)", "0000002b", 0x2b, 0, 0, 0, 0, 1, PF_DONE},
        {"0.20: the M.2's pkg through a stand-in in /data (renamed onto staging on the same drive)", "0000002c", 0x2c, 0, 0, 0, 0, 0, PF_DONE, 1},
        {"0.20: the same, staged on the other drive (copied from the M.2)", "0000002d", 0x2d, 0, 1, 0, 0, 0, PF_DONE, 1},
        {"0.21: a stand-in, and the rename answers EXDEV (Sony staged on the internal drive): copied from the M.2",
         "0000002f", 0x2f, 0, 0, 0, 0, 0, PF_DONE, 1, 1},
        {"0.22: an M.2 install: Sony's task and staging file on the M.2 (task 20000001), the pkg renamed there",
         "20000001", 0x20000001, 0, 0, 0, 0, 0, PF_DONE, 1, 0, 1},
        {"0.20: a stand-in, and the fast way fails (a map of an unknown layout): the stand-in is made whole first",
         "0000002e", 0x2e, 0, 0, 0, 1, 0, PF_SLOW, 1},
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(*all); i++) run(&all[i]);
    printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
