/* ---- Receiver 78: never two receivers ----------------------------------
 * 2026-10-30 22:07: receiver 76 had lost its port 9030 but went on running,
 * holding the AX88179, the RTL8157 and the USB bridge cable. Receiver 77 then
 * got the port, found every adapter busy (errno 16) and said "not plugged
 * in", and a send split between the two. Two guards:
 *
 * 1. A receiver that loses its listening socket quits (port_watch): the next
 *    one then gets the adapters too.
 * 2. Each receiver writes its pid and the boot's start time to GHOST_PID_FILE.
 *    A receiver that gets port 9030 (so nothing else listens there) and finds
 *    that file naming another live process of this boot with its own process
 *    name, ends that one first (SIGKILL) and waits for it to go, so its
 *    adapters are free.
 *
 * Receivers before 78 write no pid file; the sender (6.16) tells those to
 * quit over the lane they still answer on (pw_bonded.quit_ghosts). */

#define GHOST_PID_FILE "/data/prospero-sender/receiver.pid"

static long ghost_boot_epoch(void) {
    struct timespec up;
    clock_gettime(CLOCK_MONOTONIC, &up);
    return (long)time(NULL) - (long)up.tv_sec;
}

/* the process's name (kinfo_proc's ki_comm), "" when it can't be read */
static void ghost_proc_name(pid_t pid, char *out, size_t size) {
    out[0] = '\0';
#ifdef __FreeBSD__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    struct kinfo_proc kp;
    size_t len = sizeof(kp);
    memset(&kp, 0, sizeof(kp));
    if (sysctl(mib, 4, &kp, &len, NULL, 0) < 0 || len < offsetof(struct kinfo_proc, ki_comm) + 1) return;
    snprintf(out, size, "%.*s", (int)sizeof(kp.ki_comm), kp.ki_comm);
#else
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)size, f)) out[strcspn(out, "\n")] = '\0';
    fclose(f);
#endif
}

/* Called from main() once port 9030 is ours, before any thread. */
__attribute__((unused)) static void ghost_clear(void) {
    const char *file = getenv("MUX_PID_FILE") ? getenv("MUX_PID_FILE") : GHOST_PID_FILE;
    long old = 0, boot = 0;
    FILE *f = fopen(file, "r");
    if (f) {
        if (fscanf(f, "%ld %ld", &old, &boot) != 2) old = 0;
        fclose(f);
    }
    long diff = ghost_boot_epoch() - boot;
    pid_t me = getpid();
    if (old > 1 && (pid_t)old != me && diff > -120 && diff < 120 && kill((pid_t)old, 0) == 0) {
        char mine[64], theirs[64], line[300];
        ghost_proc_name(me, mine, sizeof(mine));
        ghost_proc_name((pid_t)old, theirs, sizeof(theirs));
        if (mine[0] && !strcmp(mine, theirs)) {
            kill((pid_t)old, SIGKILL);
            int gone = 0;
            for (int i = 0; i < 50 && !gone; i++) {    /* up to 5 s for its adapters to come free */
                if (kill((pid_t)old, 0) < 0 && errno == ESRCH) gone = 1;
                else usleep(100000);
            }
            snprintf(line, sizeof(line), "an earlier receiver (pid %ld) still ran without port %d: ended it%s",
                     old, LISTEN_PORT, gone ? "" : " (it hasn't gone yet)");
            lan_log(line, "", 0);
        } else {
            snprintf(line, sizeof(line), "%s names pid %ld, now \"%s\" (not a receiver): left alone",
                     file, old, theirs[0] ? theirs : "?");
            lan_log(line, "", 0);
        }
    }
    f = fopen(file, "w");
    if (f) {
        fprintf(f, "%d %ld\n", (int)me, ghost_boot_epoch());
        fclose(f);
    }
}

/* 1 while sock is still a listening socket */
static int ghost_listening(int sock) {
    int on = 0;
    socklen_t len = sizeof(on);
    if (getsockopt(sock, SOL_SOCKET, SO_ACCEPTCONN, &on, &len) < 0) return errno == EBADF || errno == ENOTSOCK ? 0 : -1;
    return on != 0;
}

static int ghost_sock = -1;
__attribute__((unused)) static void ghost_set_sock(int sock) { ghost_sock = sock; }

static void ghost_quit(const char *why) {
    char line[200];
    snprintf(line, sizeof(line), "port %d %s: this receiver quits so a new one gets its adapters", LISTEN_PORT, why);
    lan_log(line, "", 0);
    printf("[MUX] %s\n", line);
    _exit(0);
}

static void *ghost_watch_thread(void *arg) {
    (void)arg;
    while (1) {
        sleep(5);
        if (lanes_parked() || ghost_sock < 0) continue;   /* 0.56 harmony: intentionally parked */
        if (ghost_listening(ghost_sock) == 0) ghost_quit("is no longer this receiver's");
    }
    return NULL;
}

/* After listen(): watches the socket every 5 s. Off when SO_ACCEPTCONN
 * doesn't answer for a socket that does listen. */
__attribute__((unused)) static void ghost_watch(int sock) {
    ghost_sock = sock;
    if (ghost_listening(sock) != 1) {
        lan_log("port watch off (SO_ACCEPTCONN not answered)", "", 0);
        return;
    }
    pthread_t tid;
    if (pthread_create(&tid, NULL, ghost_watch_thread, NULL) == 0) pthread_detach(tid);
}

/* accept() failing this way means the socket is gone */
__attribute__((unused)) static void ghost_accept_failed(int error) {
    if (error == EBADF || error == ENOTSOCK || error == EINVAL) ghost_quit("stopped taking connections");
}
