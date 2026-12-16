/* ---- Receiver 85: the leaderboard mailbox ---------------------------------
 * A console that can't reach the internet can still post scores while the
 * sender is open. Quantum Slipstream leaves a request here, the sender (which
 * has the PC's internet) collects it, does it and leaves the answer. Nothing
 * here goes to disk and nothing is sent anywhere by the receiver.
 *
 * SVC_LB on the service port. The body is text, the answer is length (u32),
 * then text.
 *   Game:   "put\t<METHOD> <PATH>\n<BODY>" -> "id <N>", or "nosender" when no
 *           sender has asked in LB_SENDER_S, or "toolarge".
 *           "get\t<N>" -> "pending", "reply <BODY>" (once) or "none".
 *   Sender: "take" -> up to four "R <N> <BYTES>\n<REQUEST>" in a row.
 *           "ans\t<N>\t<BODY>" -> "ok" or "none".
 * Memory only: LB_SLOTS entries, the oldest goes when it's full, and each is
 * dropped after LB_KEEP_S. */
#define LB_SLOTS 16
#define LB_REQ_MAX 700
#define LB_REPLY_MAX 3200
#define LB_KEEP_S 600
#define LB_SENDER_S 10
#define LB_TAKE_MAX 4
enum { LB_FREE, LB_WAITING, LB_TAKEN, LB_ANSWERED };
typedef struct {
    uint32_t id;
    int state;
    uint64_t at;              /* mono_us() of the put */
    char req[LB_REQ_MAX];
    char reply[LB_REPLY_MAX];
} lb_slot_t;
static lb_slot_t lb_slots[LB_SLOTS];
static pthread_mutex_t lb_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t lb_next_id = 1;
static uint64_t lb_sender_at;  /* mono_us() of the last take; 0: never */

static void lb_expire(uint64_t now) {
    for (int i = 0; i < LB_SLOTS; i++)
        if (lb_slots[i].state != LB_FREE && now - lb_slots[i].at > (uint64_t)LB_KEEP_S * 1000000)
            lb_slots[i].state = LB_FREE;
}
static lb_slot_t *lb_find(uint32_t id) {
    for (int i = 0; i < LB_SLOTS; i++)
        if (lb_slots[i].state != LB_FREE && lb_slots[i].id == id) return &lb_slots[i];
    return NULL;
}

/* the answer text for one request; returns its length */
static int lb_handle(const char *body, uint32_t len, char *out, int cap) {
    uint64_t now = mono_us();
    int n = 0;
    out[0] = 0;
    pthread_mutex_lock(&lb_lock);
    lb_expire(now);
    if (!strncmp(body, "put\t", 4)) {
        if (len - 4 >= LB_REQ_MAX) n = snprintf(out, cap, "toolarge");
        else if (!lb_sender_at || now - lb_sender_at > (uint64_t)LB_SENDER_S * 1000000) n = snprintf(out, cap, "nosender");
        else {
            lb_slot_t *s = NULL;
            for (int i = 0; i < LB_SLOTS; i++) {
                if (lb_slots[i].state == LB_FREE) { s = &lb_slots[i]; break; }
                if (!s || lb_slots[i].at < s->at) s = &lb_slots[i];
            }
            s->id = lb_next_id++;
            s->at = now;
            s->state = LB_WAITING;
            memcpy(s->req, body + 4, len - 4);
            s->req[len - 4] = 0;
            n = snprintf(out, cap, "id %u", s->id);
        }
    } else if (!strncmp(body, "get\t", 4)) {
        lb_slot_t *s = lb_find((uint32_t)strtoul(body + 4, NULL, 10));
        if (!s) n = snprintf(out, cap, "none");
        else if (s->state != LB_ANSWERED) n = snprintf(out, cap, "pending");
        else {
            n = snprintf(out, cap, "reply %s", s->reply);
            s->state = LB_FREE;
        }
    } else if (!strcmp(body, "take")) {
        int taken = 0;
        lb_sender_at = now;
        for (int i = 0; i < LB_SLOTS && taken < LB_TAKE_MAX; i++) {
            lb_slot_t *s = &lb_slots[i];
            if (s->state != LB_WAITING) continue;
            int m = snprintf(out + n, cap - n, "R %u %d\n%s", s->id, (int)strlen(s->req), s->req);
            if (m < 0 || m >= cap - n) break;
            n += m;
            s->state = LB_TAKEN;
            taken++;
        }
    } else if (!strncmp(body, "ans\t", 4)) {
        char *end;
        uint32_t id = (uint32_t)strtoul(body + 4, &end, 10);
        lb_slot_t *s = *end == '\t' ? lb_find(id) : NULL;
        if (s && s->state == LB_TAKEN) {
            snprintf(s->reply, sizeof(s->reply), "%s", end + 1);
            s->state = LB_ANSWERED;
            n = snprintf(out, cap, "ok");
        } else n = snprintf(out, cap, "none");
    } else n = snprintf(out, cap, "none");
    pthread_mutex_unlock(&lb_lock);
    if (n < 0) n = 0;
    if (n >= cap) n = cap - 1;
    return n;
}

static void svc_lb(int sock, const char *body, uint32_t len) {
    static __thread char out[LB_TAKE_MAX * (LB_REQ_MAX + 32) + LB_REPLY_MAX];
    uint32_t n = (uint32_t)lb_handle(body, len, out, sizeof(out));
    if (svc_send_all(sock, &n, 4) == 0) svc_send_all(sock, out, n);
}

/* "; lb relay: N waiting; sender seen Xs ago" for the status line, once there's
 * anything to say */
static void lb_status(char *out, size_t size) {
    uint64_t now = mono_us();
    int waiting = 0;
    pthread_mutex_lock(&lb_lock);
    lb_expire(now);
    for (int i = 0; i < LB_SLOTS; i++) waiting += lb_slots[i].state == LB_WAITING;
    uint64_t seen = lb_sender_at;
    pthread_mutex_unlock(&lb_lock);
    if (!seen && !waiting) { out[0] = 0; return; }
    if (seen) snprintf(out, size, "; lb relay: %d waiting; sender seen %us ago", waiting, (unsigned)((now - seen) / 1000000));
    else snprintf(out, size, "; lb relay: %d waiting", waiting);
}
