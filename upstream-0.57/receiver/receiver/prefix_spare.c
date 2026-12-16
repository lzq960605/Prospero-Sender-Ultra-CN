/* ---- Receiver 80: a ready-made Wine prefix ------------------------------
 * 2026-10-31 00:53: of an Alan Wake 2 send's 1,865 small files, nearly all
 * were the game's Wine prefix, and while files are being created the PS5
 * writes everything slower (the M.2 down to 139 MB/s for a moment, new large
 * files 230-310 ms to open). Most of a prefix is the base prefix, the same
 * for every game, and a folder moved inside one drive is one rename however
 * many files it holds. So:
 *
 *   pmake <id> <prefix>: after a send, the sender names (in
 *     prefix-spare.conf, "size<TAB>path" a line) the prefix's files that are
 *     the base prefix's own, and its id (a hash of the base prefix). A thread
 *     copies those still at that size into PS_DIR/<id>.part while no send
 *     is going on (a send pauses it), then renames it PS_DIR/<id> and writes
 *     PS_DIR/<id>.done: the count, then the "size<TAB>path" lines copied, so
 *     the sender knows which files it can leave out. Older spares go to the
 *     trash. One spare at a time.
 *   ptake <id> <prefix>: at the start of a send into a prefix that isn't
 *     there yet, PS_DIR/<id> is renamed to it: those files are there at
 *     once, and the sender leaves them out. A new spare is made after.
 *
 * Both are svc_drive ops: "op\tcount\tid\tpath". */

static pthread_mutex_t ps_lock = PTHREAD_MUTEX_INITIALIZER;
static int ps_busy;                  /* a pmake copy is running */

static void ps_roots(char *root, size_t rsize, char *conf, size_t csize) {
#ifdef MUX_SVC_TEST
    if (svc_test_root) {
        snprintf(root, rsize, "%s/prospero-sender", svc_test_root);
        snprintf(conf, csize, "%s/prefix-spare.conf", svc_test_root);
        return;
    }
#endif
    snprintf(root, rsize, "/data/prospero-sender");
    snprintf(conf, csize, "/data/prospero-sender/prefix-spare.conf");
}

static int ps_id_ok(const char *id) {
    size_t n = strlen(id);
    if (n < 8 || n > 40) return 0;
    for (size_t i = 0; i < n; i++)
        if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return 0;
    return 1;
}

/* a game's prefix folder: <root>/prefixes/<name>, nothing deeper */
static int ps_prefix_ok(const char *root, const char *path) {
    char want[700];
    snprintf(want, sizeof(want), "%s/prefixes/", root);
    size_t n = strlen(want);
    return !strncmp(path, want, n) && path[n] && !strchr(path + n, '/') && !has_dotdot(path);
}

static void ps_to_trash(const char *path) {
    char trash[600], to[1300];
    static unsigned serial;
    if (!svc_trash_for(path, trash, sizeof(trash))) return;
    mkdir(trash, 0777);
    const char *base = strrchr(path, '/') + 1;
    snprintf(to, sizeof(to), "%s/%llu-p%u-%s", trash, (unsigned long long)mono_us(), ++serial, base);
    if (rename(path, to) == 0) svc_trash_note(trash);
}

/* PS_DIR/<id> into prefix; 0, ENOENT (no spare of that id), EEXIST (prefix there) */
static int32_t ps_take(const char *id, const char *prefix, uint32_t *count) {
    char root[600], conf[700], spare[800], done[800];
    ps_roots(root, sizeof(root), conf, sizeof(conf));
    if (!ps_id_ok(id) || !ps_prefix_ok(root, prefix)) return EPERM;
    snprintf(spare, sizeof(spare), "%s/.pw-prefix-spare/%s", root, id);
    snprintf(done, sizeof(done), "%s.done", spare);
    struct stat st;
    if (lstat(prefix, &st) == 0) return EEXIST;
    pthread_mutex_lock(&ps_lock);
    FILE *f = fopen(done, "r");
    unsigned n = 0;
    int32_t error = 0;
    if (!f || fscanf(f, "%u", &n) != 1 || stat(spare, &st) < 0 || !S_ISDIR(st.st_mode)) error = ENOENT;
    if (f) fclose(f);
    if (!error) {
        char parent[800];
        snprintf(parent, sizeof(parent), "%s/prefixes", root);
        mkdir_p(parent);
        if (rename(spare, prefix) < 0) error = errno;
        else unlink(done);
    }
    pthread_mutex_unlock(&ps_lock);
    *count = n;
    char line[1200];
    if (error) snprintf(line, sizeof(line), "prefix spare: %s not made from a spare: %s", prefix, strerror(error));
    else snprintf(line, sizeof(line), "prefix spare: %s made at once from the spare (%u files)", prefix, n);
    lan_log(line, "", 0);
    return error;
}

static int ps_copy(const char *from, const char *to, char *buf, size_t size) {
    int in = open(from, O_RDONLY);
    if (in < 0) return errno;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
        int err = errno;
        close(in);
        return err;
    }
    int error = 0;
    ssize_t got;
    while ((got = read(in, buf, size)) > 0) {
        ssize_t at = 0;
        while (at < got) {
            ssize_t put = write(out, buf + at, (size_t)(got - at));
            if (put <= 0) { error = put < 0 ? errno : EIO; break; }
            at += put;
        }
        if (error) break;
    }
    if (got < 0 && !error) error = errno;
    if (close(out) < 0 && !error) error = errno;
    close(in);
    return error;
}

/* no data arriving for 10 s: not sending (the copy waits while a send goes on) */
static uint64_t ps_seen, ps_since;
static void ps_wait_quiet(void) {
    uint64_t quiet = 10000000ull;
#ifdef MUX_SVC_TEST
    if (getenv("MUX_SPARE_QUIET_MS")) quiet = (uint64_t)atoi(getenv("MUX_SPARE_QUIET_MS")) * 1000;  /* tests */
#endif
    while (1) {
        uint64_t now = __atomic_load_n(&st_bytes, __ATOMIC_RELAXED);
        if (now != ps_seen || !ps_since) {
            ps_seen = now;
            ps_since = mono_us();
        }
        if (mono_us() - ps_since >= quiet) return;
        usleep(quiet < 5000000ull ? 20000 : 500000);
    }
}

typedef struct { char id[48]; char prefix[700]; char root[600]; char list[700]; } ps_job_t;

static void *ps_make_thread(void *arg) {
    ps_job_t *job = arg;
    char dir[800], part[800], final_dir[800], done[800], line[1500];
    snprintf(dir, sizeof(dir), "%s/.pw-prefix-spare", job->root);
    snprintf(part, sizeof(part), "%s/%s.part", dir, job->id);
    snprintf(final_dir, sizeof(final_dir), "%s/%s", dir, job->id);
    snprintf(done, sizeof(done), "%s.done", final_dir);
    mkdir_p(dir);
    /* older spares (another base prefix) and a half-made one: to the trash */
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        char old[1100];
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            snprintf(old, sizeof(old), "%s/%s", dir, e->d_name);
            if (strstr(e->d_name, ".done")) {
                if (strncmp(e->d_name, job->id, strlen(job->id))) unlink(old);
                continue;
            }
            if (!strcmp(e->d_name, job->id)) continue;
            ps_to_trash(old);
        }
        closedir(d);
    }
    FILE *list = fopen(job->list, "r");
    char made[900];
    snprintf(made, sizeof(made), "%s/%s.lines", dir, job->id);
    FILE *lines = fopen(made, "w");          /* the "size<TAB>path" lines copied, for .done */
    size_t bsize = 1u << 20;
    char *buf = malloc(bsize);
    unsigned copied = 0, failed = 0;
    uint64_t bytes = 0, t0 = mono_us();
    int error = (!list || !buf || !lines) ? (list ? (buf ? errno : ENOMEM) : errno) : 0;
    if (!error && mkdir(part, 0777) < 0) error = errno;
    char rel[1000], from[1800], to[1800];
    while (!error && fgets(rel, sizeof(rel), list)) {
        rel[strcspn(rel, "\r\n")] = '\0';
        if (!rel[0] || rel[0] == '#') continue;
        char *end;
        unsigned long long want = strtoull(rel, &end, 10);
        if (end == rel || *end != '\t') continue;
        memmove(rel, end + 1, strlen(end + 1) + 1);
        if (!rel[0] || rel[0] == '/' || has_dotdot(rel)) continue;
        if (copied % 50 == 0) ps_wait_quiet();         /* never during a send */
        snprintf(from, sizeof(from), "%s/%s", job->prefix, rel);
        snprintf(to, sizeof(to), "%s/%s", part, rel);
        char *slash = strrchr(to, '/');
        if (slash) {
            *slash = '\0';
            mkdir_p(to);
            *slash = '/';
        }
        struct stat st;
        /* a file changed since the send (the game started and rewrote it): left out */
        int err = stat(from, &st) == 0 && S_ISREG(st.st_mode) && (unsigned long long)st.st_size == want
                      ? ps_copy(from, to, buf, bsize) : ENOENT;
        if (err) {
            if (++failed > 20) error = err;          /* the prefix changed under it: no spare */
            continue;
        }
        copied++;
        bytes += (uint64_t)st.st_size;
        if (fprintf(lines, "%llu\t%s\n", want, rel) < 0) error = EIO;
    }
    if (list) fclose(list);
    if (lines && fclose(lines) != 0 && !error) error = errno;
    free(buf);
    if (!error && copied == 0) error = ENOENT;
    pthread_mutex_lock(&ps_lock);
    if (!error) {
        struct stat st;
        if (lstat(final_dir, &st) == 0) ps_to_trash(final_dir);
        if (rename(part, final_dir) < 0) error = errno;
    }
    if (!error) {
        /* .done: the count, then the lines (written beside and renamed: whole or not there) */
        char tmp[900];
        snprintf(tmp, sizeof(tmp), "%s.tmp", done);
        FILE *f = fopen(tmp, "w"), *in = fopen(made, "r");
        if (!f || !in || fprintf(f, "%u\n", copied) < 0) error = errno ? errno : EIO;
        size_t n;
        char chunk[8192];
        while (!error && (n = fread(chunk, 1, sizeof(chunk), in)) > 0)
            if (fwrite(chunk, 1, n, f) != n) error = EIO;
        if (in) fclose(in);
        if (f && fclose(f) != 0 && !error) error = errno;
        if (!error && rename(tmp, done) < 0) error = errno;
        if (error) unlink(tmp);
    }
    unlink(made);
    if (error) {
        struct stat st;
        if (lstat(part, &st) == 0) ps_to_trash(part);
        unlink(done);
    }
    ps_busy = 0;
    pthread_mutex_unlock(&ps_lock);
    if (error)
        snprintf(line, sizeof(line), "prefix spare: not made from %s: %s (%u files copied, %u missing)", job->prefix,
                 strerror(error), copied, failed);
    else
        snprintf(line, sizeof(line), "prefix spare: made from %s: %u files, %llu MB in %.0f s (%u missing)",
                 job->prefix, copied, (unsigned long long)(bytes >> 20), (double)(mono_us() - t0) / 1e6, failed);
    lan_log(line, "", 0);
    free(job);
    return NULL;
}

/* starts the copy; 0, EEXIST (that spare is there already), EBUSY (one is being made) */
static int32_t ps_make(const char *id, const char *prefix) {
    char root[600], conf[700], done[800];
    ps_roots(root, sizeof(root), conf, sizeof(conf));
    if (!ps_id_ok(id) || !ps_prefix_ok(root, prefix)) return EPERM;
    snprintf(done, sizeof(done), "%s/.pw-prefix-spare/%s.done", root, id);
    struct stat st;
    if (stat(done, &st) == 0) return EEXIST;
    if (stat(prefix, &st) < 0 || !S_ISDIR(st.st_mode)) return ENOENT;
    pthread_mutex_lock(&ps_lock);
    int32_t error = ps_busy ? EBUSY : 0;
    ps_job_t *job = error ? NULL : calloc(1, sizeof(*job));
    if (!error && !job) error = ENOMEM;
    if (!error) {
        snprintf(job->id, sizeof(job->id), "%s", id);
        snprintf(job->prefix, sizeof(job->prefix), "%s", prefix);
        snprintf(job->root, sizeof(job->root), "%s", root);
        snprintf(job->list, sizeof(job->list), "%s", conf);
        pthread_t tid;
        if (pthread_create(&tid, NULL, ps_make_thread, job) != 0) {
            error = EAGAIN;
            free(job);
        } else {
            pthread_detach(tid);
            ps_busy = 1;
        }
    }
    pthread_mutex_unlock(&ps_lock);
    if (!error) {
        char line[900];
        snprintf(line, sizeof(line), "prefix spare: making one from %s while no send goes on", prefix);
        lan_log(line, "", 0);
    }
    return error;
}
