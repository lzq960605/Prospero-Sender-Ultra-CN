/* Prospero Receiver App 0.34: Datapede, a game in the picture. SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Included by viz.c (it draws with viz.c's own lines and faces); not a file to compile by itself.
 *
 * Light bikes on the data city's streets. Each leaves a wall of light behind it that never goes
 * out. A bike that runs into another bike's wall is gone; its own wall does nothing to it. The
 * last bike running wins. The player's bike is seen from behind:
 *   left stick (or the d-pad)   left, right or straight on at the next crossing
 *   X / O                       faster / slower
 *   L2 / R2                     the camera closer / farther, out to the whole planet
 *   right stick                 turns the planet under the camera (near the street: looks round)
 *   R3                          the camera back behind the bike
 *   OPTIONS                     back to the receiver's picture
 *
 * The grid is the city's own: the crossings of the 36 meridian streets with the ring streets
 * -RING_MAX..RING_MAX. A bike rides the middle of a street from crossing to crossing and turns
 * square. What a bike has ridden is kept per block (dp_edge_t: from each end, whose and how far)
 * and per crossing (whose). Nothing here runs unless a controller's X was pressed: no thread, no
 * memory beyond these tables, and viz_advance and viz_render call it once each.
 *
 * So that a round always ends: when no CPU bike can reach a crossing nobody has taken ("grid
 * lock") for DP_LOCK_S seconds, the bike that took the most crossings wins. */
#include <stdlib.h>

#define DP_MAX 6                        /* the player and up to 5 CPU bikes (6 colors: ROYGBP) */
#define DP_RINGS (2 * RING_MAX + 1)
#define DP_NODES (MERIDIANS * DP_RINGS)
#define DP_RIGHT 3                      /* headings to add for a turn to the screen's right; left: 1 */
#define DP_WALL 9.0f                    /* a trail's height (0.40: taller to stand out from street circuitry) */
#define DP_SPEED_MIN 26.0f
#define DP_SPEED_MAX 125.0f
#define DP_SPEED_START 52.0f
#define DP_CAM_LOW 11.0f                /* the camera's height when it is closest */
#define DP_CAM_HIGH 1150.0f              /* and when it is farthest: the whole planet */
#define DP_ZOOM_START 0.14f
#define DP_LOOK_REST 0.20f              /* the camera stands this far (radians) round from straight behind: the bike's side shows, and its trail */
#define DP_LOCK_S 10.0f
#define DP_BIKE 1.25f                   /* the bike's model: this many of the world's units to one of its own */
#define DP_WHEEL_R 1.6f                 /* in the model's units: a wheel's radius, and how far from the middle its axle is */
#define DP_WHEEL_X 2.9f

enum { DP_OFF, DP_MENU, DP_COUNT, DP_PLAY, DP_OVER };
enum { DP_NONE, DP_WON, DP_CRASHED, DP_LOST_GROUND, DP_WON_GROUND };

typedef struct {
    signed char own[2];                 /* whose trail runs in from its west or south end [0], its east or north end [1]; -1: nobody's */
    float ext[2];                       /* how far in, 0..1 of the block */
} dp_edge_t;

typedef struct {
    int alive, cpu;
    int m, k, heading;                  /* the crossing it left, and which way */
    float t;                            /* how far along the block, 0..1 */
    float speed, cruise;
    int want;                           /* at the next crossing: -1 left, 0 straight on, 1 right */
    float lam, phi;
    int ground;                         /* crossings it took */
    float dead_for;
    float yaw, lean, spin;              /* as it is drawn: turning into its heading, leaning as it turns, its wheels' angle */
    uint32_t seed;
} dp_bike_t;

static const float dp_base_colour[DP_MAX][3] = {
    {255, 40, 40},   /* RED */
    {255, 160, 0},   /* ORANGE (deeper, distinct from yellow) */
    {200, 255, 0},   /* YELLOW (lime shift, distinct from orange) */
    {40, 255, 90},   /* GREEN */
    {40, 100, 255},  /* BLUE */
    {180, 40, 255},  /* PURPLE */
};
static const char *const dp_base_colour_name[DP_MAX] = {"RED", "ORANGE", "YELLOW", "GREEN", "BLUE", "PURPLE"};
/* mutable copy: index 0 is the player's chosen color, rest are the remaining colors */
static float dp_colour[DP_MAX][3];
static const char *dp_colour_name[DP_MAX];

static dp_edge_t dp_ring[MERIDIANS][DP_RINGS];          /* the block east of crossing (m, k) */
static dp_edge_t dp_mer[MERIDIANS][DP_RINGS - 1];       /* the block north of crossing (m, k) */
static signed char dp_node[MERIDIANS][DP_RINGS];        /* whose crossing; -1: nobody's */
static dp_bike_t dp_bike[DP_MAX];
static int dp_state, dp_cpus = 3, dp_players, dp_result, dp_by = -1, dp_autopilot, dp_my_colour;
static float dp_t, dp_idle, dp_absent, dp_lock, dp_check;
static viz_pad_t dp_pad;
static int dp_pad_fresh, dp_pad_live, dp_flick;
static uint32_t dp_was, dp_rounds;
static float dp_zoom = DP_ZOOM_START, dp_zoom_now = DP_ZOOM_START, dp_yaw, dp_look, dp_ox, dp_oy, dp_shake;
static float *dp_z;
static void dp_mesh_make(void);
static void dp_prepare(void);
static int dp_mem_take(void);
static void dp_mem_give(void);
static int dp_mv_n;
static float dp_wall_lut[256], dp_pulse_lut[256];
static unsigned short dp_vig[256];

void viz_pad(const viz_pad_t *pad) {
    dp_pad = *pad;
    dp_pad_fresh = 1;
}

int viz_game_on(void) { return dp_state >= DP_COUNT; }

static int dp_mod(int a, int n) {
    int r = a % n;
    return r < 0 ? r + n : r;
}

static int dp_turn(int heading, int want) { return (heading + (want > 0 ? DP_RIGHT : 4 - DP_RIGHT)) & 3; }
static int dp_valid(int k, int heading) { return !(heading == 0 && k >= RING_MAX) && !(heading == 2 && k <= -RING_MAX); }

/* the block ahead of crossing (m, k); side: which of its ends that crossing is. Only for a valid heading. */
static dp_edge_t *dp_edge(int m, int k, int heading, int *side) {
    m = dp_mod(m, MERIDIANS);
    switch (heading) {
    case 0: *side = 0; return &dp_mer[m][k + RING_MAX];
    case 1: *side = 0; return &dp_ring[m][k + RING_MAX];
    case 2: *side = 1; return &dp_mer[m][k - 1 + RING_MAX];
    default: *side = 1; return &dp_ring[dp_mod(m - 1, MERIDIANS)][k + RING_MAX];
    }
}

/* nothing of another bike's in the block ahead, nor at the crossing it ends at */
static int dp_open(int p, int m, int k, int heading) {
    if (!dp_valid(k, heading)) return 0;
    int side;
    const dp_edge_t *e = dp_edge(m, k, heading, &side);
    if ((e->own[0] >= 0 && e->own[0] != p) || (e->own[1] >= 0 && e->own[1] != p)) return 0;
    int owner = dp_node[dp_mod(m + (int)head_e[heading], MERIDIANS)][k + (int)head_n[heading] + RING_MAX];
    return owner < 0 || owner == p;
}

/* How many crossings nobody has taken bike p can still get to from (m, k), up to 60, and how many
 * blocks away the nearest is (99: none). */
static int dp_reach(int p, int m, int k, int *nearest) {
    static unsigned char seen[MERIDIANS][DP_RINGS], depth[DP_NODES];
    static short queue[DP_NODES];
    int head = 0, tail = 0, fresh = 0;
    memset(seen, 0, sizeof(seen));
    *nearest = 99;
    m = dp_mod(m, MERIDIANS);
    queue[tail] = (short)(m * DP_RINGS + k + RING_MAX);
    depth[tail++] = 0;
    seen[m][k + RING_MAX] = 1;
    while (head < tail && fresh < 60) {
        int at = queue[head], d = depth[head], am = at / DP_RINGS, ak = at % DP_RINGS - RING_MAX;
        head++;
        if (dp_node[am][ak + RING_MAX] < 0) {
            fresh++;
            if (d < *nearest) *nearest = d;
        }
        for (int h = 0; h < 4; h++) {
            if (!dp_open(p, am, ak, h)) continue;
            int nm = dp_mod(am + (int)head_e[h], MERIDIANS), nk = ak + (int)head_n[h];
            if (seen[nm][nk + RING_MAX]) continue;
            seen[nm][nk + RING_MAX] = 1;
            queue[tail] = (short)(nm * DP_RINGS + nk + RING_MAX);
            depth[tail++] = (unsigned char)(d + 1);
        }
    }
    return fresh;
}

static void dp_place(dp_bike_t *b) {
    if (b->heading & 1) {
        b->phi = ring_phi(b->k);
        b->lam = ((float)b->m + head_e[b->heading] * b->t) * LAM_STEP;
    } else {
        b->lam = (float)b->m * LAM_STEP;
        b->phi = ring_phi(b->k) + head_n[b->heading] * b->t * RING_STEP;
    }
}

/* which way at the crossing bike p has just reached */
static int dp_choose(int p) {
    dp_bike_t *b = &dp_bike[p];
    if (!b->cpu && !dp_autopilot) {
        if (b->want && dp_valid(b->k, dp_turn(b->heading, b->want))) return dp_turn(b->heading, b->want);
        if (dp_valid(b->k, b->heading)) return b->heading;
        /* the city's last ring street, and no turn asked for: the turn that is open, else right */
        int right = dp_turn(b->heading, 1), left = dp_turn(b->heading, -1);
        return !dp_open(p, b->m, b->k, right) && dp_open(p, b->m, b->k, left) ? left : right;
    }
    float best = -1e9f;
    int pick = -1;
    for (int i = 0; i < 3; i++) {
        int h = i == 0 ? b->heading : dp_turn(b->heading, i == 1 ? 1 : -1);
        if (!dp_valid(b->k, h)) continue;
        float score = -1000.0f - (float)i;                      /* nowhere to go: straight into it */
        if (dp_open(p, b->m, b->k, h)) {
            int m2 = dp_mod(b->m + (int)head_e[h], MERIDIANS), k2 = b->k + (int)head_n[h], nearest;
            int fresh = dp_reach(p, m2, k2, &nearest);
            b->seed = h32(b->seed + 0x9e3779b9u);
            score = fresh ? (float)fresh - 1.5f * (float)nearest : -40.0f;     /* fresh ground first; its own trail when there is none */
            score += (i == 0 ? 2.5f : 0.0f) + 6.0f * hf(b->seed);
            for (int q = 0; q < dp_players; q++) {              /* another bike is on its way to that crossing */
                const dp_bike_t *o = &dp_bike[q];
                if (q == p || !o->alive) continue;
                if (dp_mod(o->m + (int)head_e[o->heading], MERIDIANS) == m2 && o->k + (int)head_n[o->heading] == k2) score -= 14.0f;
            }
        }
        if (score > best) best = score, pick = h;
    }
    return pick < 0 ? dp_turn(b->heading, 1) : pick;
}

static void dp_crash(int p, int by) {
    dp_bike_t *b = &dp_bike[p];
    b->alive = 0;
    b->dead_for = 0;
    dp_place(b);
    /* 0.40: clear the dead player's trail — their walls of light vanish with them */
    for (int m = 0; m < MERIDIANS; m++) {
        for (int r = 0; r < DP_RINGS; r++) {
            for (int s = 0; s < 2; s++) {
                if (dp_ring[m][r].own[s] == (signed char)p) { dp_ring[m][r].own[s] = -1; dp_ring[m][r].ext[s] = 0; }
            }
            if (r < DP_RINGS - 1) {
                for (int s = 0; s < 2; s++) {
                    if (dp_mer[m][r].own[s] == (signed char)p) { dp_mer[m][r].own[s] = -1; dp_mer[m][r].ext[s] = 0; }
                }
            }
            if (dp_node[m][r] == (signed char)p) dp_node[m][r] = -1;
        }
    }
    {                                                           /* near the player's bike, or the player's own: the camera shakes */
        v3 apart = vsub(dir_at(b->lam, b->phi), dir_at(dp_bike[0].lam, dp_bike[0].phi));
        float far = PLANET_R * sqrtf(vdot(apart, apart));
        if (far < 180.0f) dp_shake = p == 0 ? 1.0f : 0.25f + 0.5f * (1.0f - far / 180.0f);
    }
    if (p == 0 && dp_state == DP_PLAY) {
        dp_result = DP_CRASHED;
        dp_by = by;
        dp_state = DP_OVER;
        dp_t = 0;
    }
}

static void dp_move(int p, float distance) {
    dp_bike_t *b = &dp_bike[p];
    for (int guard = 0; guard < 6 && b->alive && distance > 0; guard++) {
        int side;
        dp_edge_t *e = dp_edge(b->m, b->k, b->heading, &side);
        float length = block_length(b->heading, b->k), to = b->t + distance / length;
        int mine = e->own[side], theirs = e->own[1 - side];
        float wall = 2.0f;
        if (mine >= 0 && mine != p) wall = 0.0f;                                /* another bike's trail from this side */
        else if (mine == p && e->ext[side] > b->t + 0.01f) wall = 0.0f;         /* 0.40: own OLD trail (from a previous visit, ahead of us) */
        else if (theirs >= 0 && theirs != p) wall = 1.0f - e->ext[1 - side];    /* another bike's trail from the other end */
        else if (theirs == p) wall = 1.0f - e->ext[1 - side];                   /* 0.40: own trail from the other end kills too */
        if (to >= wall) {
            if (wall > b->t) b->t = wall;
            if (mine < 0 || mine == p) {
                e->own[side] = (signed char)p;
                if (e->ext[side] < b->t) e->ext[side] = b->t;
            }
            dp_crash(p, wall == 0.0f ? mine : theirs);
            return;
        }
        e->own[side] = (signed char)p;
        if (to < 1.0f) {
            b->t = to;
            if (e->ext[side] < to) e->ext[side] = to;
            dp_place(b);
            return;
        }
        distance -= (1.0f - b->t) * length;
        e->ext[side] = 1.0f;
        int m2 = dp_mod(b->m + (int)head_e[b->heading], MERIDIANS), k2 = b->k + (int)head_n[b->heading];
        signed char *node = &dp_node[m2][k2 + RING_MAX];
        if (*node >= 0 && *node != p) {                         /* another bike took this crossing */
            b->t = 1.0f;
            dp_crash(p, *node);
            return;
        }
        if (*node < 0) {
            *node = (signed char)p;
            b->ground++;
        }
        b->m = m2, b->k = k2, b->t = 0;
        b->heading = dp_choose(p);
        b->want = 0;
        dp_place(b);
    }
}

static void dp_setup_colours(void) {
    /* put the player's chosen color at index 0, fill the rest in order */
    int pick = dp_my_colour % DP_MAX;
    for (int i = 0; i < 3; i++) dp_colour[0][i] = dp_base_colour[pick][i];
    dp_colour_name[0] = dp_base_colour_name[pick];
    int at = 1;
    for (int c = 0; c < DP_MAX && at < DP_MAX; c++) {
        if (c == pick) continue;
        for (int i = 0; i < 3; i++) dp_colour[at][i] = dp_base_colour[c][i];
        dp_colour_name[at] = dp_base_colour_name[c];
        at++;
    }
}

static void dp_begin(void) {
    dp_setup_colours();
    for (int m = 0; m < MERIDIANS; m++) {
        for (int k = 0; k < DP_RINGS; k++) {
            dp_node[m][k] = -1;
            dp_ring[m][k].own[0] = dp_ring[m][k].own[1] = -1;
            dp_ring[m][k].ext[0] = dp_ring[m][k].ext[1] = 0;
        }
        for (int k = 0; k < DP_RINGS - 1; k++) {
            dp_mer[m][k].own[0] = dp_mer[m][k].own[1] = -1;
            dp_mer[m][k].ext[0] = dp_mer[m][k].ext[1] = 0;
        }
    }
    if (!dp_mv_n) dp_mesh_make();
    dp_mem_take();                      /* without it: the bikes are marks, not models; nothing worse */
    dp_players = 1 + (dp_cpus < 1 ? 1 : dp_cpus > DP_MAX - 1 ? DP_MAX - 1 : dp_cpus);
    dp_rounds++;
    int turn = (int)(h32(dp_rounds * 2654435761u + (uint32_t)(v_time * 1000.0)) % (uint32_t)MERIDIANS);
    for (int p = 0; p < dp_players; p++) {
        dp_bike_t *b = &dp_bike[p];
        memset(b, 0, sizeof(*b));
        b->alive = 1;
        b->cpu = p > 0;
        b->m = dp_mod(turn + p * MERIDIANS / dp_players, MERIDIANS);    /* spread round the planet, no two on one ring street near each other */
        b->k = (p * 3 + 3) % 7 - 3;
        b->heading = 1;
        b->seed = h32((uint32_t)p * 7919u + dp_rounds * 104729u + 17u);
        b->cruise = b->cpu ? 44.0f + 30.0f * hf(b->seed + 1) : DP_SPEED_START;
        b->speed = b->cruise;
        b->ground = 1;
        b->yaw = 1.5707963f;
        dp_node[b->m][b->k + RING_MAX] = (signed char)p;
        dp_place(b);
    }
    dp_result = DP_NONE;
    dp_by = -1;
    dp_lock = dp_check = 0;
    dp_yaw = 1.5707963f;
    dp_look = DP_LOOK_REST, dp_ox = dp_oy = 0;
    dp_state = DP_COUNT;
    dp_t = 0;
}

static void dp_leave(void) {
    dp_state = DP_OFF;
    dp_t = 0;
    dp_mem_give();
    z_phase = 0, z_t = 3.0f;            /* the receiver's picture again: from orbit, down into the streets */
}

/* once a frame, from viz_advance */
static int dp_colours_init;
static void dp_advance(float dt) {
    if (!dp_colours_init) { dp_setup_colours(); dp_colours_init = 1; }
    viz_pad_t pad;
    memset(&pad, 0, sizeof(pad));
    if (dp_pad_fresh) pad = dp_pad;
    dp_pad_fresh = 0;
    dp_pad_live = pad.present;
    if (!pad.present) memset(&pad, 0, sizeof(pad));
    uint32_t pressed = pad.buttons & ~dp_was;
    dp_was = pad.buttons;
    int flick = pad.lx > 0.6f ? 1 : pad.lx < -0.6f ? -1 : 0, flicked = flick != dp_flick ? flick : 0;
    dp_flick = flick;
    dp_absent = pad.present ? 0 : dp_absent + dt;
    int touched = pad.buttons || fabsf(pad.lx) > 0.3f || fabsf(pad.ly) > 0.3f || fabsf(pad.rx) > 0.3f || fabsf(pad.ry) > 0.3f ||
                  pad.l2 > 0.2f || pad.r2 > 0.2f;
    dp_idle = touched ? 0 : dp_idle + dt;
    dp_t += dt;
    if (dp_state == DP_OFF) {
        if (pressed & VIZ_PAD_CROSS) dp_state = DP_MENU, dp_t = 0, dp_idle = 0;
        return;
    }
    /* nobody there: the picture is the receiver's again (and nothing stands still on the screen) */
    if (dp_absent > 4.0f || dp_idle > (dp_state == DP_PLAY ? 120.0f : 45.0f) || (pressed & VIZ_PAD_OPTIONS)) {
        dp_leave();
        return;
    }
    if (dp_state == DP_MENU) {
        int step = (pressed & VIZ_PAD_RIGHT) || flicked > 0 ? 1 : (pressed & VIZ_PAD_LEFT) || flicked < 0 ? -1 : 0;
        dp_cpus += step;
        dp_cpus = dp_cpus < 1 ? 1 : dp_cpus > DP_MAX - 1 ? DP_MAX - 1 : dp_cpus;
        /* 0.40: UP/DOWN cycles player color */
        if (pressed & VIZ_PAD_UP) { dp_my_colour = (dp_my_colour + 1) % DP_MAX; }
        if (pressed & VIZ_PAD_DOWN) { dp_my_colour = (dp_my_colour + DP_MAX - 1) % DP_MAX; }
        if (pressed & VIZ_PAD_CIRCLE) dp_leave();
        else if (pressed & VIZ_PAD_CROSS) dp_begin();
        return;
    }
    /* the camera: closer and farther, and the planet turned under it */
    dp_zoom = clampf(dp_zoom + (pad.r2 - pad.l2) * 0.55f * dt, 0.0f, 1.0f);
    {
        float z = smooth(dp_zoom_now), rx = fabsf(pad.rx) > 0.18f ? pad.rx : 0, ry = fabsf(pad.ry) > 0.18f ? pad.ry : 0;
        dp_look -= rx * 2.4f * dt * (1.0f - z);
        if (rx == 0 && dp_state == DP_OVER) dp_look += 0.22f * dt;                 /* the round is over: slowly round the place */
        else if (rx == 0) dp_look += (DP_LOOK_REST - dp_look) * (dt * 2.5f > 1 ? 1 : dt * 2.5f);        /* near the street the view comes back behind the bike */
        dp_ox -= rx * 1.7f * dt * z;
        dp_oy += ry * 1.7f * dt * z;
        float far = sqrtf(dp_ox * dp_ox + dp_oy * dp_oy);
        if (far > 3.0f) dp_ox *= 3.0f / far, dp_oy *= 3.0f / far;
        if (pressed & VIZ_PAD_R3) dp_look = DP_LOOK_REST, dp_ox = dp_oy = 0;
    }
    if (dp_state == DP_COUNT) {
        if (dp_t >= 3.0f) dp_state = DP_PLAY, dp_t = 0;
        return;
    }
    if (dp_state == DP_OVER) {
        if (pressed & VIZ_PAD_CROSS) {
            dp_begin();
            return;
        }
        if (pressed & VIZ_PAD_CIRCLE) {
            dp_leave();
            return;
        }
    }
    /* the player's bike */
    dp_bike_t *me = &dp_bike[0];
    if (dp_state == DP_PLAY && me->alive) {
        if ((pad.buttons & VIZ_PAD_LEFT) || (pad.lx < -0.55f && fabsf(pad.lx) > fabsf(pad.ly))) me->want = -1;
        else if ((pad.buttons & VIZ_PAD_RIGHT) || (pad.lx > 0.55f && fabsf(pad.lx) > fabsf(pad.ly))) me->want = 1;
        else if ((pad.buttons & VIZ_PAD_UP) || pad.ly < -0.55f) me->want = 0;
        if (pad.buttons & VIZ_PAD_CROSS) me->speed += 70.0f * dt;
        if (pad.buttons & VIZ_PAD_CIRCLE) me->speed -= 90.0f * dt;
        me->speed = clampf(me->speed, DP_SPEED_MIN, DP_SPEED_MAX);
    }
    if (dp_state == DP_OVER && dp_result == DP_CRASHED && dp_t < 1.8f) dt *= 0.35f;       /* the player's end, slowly */
    for (int p = 0; p < dp_players; p++) {
        dp_bike_t *b = &dp_bike[p];
        if (!b->alive) {
            b->dead_for += dt;
            continue;
        }
        if (b->cpu) b->speed = b->cruise * (1.0f + 0.12f * sinf((float)v_time * 0.7f + (float)p));
        dp_move(p, b->speed * dt);
        float turn = (float)b->heading * 1.5707963f - b->yaw;
        while (turn > 3.1415927f) turn -= 6.2831853f;
        while (turn < -3.1415927f) turn += 6.2831853f;
        b->yaw += turn * (dt * 15.0f > 1 ? 1 : dt * 15.0f);
        b->lean += (clampf(turn * 0.9f, -0.62f, 0.62f) - b->lean) * (dt * 14.0f > 1 ? 1 : dt * 14.0f);
        b->spin = fmodf(b->spin + b->speed * dt / (DP_WHEEL_R * DP_BIKE), 6.2831853f);
    }
    if (dp_state != DP_PLAY) return;
    int cpus = 0;
    for (int p = 1; p < dp_players; p++) cpus += dp_bike[p].alive;
    if (!cpus) {
        dp_result = DP_WON;
        dp_state = DP_OVER;
        dp_t = 0;
        return;
    }
    /* grid lock: no CPU bike can get to fresh ground any more */
    if ((dp_check += dt) >= 0.5f) {
        dp_check = 0;
        int can = 0;
        for (int p = 1; p < dp_players && !can; p++) {
            const dp_bike_t *b = &dp_bike[p];
            int nearest;
            if (b->alive && dp_open(p, b->m, b->k, b->heading))
                can = dp_reach(p, b->m + (int)head_e[b->heading], b->k + (int)head_n[b->heading], &nearest) > 0;
        }
        dp_lock = can ? 0 : dp_lock + 0.5f;
        if (dp_lock >= DP_LOCK_S) {
            int most = -1;
            for (int p = 1; p < dp_players; p++)
                if (dp_bike[p].alive && (most < 0 || dp_bike[p].ground > dp_bike[most].ground)) most = p;
            dp_result = me->ground >= dp_bike[most].ground ? DP_WON_GROUND : DP_LOST_GROUND;
            dp_by = most;
            dp_state = DP_OVER;
            dp_t = 0;
        }
    }

    /* 0.40: update tower coloring from bike positions (as direction vectors for dot product) */
    if (dp_state >= DP_COUNT) {
        int n = 0;
        for (int p = 0; p < dp_players && n < DP_TOWER_MAX; p++) {
            if (dp_state == DP_PLAY && !dp_bike[p].alive) continue;
            /* convert lam/phi to unit direction vector (same as the planet's surface normals) */
            float cl = cosf(dp_bike[p].lam), sl = sinf(dp_bike[p].lam);
            float cp = cosf(dp_bike[p].phi), sp = sinf(dp_bike[p].phi);
            dp_tower_bike[n].nx = cl * cp;
            dp_tower_bike[n].ny = sp;
            dp_tower_bike[n].nz = sl * cp;
            dp_tower_bike[n].col[0] = dp_colour[p][0];
            dp_tower_bike[n].col[1] = dp_colour[p][1];
            dp_tower_bike[n].col[2] = dp_colour[p][2];
            n++;
        }
        dp_tower_players = n;
    } else {
        dp_tower_players = 0;
    }
}

/* after viz_advance has set the receiver's camera: while a round is on, the camera is the game's */
static void dp_camera(float dt) {
    if (dp_state < DP_COUNT) return;
    const dp_bike_t *b = &dp_bike[0];
    float turn = (float)b->heading * 1.5707963f - dp_yaw;
    while (turn > 3.1415927f) turn -= 6.2831853f;
    while (turn < -3.1415927f) turn += 6.2831853f;
    dp_yaw += turn * (dt * 6.0f > 1 ? 1 : dt * 6.0f);
    dp_zoom_now += (dp_zoom - dp_zoom_now) * (dt * 5.0f > 1 ? 1 : dt * 5.0f);
    float z = smooth(dp_zoom_now), yaw = dp_yaw + dp_look;
    float alt = DP_CAM_LOW * powf(DP_CAM_HIGH / DP_CAM_LOW, dp_zoom_now);
    v3 n = dir_at(b->lam, b->phi);
    v3 ahead = vadd(vmul(north_at(b->lam, b->phi), cosf(yaw)), vmul(east_at(b->lam), sinf(yaw)));
    v3 right = vcross(ahead, n);
    /* over a place behind the bike (less far behind the higher it is), moved by how the planet was turned */
    float rush = clampf((b->speed - DP_SPEED_START) / (DP_SPEED_MAX - DP_SPEED_START), 0, 1);    /* faster: the camera falls back a little */
    float ox = dp_ox * z, oy = dp_oy * z - alt * (2.0f + 0.6f * rush) * (1.0f - z) / PLANET_R;
    v3 off = vadd(vmul(right, ox), vmul(ahead, oy));
    float angle = sqrtf(vdot(off, off));
    v3 sub = n, on = ahead;                                     /* below the camera, and the bike's heading carried there */
    if (angle > 1e-5f) {
        v3 way = vmul(off, 1.0f / angle), axis = vcross(n, way);
        sub = vnorm(vadd(vmul(n, cosf(angle)), vmul(way, sinf(angle))));
        on = vnorm(vadd(vadd(vmul(ahead, cosf(angle)), vmul(vcross(axis, ahead), sinf(angle))), vmul(axis, vdot(axis, ahead) * (1.0f - cosf(angle)))));
    }
    /* looking at the bike from near; from high up, straight down */
    v3 at_bike = vnorm(vadd(n, vmul(ahead, 14.0f * (1.0f - z) / PLANET_R)));
    v3 look = vnorm(vadd(vmul(at_bike, 1.0f - z * z), vmul(sub, z * z)));
    v3 cam = vmul(sub, PLANET_R + alt);
    v3 fwd = vnorm(vsub(vmul(look, PLANET_R + 3.0f * (1.0f - z)), cam));
    float sinp = -vdot(fwd, sub), cosp = sqrtf(1.0f - sinp * sinp > 0 ? 1.0f - sinp * sinp : 0);
    v3 level = vadd(fwd, vmul(sub, sinp));
    float size = sqrtf(vdot(level, level));
    level = size > 1e-4f ? vmul(level, 1.0f / size) : on;
    v3 mixed = vadd(vmul(level, 1.0f - z * z), vmul(on, z * z));
    if (vdot(mixed, mixed) > 1e-4f) level = vnorm(mixed);
    v3 up = vadd(vmul(sub, cosp), vmul(level, sinp));
    up = vsub(up, vmul(fwd, vdot(up, fwd)));
    if (vdot(up, up) < 1e-6f) up = on;
    v_sub = sub;
    v_alt = alt;
    v_cam = cam;
    v_fwd = fwd;
    v_up = vnorm(up);
    v_right = vcross(v_fwd, v_up);
    {                                                           /* it leans with the bike, and shakes when a bike ends near it */
        float roll = 0.28f * b->lean * (1.0f - z);
        v_up = vnorm(vsub(vmul(v_up, cosf(roll)), vmul(v_right, sinf(roll))));
        v_right = vcross(v_fwd, v_up);
        dp_shake *= expf(-3.5f * dt);
        float much = dp_shake * (1.6f + alt * 0.035f) + rush * rush * 0.10f;
        v_cam = vadd(v_cam, vadd(vmul(v_right, much * sinf((float)v_time * 61.0f)), vmul(v_up, much * sinf((float)v_time * 73.0f + 1.3f))));
    }
    for (int i = 0; i < 256; i++) {                             /* this frame's light: up a trail's wall, along its pulses, and the corners' shade */
        float v = (float)i / 255.0f, wave = 0.5f + 0.5f * sinf(v * 31.4f + (float)v_time * 2.0f), beat = 0.5f + 0.5f * sinf(v * 6.2831853f);
        wave *= wave * wave, beat *= beat * beat, beat *= beat * beat;
        dp_wall_lut[i] = 0.04f + 0.85f * expf(-(1.0f - v) * 18.0f) + 0.20f * expf(-v * 10.0f) + 0.05f * wave * wave;
        dp_pulse_lut[i] = beat;
        float r = sqrtf((float)i / 190.0f), dark = clampf((r - 0.62f) / 0.60f, 0, 1);
        dp_vig[i] = (unsigned short)(256.0f * (1.0f - 0.50f * dark * dark * (3 - 2 * dark)));
    }
    dp_prepare();
    v_fog_near = v_alt * 0.9f;
    v_fog_range = ZFAR + 0.6f * v_alt;
    k_lam = atan2f(sub.z, sub.x);
    k_phi = asinf(clampf(sub.y, -1, 1));
    k_yaw = yaw;
    k_zoom = z;
}

/* ---- drawing ----
 * The receiver's picture is lines and flat see-through faces. The game draws over it with three
 * things of its own, all for columns [xa, xb) like everything else here:
 *   dp_tri    a lit, solid triangle with a depth test (the bikes: a model of some 870 triangles)
 *   dp_fill   a face whose light is worked out for every pixel (a trail's wall of light, its
 *             mirror image in the street, the light it and the bikes throw on the ground)
 *   dp_sprite a glow on the screen (a bike's end)
 * dp_z holds 1/distance of what the game has drawn at each pixel, so a bike hides the trail behind
 * it and not the one in front. It is taken when a round begins and given back when the game is left. */
typedef struct {
    float sx, sy, iw, r, g, b;
} dp_vtx;
enum { DP_M_WALL, DP_M_REFL, DP_M_SPILL, DP_M_POOL, DP_M_BEAM, DP_M_RING };
typedef struct {
    int kind;
    float col[3], gain;
    float a, b, phase;                  /* DP_M_WALL: where the bike is along it, the flicker's count, the pulses' place; DP_M_RING: its radius, its width */
    int cells;
} dp_mat;

static const float dp_white[3] = {255, 255, 255};

static void dp_tri(uint32_t *fb, int xa, int xb, const dp_vtx *a, const dp_vtx *b, const dp_vtx *c, int add) {
    float area = (b->sx - a->sx) * (c->sy - a->sy) - (b->sy - a->sy) * (c->sx - a->sx);
    if (area > -1e-6f && area < 1e-6f) return;
    float lo_x = a->sx < b->sx ? (a->sx < c->sx ? a->sx : c->sx) : (b->sx < c->sx ? b->sx : c->sx);
    float hi_x = a->sx > b->sx ? (a->sx > c->sx ? a->sx : c->sx) : (b->sx > c->sx ? b->sx : c->sx);
    float lo_y = a->sy < b->sy ? (a->sy < c->sy ? a->sy : c->sy) : (b->sy < c->sy ? b->sy : c->sy);
    float hi_y = a->sy > b->sy ? (a->sy > c->sy ? a->sy : c->sy) : (b->sy > c->sy ? b->sy : c->sy);
    if (hi_x < (float)xa || lo_x >= (float)xb || hi_y < 0 || lo_y >= (float)VIZ_H) return;
    int x0 = lo_x < (float)xa ? xa : (int)lo_x, x1 = hi_x >= (float)(xb - 1) ? xb - 1 : (int)hi_x;
    int y0 = lo_y < 0 ? 0 : (int)lo_y, y1 = hi_y >= (float)(VIZ_H - 1) ? VIZ_H - 1 : (int)hi_y;
    float inv = 1.0f / area, d0 = (b->sy - c->sy) * inv, d1 = (c->sy - a->sy) * inv;
    for (int y = y0; y <= y1; y++) {
        float px = (float)x0 + 0.5f, py = (float)y + 0.5f;
        float w0 = ((b->sx - px) * (c->sy - py) - (b->sy - py) * (c->sx - px)) * inv;
        float w1 = ((c->sx - px) * (a->sy - py) - (c->sy - py) * (a->sx - px)) * inv;
        uint32_t *p = fb + (size_t)y * VIZ_W + x0;
        float *z = dp_z ? dp_z + (size_t)y * VIZ_W + x0 : 0;
        for (int x = x0; x <= x1; x++, p++, w0 += d0, w1 += d1) {
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            float iw = w0 * a->iw + w1 * b->iw + w2 * c->iw;
            if (z && iw <= z[x - x0]) continue;
            int r = (int)(w0 * a->r + w1 * b->r + w2 * c->r), g = (int)(w0 * a->g + w1 * b->g + w2 * c->g),
                bl = (int)(w0 * a->b + w1 * b->b + w2 * c->b);
            if (add) {
                add_px(p, r, g, bl);
                continue;
            }
            if (z) z[x - x0] = iw;
            *p = 0xff000000u | ((uint32_t)(bl > 255 ? 255 : bl < 0 ? 0 : bl) << 16) | ((uint32_t)(g > 255 ? 255 : g < 0 ? 0 : g) << 8) |
                 (uint32_t)(r > 255 ? 255 : r < 0 ? 0 : r);
        }
    }
}

/* how bright a face of light is at (u, v) */
static inline float dp_light(const dp_mat *m, float u, float v) {
    switch (m->kind) {
    case DP_M_WALL: {                   /* u: units along the trail, v: 0 at the street, 1 at its top */
        int vi = (int)(v * 255.0f);
        float turn = u * 0.045f - m->phase;
        turn -= floorf(turn);
        float light = dp_wall_lut[vi < 0 ? 0 : vi > 255 ? 255 : vi] * (1.0f + 0.7f * dp_pulse_lut[(int)(turn * 255.0f) & 255]);
        float near = fabsf(u - m->a);
        if (near < 26.0f) {             /* new behind its bike: hotter */
            near = 1.0f - near / 26.0f;
            light *= 1.0f + 1.3f * near * near;
        }
        if (m->cells && (h32((uint32_t)(int)(u * 0.8f) * 7919u + (uint32_t)(int)(v * 5.0f) * 104729u + (uint32_t)m->b) & 255u) > 236u) light += 0.11f;
        return light * m->gain;
    }
    case DP_M_REFL: return m->gain * v * v;                     /* v: 1 at the street, 0 deep in it */
    case DP_M_SPILL: {                  /* v: 0 at the wall's foot, 1 where its light ends */
        float t = 1.0f - v;
        return m->gain * t * t * t;
    }
    case DP_M_POOL: {                   /* round: u, v from -1 to 1 */
        float t = 1.0f - u * u - v * v;
        return t > 0 ? m->gain * t * t : 0;
    }
    case DP_M_BEAM: {                   /* a lamp's light on the street: u 0..1 away from it, v -1..1 across */
        if (u <= 0 || u >= 1) return 0;
        float across = v / (0.20f + 0.80f * u), t = 1.0f - across * across, far = 1.0f - u;
        return t > 0 ? m->gain * t * t * far * (0.35f + 0.65f * far) : 0;
    }
    default: {                          /* a ring going outwards */
        float r = sqrtf(u * u + v * v), d = (r - m->a) / m->b;
        return d * d < 9.0f && r < 1.0f ? m->gain * expf(-d * d) : 0;
    }
    }
}

/* A flat polygon of the world (its corners in order, with their u and v), its light added to the picture. */
static void dp_fill(uint32_t *fb, int xa, int xb, const cv_t *corner, int n, const dp_mat *m) {
    cv_t cut[8];
    sv_t s[8];
    n = clip_near(corner, n, cut);
    if (n < 3) return;
    float top = 1e9f, bottom = -1e9f, left = 1e9f, right = -1e9f;
    for (int i = 0; i < n; i++) {
        float iw = 1.0f / cut[i].z;
        s[i].sx = CX + FOCAL * cut[i].x * iw;
        s[i].sy = CY - FOCAL * cut[i].y * iw;
        s[i].iw = iw;
        s[i].uw = cut[i].u * iw;
        s[i].vw = cut[i].v * iw;
        if (s[i].sy < top) top = s[i].sy;
        if (s[i].sy > bottom) bottom = s[i].sy;
        if (s[i].sx < left) left = s[i].sx;
        if (s[i].sx > right) right = s[i].sx;
    }
    if (right < (float)xa || left >= (float)xb || bottom < 0 || top >= VIZ_H) return;
    int ya = top < 0.5f ? 0 : (int)ceilf(top - 0.5f), yb = bottom > (float)VIZ_H ? VIZ_H : (int)ceilf(bottom - 0.5f);
    for (int y = ya; y < yb; y++) {
        float yc = (float)y + 0.5f;
        sv_t l = {1e9f, 0, 0, 0, 0}, r = {-1e9f, 0, 0, 0, 0};
        for (int i = 0; i < n; i++) {
            const sv_t *a = &s[i], *b = &s[(i + 1) % n];
            if ((a->sy <= yc) == (b->sy <= yc)) continue;
            float t = (yc - a->sy) / (b->sy - a->sy);
            sv_t c = {a->sx + (b->sx - a->sx) * t, yc, a->iw + (b->iw - a->iw) * t, a->uw + (b->uw - a->uw) * t, a->vw + (b->vw - a->vw) * t};
            if (c.sx < l.sx) l = c;
            if (c.sx > r.sx) r = c;
        }
        if (l.sx > r.sx) continue;
        int x0 = l.sx < (float)xa + 0.5f ? xa : (int)ceilf(l.sx - 0.5f), x1 = r.sx > (float)xb ? xb : (int)ceilf(r.sx - 0.5f);
        if (x0 >= x1) continue;
        float width = r.sx - l.sx, inv = width > 1e-3f ? 1.0f / width : 0.0f;
        float diw = (r.iw - l.iw) * inv, duw = (r.uw - l.uw) * inv, dvw = (r.vw - l.vw) * inv, at = (float)x0 + 0.5f - l.sx;
        float iw = l.iw + diw * at, uw = l.uw + duw * at, vw = l.vw + dvw * at;
        uint32_t *p = fb + (size_t)y * VIZ_W + x0;
        const float *z = dp_z ? dp_z + (size_t)y * VIZ_W + x0 : 0;
        for (int count = x1 - x0; count > 0;) {                 /* the division perspective needs: once for every 8 pixels */
            int run = count < 8 ? count : 8;
            float step = 1.0f / (float)run, z0 = 1.0f / iw, iw1 = iw + diw * (float)run, z1 = 1.0f / iw1;
            float u = uw * z0, v = vw * z0, du = ((uw + duw * (float)run) * z1 - u) * step, dv = ((vw + dvw * (float)run) * z1 - v) * step;
            float wi = iw;
            for (int i = 0; i < run; i++, p++, u += du, v += dv, wi += diw) {
                if (z && wi <= z[i]) continue;
                float light = dp_light(m, u, v);
                if (light < 0.004f) continue;
                float hot = light > 1.0f ? (light - 1.0f) * 120.0f : 0.0f;         /* past full: towards white */
                add_px(p, (int)(m->col[0] * light + hot), (int)(m->col[1] * light + hot), (int)(m->col[2] * light + hot));
            }
            if (z) z += run;
            iw = iw1, uw += duw * (float)run, vw += dvw * (float)run, count -= run;
        }
    }
}

/* a round glow on the screen, and a streak of light through it */
static void dp_sprite(uint32_t *fb, int xa, int xb, float sx, float sy, float radius, const float *col, float gain, float streak) {
    if (radius < 1.0f) return;
    int x0 = (int)(sx - radius), x1 = (int)(sx + radius) + 1, y0 = (int)(sy - radius), y1 = (int)(sy + radius) + 1;
    float inv = 1.0f / (radius * radius);
    for (int y = y0 < 0 ? 0 : y0; y < (y1 > VIZ_H ? VIZ_H : y1); y++)
        for (int x = x0 < xa ? xa : x0; x < (x1 > xb ? xb : x1); x++) {
            float dx = (float)x - sx, dy = (float)y - sy, t = 1.0f - (dx * dx + dy * dy) * inv;
            if (t <= 0) continue;
            t = gain * t * t * t;
            add_px(fb + (size_t)y * VIZ_W + x, (int)(col[0] * t + 90.0f * t * t), (int)(col[1] * t + 90.0f * t * t), (int)(col[2] * t + 90.0f * t * t));
        }
    if (streak <= 0) return;
    float reach = radius * 3.2f, tall = radius * 0.05f + 2.0f;
    for (int y = (int)(sy - tall * 2); y <= (int)(sy + tall * 2); y++) {
        if (y < 0 || y >= VIZ_H) continue;
        float dy = ((float)y - sy) / tall, across = expf(-dy * dy);
        for (int x = (int)(sx - reach) < xa ? xa : (int)(sx - reach); x < ((int)(sx + reach) > xb ? xb : (int)(sx + reach)); x++) {
            float t = 1.0f - fabsf((float)x - sx) / reach;
            t = streak * gain * t * t * across;
            add_px(fb + (size_t)y * VIZ_W + x, (int)(col[0] * t), (int)(col[1] * t), (int)(col[2] * t));
        }
    }
}

/* ---- the bike: a model, made once ----
 * x ahead, y up, z to its right, in the model's own units (DP_BIKE of the world's each). A long
 * shell, lofted over two broad wheels that stand a little out of it; a strip of light down each
 * side, a lamp at each end, glass over its middle, and in each wheel a ring and spokes of light. */
#define DP_MV 840
#define DP_MT 1500
typedef struct {
    v3 p, n;
    float e, lamp, gloss;               /* light of its own in the bike's colour; white light; how like glass */
    signed char wheel;                  /* -1: the rear wheel, 1: the front, 0: the shell */
} dp_mvert;
static dp_mvert dp_mv[DP_MV];
static unsigned short dp_mt[DP_MT][3];
static int dp_mt_n;

static float dp_curve(const float (*keys)[2], int n, float s) {
    for (int i = 0; i + 1 < n; i++)
        if (s <= keys[i + 1][0]) {
            float t = (s - keys[i][0]) / (keys[i + 1][0] - keys[i][0]);
            t = t < 0 ? 0 : t * t * (3 - 2 * t);
            return keys[i][1] + (keys[i + 1][1] - keys[i][1]) * t;
        }
    return keys[n - 1][1];
}

static int dp_mesh_vert(float x, float y, float z, v3 n, float e, float lamp, float gloss, int wheel) {
    dp_mvert *v = &dp_mv[dp_mv_n];
    v->p = vec(x, y, z), v->n = n, v->e = e, v->lamp = lamp, v->gloss = gloss, v->wheel = (signed char)wheel;
    return dp_mv_n++;
}
static void dp_mesh_tri(int a, int b, int c) {
    dp_mt[dp_mt_n][0] = (unsigned short)a, dp_mt[dp_mt_n][1] = (unsigned short)b, dp_mt[dp_mt_n][2] = (unsigned short)c;
    dp_mt_n++;
}

static void dp_mesh_make(void) {
    static const float tops[7][2] = {{0, 2.7f}, {0.12f, 3.55f}, {0.30f, 3.85f}, {0.45f, 4.05f}, {0.62f, 3.70f}, {0.82f, 3.05f}, {1, 2.35f}};
    static const float bottoms[7][2] = {{0, 2.25f}, {0.15f, 1.55f}, {0.30f, 0.75f}, {0.50f, 0.55f}, {0.70f, 0.75f}, {0.85f, 1.50f}, {1, 1.95f}};
    static const float widths[5][2] = {{0, 0.40f}, {0.15f, 0.85f}, {0.45f, 1.05f}, {0.72f, 0.88f}, {1, 0.34f}};
    /* round the shell: close together at its two sides, so the strip of light there is narrow */
    static const float round[16] = {0, 0.20f, 0.62f, 1.07f, 1.5708f, 2.07f, 2.52f, 2.94f, 3.1416f, 3.34f, 3.76f, 4.21f, 4.7124f, 5.21f, 5.66f, 6.08f};
    enum { STATIONS = 13, ROUND = 16, SPOKES = 20 };
    dp_mv_n = dp_mt_n = 0;
    /* the shell */
    for (int i = 0; i < STATIONS; i++) {
        float s = (float)i / (float)(STATIONS - 1), x = -3.7f + 7.7f * s;
        float top = dp_curve(tops, 7, s), bottom = dp_curve(bottoms, 7, s), w = dp_curve(widths, 5, s), mid = (top + bottom) * 0.5f, tall = (top - bottom) * 0.5f;
        for (int j = 0; j < ROUND; j++) {
            float c = cosf(round[j]), sn = sinf(round[j]);
            float z = w * (c < 0 ? -1.0f : 1.0f) * powf(fabsf(c), 0.75f), y = mid + tall * (sn < 0 ? -1.0f : 1.0f) * powf(fabsf(sn), 0.75f);
            int strip = (j == 0 || j == ROUND / 2) && i >= 1 && i <= STATIONS - 2, glass = j >= 3 && j <= 5 && s > 0.27f && s < 0.66f;
            dp_mesh_vert(x, y, z, vec(0, 0, 0), strip ? 1.0f : i == 0 ? 0.35f : 0.0f, i == STATIONS - 1 ? 0.35f : 0.0f, glass ? 1.0f : 0.30f, 0);
        }
    }
    for (int i = 0; i + 1 < STATIONS; i++)
        for (int j = 0; j < ROUND; j++) {
            int a = i * ROUND + j, b = i * ROUND + (j + 1) % ROUND, c = a + ROUND, d = b + ROUND;
            dp_mesh_tri(a, c, d);
            dp_mesh_tri(a, d, b);
        }
    for (int end = 0; end < 2; end++) {                         /* its two ends, closed: the lamps */
        int first = end ? (STATIONS - 1) * ROUND : 0;
        float x = end ? 4.15f : -3.9f, y = 0;
        for (int j = 0; j < ROUND; j++) y += dp_mv[first + j].p.y / (float)ROUND;
        int centre = dp_mesh_vert(x, y, 0, vec(end ? 1.0f : -1.0f, 0, 0), end ? 0.0f : 1.0f, end ? 1.0f : 0.0f, 0.3f, 0);
        for (int j = 0; j < ROUND; j++) dp_mesh_tri(first + j, first + (j + 1) % ROUND, centre);
    }
    int shell = dp_mv_n;
    for (int t = 0; t < dp_mt_n; t++) {                         /* its normals: of each corner, the mean of its faces' */
        v3 a = dp_mv[dp_mt[t][0]].p, b = dp_mv[dp_mt[t][1]].p, c = dp_mv[dp_mt[t][2]].p, n = vcross(vsub(b, a), vsub(c, a));
        v3 mid = vmul(vadd(vadd(a, b), c), 1.0f / 3.0f);
        if (vdot(n, vsub(mid, vec(mid.x * 0.9f, 2.3f, 0))) < 0) n = vmul(n, -1.0f);     /* pointing out */
        for (int i = 0; i < 3; i++) dp_mv[dp_mt[t][i]].n = vadd(dp_mv[dp_mt[t][i]].n, n);
    }
    for (int i = 0; i < shell; i++) dp_mv[i].n = vnorm(dp_mv[i].n);
    /* the wheels: a line of light round the middle of the tread, and on each side a ring of light and spokes */
    for (int wheel = -1; wheel <= 1; wheel += 2) {
        static const float across[5] = {-1.0f, -0.16f, 0.0f, 0.16f, 1.0f}, radii[5] = {0.97f, 0.87f, 0.81f, 0.75f, 0.44f};
        const float cx = DP_WHEEL_X * (float)wheel, r = DP_WHEEL_R, half = 0.62f;
        int tread = dp_mv_n;
        for (int ring = 0; ring < 5; ring++)
            for (int i = 0; i < SPOKES; i++) {
                float a = (float)i * 6.2831853f / (float)SPOKES, rr = ring == 0 || ring == 4 ? r * 0.97f : r * 1.03f;
                dp_mesh_vert(cx + rr * cosf(a), r + rr * sinf(a), across[ring] * half, vnorm(vec(cosf(a), sinf(a), across[ring] * 0.6f)), ring == 2 ? 1.0f : 0.0f, 0, 0.5f, wheel);
            }
        for (int ring = 0; ring < 4; ring++)
            for (int i = 0; i < SPOKES; i++) {
                int a = tread + ring * SPOKES + i, b = tread + ring * SPOKES + (i + 1) % SPOKES;
                dp_mesh_tri(a, b, b + SPOKES);
                dp_mesh_tri(a, b + SPOKES, a + SPOKES);
            }
        for (int side = -1; side <= 1; side += 2) {
            int first = dp_mv_n;
            for (int ring = 0; ring < 5; ring++)
                for (int i = 0; i < SPOKES; i++) {
                    float a = (float)i * 6.2831853f / (float)SPOKES, rr = r * radii[ring];
                    float e = ring == 2 ? 1.0f : ring == 4 ? (i % 5 == 0 ? 0.8f : 0.0f) : 0.0f;
                    dp_mesh_vert(cx + rr * cosf(a), r + rr * sinf(a), (float)side * half, vec(0, 0, (float)side), e, 0, 0.6f, wheel);
                }
            int hub = dp_mesh_vert(cx, r, (float)side * (half + 0.12f), vec(0, 0, (float)side), 0.5f, 0, 0.6f, wheel);
            for (int ring = 0; ring < 4; ring++)
                for (int i = 0; i < SPOKES; i++) {
                    int a = first + ring * SPOKES + i, b = first + ring * SPOKES + (i + 1) % SPOKES;
                    dp_mesh_tri(a, b, b + SPOKES);
                    dp_mesh_tri(a, b + SPOKES, a + SPOKES);
                }
            for (int i = 0; i < SPOKES; i++) dp_mesh_tri(first + 4 * SPOKES + i, first + 4 * SPOKES + (i + 1) % SPOKES, hub);
        }
    }
}

/* a bike's own frame in the world: where it stands, which way is ahead, up and right */
typedef struct {
    v3 foot, ahead, up, side;
    float far, fog;
} dp_frame_t;

static void dp_frame(const dp_bike_t *b, dp_frame_t *f) {
    v3 n = dir_at(b->lam, b->phi);
    f->up = n;
    f->foot = vmul(n, PLANET_R);
    f->ahead = vadd(vmul(north_at(b->lam, b->phi), cosf(b->yaw)), vmul(east_at(b->lam), sinf(b->yaw)));
    f->side = vcross(f->ahead, n);
    v3 to = vsub(f->foot, v_cam);
    f->far = sqrtf(vdot(to, to));
    f->fog = fog_at(f->far);
}

/* What a frame's strips share: worked out once, by dp_prepare (from viz_advance), in memory taken
 * when a round begins: the depths (dp_z), and for every bike its model's corners as they are this
 * frame, on the screen and lit (dp_vt; dp_vm: its image in the street), and in the world (dp_vw). */
typedef struct {
    dp_frame_t f;
    int shown, model, image;            /* this side of the horizon; drawn as its model; with its image in the street */
} dp_view_t;
static dp_view_t dp_view[DP_MAX];
static void *dp_mem;
static dp_vtx *dp_vt, *dp_vm;
static v3 *dp_vw;
static unsigned char *dp_vs;            /* bit 0: the corner is in front of the camera; bit 1: its image is */

static int dp_mem_take(void) {
    if (dp_mem) return 1;
    size_t depths = (size_t)VIZ_W * VIZ_H * sizeof(float), corners = (size_t)DP_MAX * DP_MV;
    dp_mem = malloc(depths + corners * (2 * sizeof(dp_vtx) + sizeof(v3) + 1));
    if (!dp_mem) return 0;
    dp_z = (float *)dp_mem;
    dp_vt = (dp_vtx *)((char *)dp_mem + depths);
    dp_vm = dp_vt + corners;
    dp_vw = (v3 *)(dp_vm + corners);
    dp_vs = (unsigned char *)(dp_vw + corners);
    return 1;
}

static void dp_mem_give(void) {
    free(dp_mem);
    dp_mem = 0, dp_z = 0, dp_vt = dp_vm = 0, dp_vw = 0, dp_vs = 0;
}

/* a bike's model this frame: where every corner is, and its light. mirror: its image in the street, faint */
static void dp_bike_corners(int p, const dp_frame_t *f, int mirror) {
    const dp_bike_t *b = &dp_bike[p];
    const float *col = dp_colour[p];
    dp_vtx *at = (mirror ? dp_vm : dp_vt) + (size_t)p * DP_MV;
    v3 *world = dp_vw + (size_t)p * DP_MV;
    unsigned char *seen = dp_vs + (size_t)p * DP_MV;
    float cl = cosf(b->lean), sl = sinf(b->lean), cs = cosf(b->spin), ss = sinf(b->spin);
    v3 key = vnorm(vadd(vadd(vmul(f->up, 0.75f), vmul(f->ahead, 0.35f)), vmul(f->side, 0.45f)));
    float dim = (0.45f + 0.55f * f->fog) * (mirror ? 0.16f : 1.0f);
    for (int i = 0; i < dp_mv_n; i++) {
        const dp_mvert *m = &dp_mv[i];
        float x = m->p.x, y = m->p.y, z = m->p.z, nx = m->n.x, ny = m->n.y, nz = m->n.z;
        if (m->wheel) {                                         /* the wheels turn */
            float cx = DP_WHEEL_X * (float)m->wheel, dx = x - cx, dy = y - DP_WHEEL_R;
            x = cx + dx * cs + dy * ss, y = DP_WHEEL_R - dx * ss + dy * cs;
            float tx = nx * cs + ny * ss;
            ny = -nx * ss + ny * cs, nx = tx;
        }
        float ly = y * cl + z * sl, lz = z * cl - y * sl, lny = ny * cl + nz * sl, lnz = nz * cl - ny * sl;    /* it leans into a turn */
        if (mirror) ly = -ly, lny = -lny;
        v3 pw = vadd(f->foot, vmul(vadd(vadd(vmul(f->ahead, x), vmul(f->up, ly)), vmul(f->side, lz)), DP_BIKE));
        v3 nw = vadd(vadd(vmul(f->ahead, nx), vmul(f->up, lny)), vmul(f->side, lnz));
        if (!mirror) world[i] = pw;
        /* dark and glossy: the sky's light from above, the bike's colour along every edge turned away, a glint, and its own lights */
        v3 view = vnorm(vsub(v_cam, pw));
        float facing = vdot(nw, view);
        if (facing < 0) facing = -facing * 0.4f;
        float sky = 0.25f + 0.75f * clampf(vdot(nw, f->up) * (mirror ? -0.5f : 0.5f) + 0.5f, 0, 1);
        float edge = 1.0f - facing;
        edge = edge * edge * edge;
        float glint = vdot(nw, vnorm(vadd(key, view)));
        glint = glint > 0 ? powf(glint, 50.0f) * (0.30f + 0.9f * m->gloss) : 0;
        float glass = m->gloss > 0.9f ? 1.0f : 0.0f, tint = 0.50f * edge + 1.15f * m->e + 0.10f * glass, white = glint + 0.9f * m->lamp + 0.22f * m->e;
        at[i].r = dim * ((22.0f + 16.0f * glass + v_col[0] * 0.06f) * sky + col[0] * tint + 255.0f * white);
        at[i].g = dim * ((27.0f + 20.0f * glass + v_col[1] * 0.06f) * sky + col[1] * tint + 255.0f * white);
        at[i].b = dim * ((40.0f + 26.0f * glass + v_col[2] * 0.06f) * sky + col[2] * tint + 255.0f * white);
        cv_t c = to_camera(pw, 0, 0);
        int ok = c.z >= ZNEAR;
        seen[i] = (unsigned char)(mirror ? (seen[i] & 1) | (ok ? 2 : 0) : ok);
        if (ok) at[i].sx = CX + FOCAL * c.x / c.z, at[i].sy = CY - FOCAL * c.y / c.z, at[i].iw = 1.0f / c.z;
    }
}

static void dp_prepare(void) {
    float see = PLANET_R / (PLANET_R + v_alt);
    for (int p = 0; p < dp_players; p++) {
        const dp_bike_t *b = &dp_bike[p];
        dp_view_t *v = &dp_view[p];
        dp_frame(b, &v->f);
        v->shown = vdot(v->f.up, v_sub) >= see - 0.01f;
        v->model = v->shown && dp_mem && (b->alive ? v->f.far < 300.0f : b->dead_for < 1.5f && v->f.far < 520.0f);
        v->image = v->model && b->alive && v->f.far < 170.0f;
        if (v->model) dp_bike_corners(p, &v->f, 0);
        if (v->image) dp_bike_corners(p, &v->f, 1);
    }
}

/* A bike as its model. mirror: its image in the street. burst (above 0: seconds since its end):
 * every triangle on its own way out, shrinking, as light. */
static void dp_bike_model(uint32_t *fb, int xa, int xb, int p, const dp_frame_t *f, int mirror, float burst) {
    const dp_bike_t *b = &dp_bike[p];
    const float *col = dp_colour[p];
    const dp_vtx *at = (mirror ? dp_vm : dp_vt) + (size_t)p * DP_MV;
    const v3 *world = dp_vw + (size_t)p * DP_MV;
    const unsigned char *seen = dp_vs + (size_t)p * DP_MV, bit = mirror ? 2 : 1;
    if (burst <= 0) {
        for (int t = 0; t < dp_mt_n; t++) {
            int i0 = dp_mt[t][0], i1 = dp_mt[t][1], i2 = dp_mt[t][2];
            if (seen[i0] & seen[i1] & seen[i2] & bit) dp_tri(fb, xa, xb, &at[i0], &at[i1], &at[i2], mirror);
        }
        return;
    }
    const float life = 1.5f;
    float small = 1.0f - burst / life, out = (1.0f - expf(-3.0f * burst)) / 3.0f;
    if (small <= 0) return;
    v3 heart = vadd(f->foot, vmul(f->up, 2.4f * DP_BIKE));
    for (int t = 0; t < dp_mt_n; t++) {
        int ix[3] = {dp_mt[t][0], dp_mt[t][1], dp_mt[t][2]};
        uint32_t k = b->seed + (uint32_t)t * 7919u;
        v3 mid = vmul(vadd(vadd(world[ix[0]], world[ix[1]]), world[ix[2]]), 1.0f / 3.0f);
        v3 way = vnorm(vadd(vnorm(vsub(mid, heart)), vmul(f->up, 0.35f + 0.5f * hf(k + 2))));
        v3 off = vadd(vmul(way, (26.0f + 70.0f * hf(k)) * out), vmul(f->ahead, b->speed * 0.35f * out));
        off = vsub(off, vmul(f->up, 9.0f * burst * burst));
        float lit = small * (0.5f + 0.7f * hf(k + 1)) + (burst < 0.15f ? (0.15f - burst) * 8.0f : 0);
        dp_vtx v[3];
        int ok = 1;
        for (int i = 0; i < 3 && ok; i++) {
            cv_t c = to_camera(vadd(vadd(mid, vmul(vsub(world[ix[i]], mid), 0.4f + 0.6f * small)), off), 0, 0);
            ok = c.z >= ZNEAR;
            if (!ok) break;
            v[i].sx = CX + FOCAL * c.x / c.z, v[i].sy = CY - FOCAL * c.y / c.z, v[i].iw = 1.0f / c.z;
            v[i].r = col[0] * lit + 40.0f * lit, v[i].g = col[1] * lit + 40.0f * lit, v[i].b = col[2] * lit + 40.0f * lit;
        }
        if (ok) dp_tri(fb, xa, xb, &v[0], &v[1], &v[2], 1);
    }
}

/* a flat piece of the street at a bike: from x0 to x1 ahead of it and half_w to each side, lit by m */
static void dp_decal(uint32_t *fb, int xa, int xb, const dp_frame_t *f, float x0, float x1, float half_w, float u0, float u1, const dp_mat *m) {
    v3 lift = vadd(f->foot, vmul(f->up, 0.12f));
    cv_t c[4] = {to_camera(vadd(lift, vadd(vmul(f->ahead, x0), vmul(f->side, -half_w))), u0, -1), to_camera(vadd(lift, vadd(vmul(f->ahead, x1), vmul(f->side, -half_w))), u1, -1),
                 to_camera(vadd(lift, vadd(vmul(f->ahead, x1), vmul(f->side, half_w))), u1, 1), to_camera(vadd(lift, vadd(vmul(f->ahead, x0), vmul(f->side, half_w))), u0, 1)};
    dp_fill(fb, xa, xb, c, 4, m);
}

/* a place along a block: along 1: f of the way east from crossing (m, k); 0: north from it */
static v3 dp_at(int along, int m, int k, float f) {
    return along ? dir_at(((float)m + f) * LAM_STEP, ring_phi(k)) : dir_at((float)m * LAM_STEP, ring_phi(k) + f * RING_STEP);
}

/* The trail in one block from one of its ends (side), as far as it goes: a wall of light with pulses
 * running along it towards its bike, its image in the street, and its light on the street beside it.
 * Far off, its top edge alone. */
static void dp_trail(uint32_t *fb, int xa, int xb, int along, int m, int k, int side, const dp_edge_t *e, float see) {
    int owner = e->own[side];
    const float *col = dp_colour[owner];
    float length = along ? PLANET_R * cosf(ring_phi(k)) * LAM_STEP : PITCH, reach = e->ext[side], head = -1e9f;
    const dp_bike_t *b = &dp_bike[owner];
    if (b->alive) {                                             /* its bike is in this block: the wall begins behind its rear wheel */
        int at;
        if (dp_edge(b->m, b->k, b->heading, &at) == e && at == side) {
            reach = b->t - 5.2f / length;
            head = b->t * length;
        }
    }
    if (reach <= 0) return;
    int pieces = (int)(length * reach / 12.0f) + 1;
    v3 a = dp_at(along, m, k, side ? 1.0f : 0.0f);
    float ua = 0;
    for (int i = 0; i < pieces; i++) {
        float f = reach * (float)(i + 1) / (float)pieces, ub = f * length, u0 = ua;
        v3 from = a, to = dp_at(along, m, k, side ? 1.0f - f : f);
        a = to, ua = ub;
        if (vdot(from, v_sub) < see && vdot(to, v_sub) < see) continue;        /* over the horizon */
        v3 pa = vmul(from, PLANET_R), pb = vmul(to, PLANET_R), ta = vmul(from, PLANET_R + DP_WALL), tb = vmul(to, PLANET_R + DP_WALL);
        v3 gone = vsub(vmul(vadd(pa, pb), 0.5f), v_cam);
        float far = sqrtf(vdot(gone, gone)), fog = fog_at(far);
        if (far < 420.0f) {
            dp_mat wall = {DP_M_WALL, {col[0], col[1], col[2]}, 0.85f * (0.45f + 0.55f * fog), head, floorf((float)v_time * 9.0f) + (float)owner * 37.0f,
                           (float)v_time * 1.5f + (float)owner * 0.37f, far < 150.0f};
            cv_t c[4] = {to_camera(pa, u0, 0), to_camera(pb, ub, 0), to_camera(tb, ub, 1), to_camera(ta, u0, 1)};
            dp_fill(fb, xa, xb, c, 4, &wall);
            if (far < 260.0f) {
                dp_mat image = {DP_M_REFL, {col[0], col[1], col[2]}, 0.35f * fog, 0, 0, 0, 0};
                v3 da = vmul(from, PLANET_R - DP_WALL * 0.85f), db = vmul(to, PLANET_R - DP_WALL * 0.85f);
                cv_t r[4] = {to_camera(pa, 0, 1), to_camera(pb, 0, 1), to_camera(db, 0, 0), to_camera(da, 0, 0)};
                dp_fill(fb, xa, xb, r, 4, &image);
                dp_mat spill = {DP_M_SPILL, {col[0], col[1], col[2]}, 0.20f * fog, 0, 0, 0, 0};
                v3 across = vmul(vnorm(vcross(vsub(pb, pa), from)), 8.0f);
                for (int s = -1; s <= 1; s += 2) {
                    v3 oa = vadd(pa, vmul(across, (float)s)), ob = vadd(pb, vmul(across, (float)s));
                    cv_t g[4] = {to_camera(pa, 0, 0), to_camera(pb, 0, 0), to_camera(ob, 0, 1), to_camera(oa, 0, 1)};
                    dp_fill(fb, xa, xb, g, 4, &spill);
                }
            }
        }
        else                                                    /* far off: its top edge alone (nearer, the wall's own light has it, behind whatever bike is in front) */
            line3(fb, xa, xb, ta, tb, col, 0.50f + 0.50f * fog, 0.50f + 0.50f * fog, 3);
    }
}

static void dp_diamond(uint32_t *fb, int xa, int xb, float sx, float sy, float r, const float *col, float lit) {
    line(fb, xa, xb, sx - r, sy, sx, sy - r, col, lit, lit, 2);
    line(fb, xa, xb, sx, sy - r, sx + r, sy, col, lit, lit, 2);
    line(fb, xa, xb, sx + r, sy, sx, sy + r, col, lit, lit, 2);
    line(fb, xa, xb, sx, sy + r, sx - r, sy, col, lit, lit, 2);
}

/* the trails, the bikes and their light: in the world, drawn after the towers */
static void dp_render(uint32_t *fb, int xa, int xb) {
    if (dp_state < DP_COUNT) return;
    float see = PLANET_R / (PLANET_R + v_alt);
    if (dp_z)
        for (int y = 0; y < VIZ_H; y++) memset(dp_z + (size_t)y * VIZ_W + xa, 0, (size_t)(xb - xa) * sizeof(float));
    /* the bikes that are near, solid: what is drawn after them is hidden where they are */
    for (int p = 0; p < dp_players; p++)
        if (dp_view[p].model && dp_bike[p].alive) dp_bike_model(fb, xa, xb, p, &dp_view[p].f, 0, 0);
    /* their light on the street, and their image in it */
    for (int p = 0; p < dp_players; p++) {
        const dp_bike_t *b = &dp_bike[p];
        const dp_frame_t *f = &dp_view[p].f;
        const float *col = dp_colour[p];
        if (!dp_view[p].shown || f->far > 340.0f) continue;
        if (b->alive) {
            dp_mat pool = {DP_M_POOL, {col[0], col[1], col[2]}, 0.26f * f->fog, 0, 0, 0, 0};
            dp_decal(fb, xa, xb, f, -11.0f, 11.0f, 11.0f, -1, 1, &pool);
            dp_mat beam = {DP_M_BEAM, {215, 232, 255}, 0.30f * f->fog, 0, 0, 0, 0};
            dp_decal(fb, xa, xb, f, 5.5f, 70.0f, 17.0f, 0, 1, &beam);
            if (dp_view[p].image) dp_bike_model(fb, xa, xb, p, f, 1, 0);
        } else if (b->dead_for < 1.1f) {                        /* where one ended: a ring of light going out over the street */
            dp_mat ring = {DP_M_RING, {col[0], col[1], col[2]}, 0.55f * (1.0f - b->dead_for / 1.1f), 0.08f + 0.80f * b->dead_for, 0.045f, 0, 0};
            dp_decal(fb, xa, xb, f, -60.0f, 60.0f, 60.0f, -1, 1, &ring);
        }
    }
    for (int m = 0; m < MERIDIANS; m++)
        for (int k = 0; k < DP_RINGS; k++)
            for (int along = (k < DP_RINGS - 1 ? 0 : 1); along < 2; along++) {
                const dp_edge_t *e = along ? &dp_ring[m][k] : &dp_mer[m][k];
                if (e->own[0] >= 0) dp_trail(fb, xa, xb, along, m, k - RING_MAX, 0, e, see);
                if (e->own[1] >= 0) dp_trail(fb, xa, xb, along, m, k - RING_MAX, 1, e, see);
            }
    for (int p = dp_players - 1; p >= 0; p--) {
        const dp_bike_t *b = &dp_bike[p];
        const dp_frame_t *f = &dp_view[p].f;
        const float *col = dp_colour[p];
        if (!dp_view[p].shown) continue;
        cv_t c = to_camera(vadd(f->foot, vmul(f->up, 2.5f)), 0, 0);
        float sx = c.z >= ZNEAR ? CX + FOCAL * c.x / c.z : -1e6f, sy = c.z >= ZNEAR ? CY - FOCAL * c.y / c.z : -1e6f;
        if (!b->alive) {                                        /* its end: a flash, its pieces flying, sparks */
            if (dp_view[p].model) dp_bike_model(fb, xa, xb, p, f, 0, b->dead_for + 0.001f);
            if (b->dead_for < 0.45f && c.z >= ZNEAR) {
                float size = clampf(FOCAL * 11.0f / c.z, 22.0f, 230.0f) * (1.0f + 2.5f * b->dead_for);
                dp_sprite(fb, xa, xb, sx, sy, size, col, 0.85f * (1.0f - b->dead_for / 0.45f), 0.8f);
            }
            if (b->dead_for < 1.5f) {
                float age = b->dead_for, past = age > 0.10f ? age - 0.10f : 0, life = 1.0f - age / 1.5f, scale = f->far > 300 ? f->far / 300.0f : 1.0f;
                for (int s = 0; s < 40; s++) {
                    uint32_t k = b->seed + (uint32_t)s * 7919u;
                    float z = hf(k), a = hf(k + 3) * 6.2832f, r = sqrtf(1 - z * z), speed = (30.0f + 90.0f * hf(k + 1)) * scale;
                    v3 d = vadd(vmul(f->up, z), vadd(vmul(f->ahead, r * cosf(a)), vmul(f->side, r * sinf(a))));
                    float now = speed * (1.0f - expf(-3.0f * age)) / 3.0f, then = speed * (1.0f - expf(-3.0f * past)) / 3.0f;
                    v3 from = vadd(f->foot, vmul(f->up, 2.5f));
                    line3(fb, xa, xb, vadd(from, vmul(d, now)), vadd(from, vmul(d, then)), s & 1 ? col : dp_white, 1.5f * life, 0.3f * life, f->far < 200 ? 2 : 1);
                }
            }
            continue;
        }
        if (f->far < 220.0f) {                                  /* sparks where its trail is made, and a glint on its lamps */
            v3 tail = vadd(f->foot, vadd(vmul(f->ahead, -5.4f), vmul(f->up, 0.4f)));
            uint32_t tick = (uint32_t)(v_time * 30.0) * 31u + (uint32_t)p * 977u;
            for (int s = 0; s < 5; s++) {
                uint32_t k = h32(tick + (uint32_t)s * 7919u);
                v3 d = vadd(vadd(vmul(f->ahead, -(1.0f + 1.6f * hf(k))), vmul(f->up, 0.1f + 0.7f * hf(k + 1))), vmul(f->side, (hf(k + 2) * 2 - 1) * 0.5f));
                float reach = (0.8f + 2.2f * hf(k + 3)) * (0.5f + b->speed / 80.0f);
                line3(fb, xa, xb, tail, vadd(tail, vmul(d, reach)), s & 1 ? col : dp_white, 0.9f, 0.0f, 1);
            }
            cv_t back = to_camera(vadd(f->foot, vadd(vmul(f->ahead, -4.9f), vmul(f->up, 3.1f))), 0, 0);
            if (back.z >= ZNEAR && vdot(vsub(v_cam, f->foot), f->ahead) < 0)
                dp_sprite(fb, xa, xb, CX + FOCAL * back.x / back.z, CY - FOCAL * back.y / back.z, clampf(FOCAL * 1.6f / back.z, 3.0f, 30.0f), col, 0.40f, 0.6f);
            cv_t lamp = to_camera(vadd(f->foot, vadd(vmul(f->ahead, 5.2f), vmul(f->up, 2.7f))), 0, 0);
            if (lamp.z >= ZNEAR && vdot(vsub(v_cam, f->foot), f->ahead) > 0)
                dp_sprite(fb, xa, xb, CX + FOCAL * lamp.x / lamp.z, CY - FOCAL * lamp.y / lamp.z, clampf(FOCAL * 3.0f / lamp.z, 4.0f, 80.0f), dp_white, 0.6f, 0.9f);
        }
        if (!dp_view[p].model && c.z >= ZNEAR) {                 /* from far: a mark that keeps its size on the screen; the player's with a white one round it */
            dp_diamond(fb, xa, xb, sx, sy, p == 0 ? 10.0f : 7.0f, col, 1.2f);
            if (p == 0) dp_diamond(fb, xa, xb, sx, sy, 16.0f + 2.0f * sinf((float)v_time * 6.0f), dp_white, 1.0f);
        } else if (p == 0 && c.z >= ZNEAR && f->far > 150.0f) {
            dp_diamond(fb, xa, xb, sx, sy - clampf(FOCAL * 9.0f / c.z, 14.0f, 80.0f), 6.0f, dp_white, 0.9f);
        }
    }
    /* the picture's corners darker, so the eye stays on the street */
    for (int y = 0; y < VIZ_H; y++) {
        float dy = ((float)y + 0.5f - CY) / CX;
        uint32_t *p = fb + (size_t)y * VIZ_W + xa;
        for (int x = xa; x < xb; x++, p++) {
            float dx = ((float)x + 0.5f - CX) / CX;
            unsigned f = dp_vig[(int)((dx * dx + dy * dy) * 190.0f) & 255];
            uint32_t v = *p;
            *p = 0xff000000u | ((((v >> 16) & 255) * f >> 8) << 16) | ((((v >> 8) & 255) * f >> 8) << 8) | ((v & 255) * f >> 8);
        }
    }
}

/* ---- the writing ---- */
static void dp_shade(uint32_t *fb, int xa, int xb, int x0, int y0, int x1, int y1, int keep) {
    if (x0 < xa) x0 = xa;
    if (x1 > xb) x1 = xb;
    if (y0 < 0) y0 = 0;
    if (y1 > VIZ_H) y1 = VIZ_H;
    for (int y = y0; y < y1; y++) {
        uint32_t *p = fb + (size_t)y * VIZ_W + x0;
        for (int x = x0; x < x1; x++, p++) veil_px(p, keep, 0, 0, 0);
    }
}

/* a panel: what is behind it dimmed, a thin frame, bright brackets at its corners */
static void dp_panel(uint32_t *fb, int xa, int xb, int x0, int y0, int x1, int y1, const float *col, int keep) {
    dp_shade(fb, xa, xb, x0, y0, x1, y1, keep);
    float l = (float)x0, r = (float)x1, t = (float)y0, b = (float)y1, arm = 22.0f;
    line(fb, xa, xb, l, t, r, t, col, 0.22f, 0.22f, 1);
    line(fb, xa, xb, l, b, r, b, col, 0.22f, 0.22f, 1);
    line(fb, xa, xb, l, t, l, b, col, 0.22f, 0.22f, 1);
    line(fb, xa, xb, r, t, r, b, col, 0.22f, 0.22f, 1);
    for (int cx = 0; cx < 2; cx++)
        for (int cy = 0; cy < 2; cy++) {
            float x = cx ? r : l, y = cy ? b : t, dx = cx ? -arm : arm, dy = cy ? -arm : arm;
            line(fb, xa, xb, x, y, x + dx, y, col, 0.95f, 0.95f, 3);
            line(fb, xa, xb, x, y, x, y + dy, col, 0.95f, 0.95f, 3);
        }
}

/* a line of writing with its middle at cx */
static void dp_text(uint32_t *fb, int xa, int xb, int cx, int y, const char *s, int scale, const float *col, float lit) {
    text2d(fb, xa, xb, cx - (int)strlen(s) * 3 * scale, y, s, scale, col, lit);
}

/* large writing as a board of lamps: every dot of a letter a block with a gap round it, its colour running from top to bottom */
static void dp_lamps(uint32_t *fb, int xa, int xb, int cx, int y, const char *s, int scale, const float *top, const float *bottom, float lit) {
    int x = cx - (int)strlen(s) * 3 * scale, gap = scale >= 9 ? 3 : scale >= 5 ? 2 : 1;
    for (; *s; s++, x += 6 * scale) {
        if (x + 6 * scale < xa || x >= xb) continue;
        const unsigned char *rows = glyph(*s);
        for (int gy = 0; gy < 7; gy++) {
            float f = (float)gy / 6.0f;
            int r = (int)((top[0] + (bottom[0] - top[0]) * f) * lit), g = (int)((top[1] + (bottom[1] - top[1]) * f) * lit),
                b = (int)((top[2] + (bottom[2] - top[2]) * f) * lit);
            for (int gx = 0; gx < 5; gx++) {
                if (!((rows[gy] >> (4 - gx)) & 1)) continue;
                for (int oy = 0; oy < scale - gap; oy++) {
                    int yy = y + gy * scale + oy;
                    if (yy < 0 || yy >= VIZ_H) continue;
                    for (int ox = 0; ox < scale - gap; ox++) {
                        int xx = x + gx * scale + ox;
                        if (xx >= xa && xx < xb) add_px(fb + (size_t)yy * VIZ_W + xx, r, g, b);
                    }
                }
            }
        }
    }
}

static void dp_block(uint32_t *fb, int xa, int xb, int x0, int y0, int x1, int y1, const float *col, float lit) {
    int r = (int)(col[0] * lit), g = (int)(col[1] * lit), b = (int)(col[2] * lit);
    for (int y = y0 < 0 ? 0 : y0; y < (y1 > VIZ_H ? VIZ_H : y1); y++)
        for (int x = x0 < xa ? xa : x0; x < (x1 > xb ? xb : x1); x++) add_px(fb + (size_t)y * VIZ_W + x, r, g, b);
}

/* The grid from above, the player's bike in its middle, the way it is heading towards... north up.
 * West is to the right, as it is in the street for a bike heading north. */
static void dp_map(uint32_t *fb, int xa, int xb, int x0, int y0) {
    const int cell = 13, w = MERIDIANS * cell, h = (DP_RINGS - 1) * cell;
    static const float dot[3] = {70, 110, 130};
    if (x0 + w < xa || x0 >= xb) return;
    float mine = dp_bike[0].lam / LAM_STEP;
    for (int m = 0; m < MERIDIANS; m++) {
        float xm = fmodf(mine - (float)m + 18.0f + 72.0f, 36.0f) * (float)cell;
        for (int k = 0; k < DP_RINGS; k++) {
            float y = (float)(y0 + (RING_MAX - (k - RING_MAX)) * cell);
            int px = x0 + (int)xm, py = (int)y;
            if (px >= xa && px < xb && py >= 0 && py < VIZ_H) add_px(fb + (size_t)py * VIZ_W + px, (int)dot[0], (int)dot[1], (int)dot[2]);
            for (int along = (k < DP_RINGS - 1 ? 0 : 1); along < 2; along++) {
                const dp_edge_t *e = along ? &dp_ring[m][k] : &dp_mer[m][k];
                for (int side = 0; side < 2; side++) {
                    if (e->own[side] < 0) continue;
                    float f0 = side ? 1.0f - e->ext[side] : 0.0f, f1 = side ? 1.0f : e->ext[side];
                    float ax = xm - (along ? f0 * (float)cell : 0), bx = xm - (along ? f1 * (float)cell : 0);
                    float ay = y - (along ? 0 : f0 * (float)cell), by = y - (along ? 0 : f1 * (float)cell);
                    if (ax < 0 && bx < 0) ax += (float)w, bx += (float)w;      /* round the back of the planet: on the map's other edge */
                    if (bx < 0) bx = 0;
                    line(fb, xa, xb, (float)x0 + ax, ay, (float)x0 + bx, by, dp_colour[e->own[side]], 0.85f, 0.85f, 2);
                }
            }
        }
    }
    for (int p = dp_players - 1; p >= 0; p--) {
        const dp_bike_t *b = &dp_bike[p];
        if (!b->alive) continue;
        float x = (float)x0 + fmodf(mine - b->lam / LAM_STEP + 18.0f + 72.0f, 36.0f) * (float)cell, y = (float)y0 + ((float)RING_MAX - b->phi / RING_STEP) * (float)cell;
        dp_block(fb, xa, xb, (int)x - 2, (int)y - 2, (int)x + 3, (int)y + 3, p ? dp_colour[p] : dp_white, 1.0f);
        if (p == 0) dp_diamond(fb, xa, xb, x, y, 7.0f + 1.5f * sinf((float)v_time * 6.0f), dp_white, 0.9f);
    }
    (void)h;
}

/* The writing. (x, top): the left end and the top of the receiver's own lines at the bottom of the
 * screen, which wander; what is written here wanders with them or on its own, so nothing burns in. */
static void dp_hud(uint32_t *fb, int xa, int xb, int x, int top) {
    const float *mine = dp_colour[0];
    static const float amber[3] = {255, 200, 60}, ice[3] = {210, 245, 255}, deep[3] = {40, 120, 255};
    char text[160];
    float now = (float)v_time;
    if (dp_state == DP_OFF) {
        if (!dp_pad_live) return;
        float beat = 0.60f + 0.30f * sinf(now * 2.2f);
        int w = 24 * 18 + 44;
        line(fb, xa, xb, (float)x, (float)(top - 12), (float)(x + w), (float)(top - 12), mine, 0.5f * beat, 0.0f, 1);
        dp_block(fb, xa, xb, x, top - 38, x + 6, top - 16, mine, beat);
        text2d(fb, xa, xb, x + 18, top - 38, "PRESS", 3, ice, 0.75f);
        text2d(fb, xa, xb, x + 18 + 6 * 18, top - 38, "X", 3, mine, 0.6f + 0.6f * beat);
        text2d(fb, xa, xb, x + 18 + 8 * 18, top - 38, "TO PLAY DATAPEDE", 3, ice, 0.75f);
        return;
    }
    int ox = (int)(10.0f * sinf(now * 0.21f)), oy = (int)(8.0f * sinf(now * 0.17f));
    int cx = VIZ_W / 2 + ox * 3, cy = VIZ_H / 2 + oy * 3;
    if (dp_state == DP_MENU) {
        float in = clampf(dp_t * 4.0f, 0, 1);
        int half = (int)(700.0f * in);
        dp_panel(fb, xa, xb, cx - half, cy - 290, cx + half, cy + 270, mine, 60);
        if (in < 1) return;
        dp_lamps(fb, xa, xb, cx, cy - 250, "DATAPEDE", 16, ice, deep, 1.0f);
        line(fb, xa, xb, (float)(cx - 384), (float)(cy - 122), (float)(cx + 384), (float)(cy - 122), mine, 1.0f, 1.0f, 2);
        dp_text(fb, xa, xb, cx, cy - 104, "LIGHT BIKES ON THE DATA CITY", 2, mine, 0.8f);
        dp_text(fb, xa, xb, cx - 150, cy - 46, "CPU OPPONENTS", 5, ice, 0.95f);
        snprintf(text, sizeof(text), "%d", dp_cpus);
        dp_lamps(fb, xa, xb, cx + 190, cy - 60, text, 9, amber, amber, 1.0f);
        float nudge = 5.0f * sinf(now * 5.0f);
        for (int s = -1; s <= 1; s += 2) {                      /* an arrow each side of the number */
            float ax = (float)(cx + 190 + s * 86) + (float)s * nudge, ay = (float)(cy - 30);
            line(fb, xa, xb, ax, ay - 20, ax + (float)s * 18, ay, amber, 0.9f, 0.9f, 3);
            line(fb, xa, xb, ax + (float)s * 18, ay, ax, ay + 20, amber, 0.9f, 0.9f, 3);
        }
        {   /* show bikes in their colors; highlight the player's chosen color */
            int pick = dp_my_colour % DP_MAX;
            for (int p = 0; p <= DP_MAX - 1; p++) {
                int px = cx - (DP_MAX * 44) / 2 + p * 44, lit = p <= dp_cpus;
                if (lit) dp_block(fb, xa, xb, px + 6, cy + 30, px + 36, cy + 42, dp_base_colour[p], 0.95f);
                else dp_block(fb, xa, xb, px + 6, cy + 35, px + 36, cy + 37, dp_base_colour[p], 0.25f);
                if (p == pick) dp_block(fb, xa, xb, px + 6, cy + 48, px + 36, cy + 51, dp_white, 0.9f);
            }
        }
        dp_text(fb, xa, xb, cx, cy + 92, "LEFT / RIGHT: HOW MANY        UP / DOWN: YOUR COLOUR        X: START        O: BACK", 3, amber, 0.9f);
        line(fb, xa, xb, (float)(cx - 600), (float)(cy + 134), (float)(cx + 600), (float)(cy + 134), mine, 0.0f, 0.5f, 1);
        dp_text(fb, xa, xb, cx, cy + 152, "LEFT STICK: LEFT, RIGHT OR STRAIGHT ON AT THE NEXT CROSSING        X: FASTER        O: SLOWER", 2, ice, 0.7f);
        dp_text(fb, xa, xb, cx, cy + 178, "L2: ZOOM IN        R2: ZOOM OUT        RIGHT STICK: TURN THE PLANET        R3: CENTRE        OPTIONS: QUIT", 2, ice, 0.7f);
        dp_text(fb, xa, xb, cx, cy + 222, "ANY TRAIL ENDS YOU, EVEN YOUR OWN. BE THE LAST ONE RUNNING.", 2, mine, 0.95f);
        return;
    }
    const dp_bike_t *me = &dp_bike[0];
    int alive = 0;
    for (int p = 0; p < dp_players; p++) alive += dp_bike[p].alive;
    text2d(fb, xa, xb, x, top - 26, "DATAPEDE     OPTIONS: QUIT", 2, mine, 0.75f);
    /* who is still running */
    {
        int rx = 80 + ox, ry = 66 + oy, w = 40 + dp_players * 30 > 230 ? 40 + dp_players * 30 : 230;
        dp_panel(fb, xa, xb, rx - 18, ry - 22, rx + w, ry + 62, mine, 120);
        snprintf(text, sizeof(text), "RUNNING %d / %d", alive, dp_players);
        text2d(fb, xa, xb, rx, ry - 12, text, 2, mine, 0.9f);
        for (int p = 0; p < dp_players; p++) {
            int px = rx + p * 30;
            if (dp_bike[p].alive) dp_block(fb, xa, xb, px, ry + 16, px + 22, ry + 44, dp_colour[p], 0.9f);
            else dp_block(fb, xa, xb, px, ry + 40, px + 22, ry + 44, dp_colour[p], 0.35f);
            if (p == 0) dp_block(fb, xa, xb, px, ry + 48, px + 22, ry + 51, dp_white, 0.9f);
        }
    }
    if (dp_state == DP_COUNT) {
        float beat = dp_t - floorf(dp_t);
        snprintf(text, sizeof(text), "%d", 3 - (int)dp_t < 1 ? 1 : 3 - (int)dp_t);
        dp_lamps(fb, xa, xb, cx, cy - 330, text, 26, ice, mine, 1.0f - 0.55f * beat);
        float r = 150.0f - 60.0f * beat;                         /* a ring closing on the number */
        for (int i = 0; i < 48; i++) {
            float a0 = (float)i * 0.1309f, a1 = a0 + 0.09f;
            line(fb, xa, xb, (float)cx + r * cosf(a0), (float)(cy - 240) + r * sinf(a0), (float)cx + r * cosf(a1), (float)(cy - 240) + r * sinf(a1), mine, 1.0f - beat, 1.0f - beat, 2);
        }
        {
            char you_text[32];
            snprintf(you_text, sizeof(you_text), "YOU ARE %s", dp_base_colour_name[dp_my_colour % DP_MAX]);
            dp_text(fb, xa, xb, cx, cy - 60, you_text, 4, dp_base_colour[dp_my_colour % DP_MAX], 0.9f);
        }
        return;
    }
    if (dp_state == DP_PLAY) {
        if (dp_t < 1.0f) dp_lamps(fb, xa, xb, cx, cy - 330, "GO", 26, ice, mine, 1.0f - dp_t);
        if (me->want) {                                         /* the turn that is asked for: arrows, running */
            for (int i = 0; i < 3; i++) {
                float run = fmodf(now * 2.5f + (float)i * 0.33f, 1.0f);
                float ax = (float)(VIZ_W / 2 + me->want * (170 + i * 34)), ay = (float)(VIZ_H - 240), d = (float)me->want * 24.0f, lit = 0.35f + 0.65f * (1.0f - run);
                line(fb, xa, xb, ax, ay - 26, ax + d, ay, amber, lit, lit, 4);
                line(fb, xa, xb, ax + d, ay, ax, ay + 26, amber, lit, lit, 4);
            }
        }
        if (dp_lock > 0.4f) {
            snprintf(text, sizeof(text), "GRID LOCK: MOST GROUND WINS IN %d", (int)(DP_LOCK_S - dp_lock + 0.99f));
            dp_text(fb, xa, xb, cx, 200 + oy, text, 3, amber, 0.75f + 0.25f * sinf(now * 8.0f));
        }
        return;
    }
    /* the round is over */
    if (dp_t < 0.9f && dp_result == DP_CRASHED) return;         /* first, the bike's end */
    int won = dp_result == DP_WON || dp_result == DP_WON_GROUND;
    const char *by = dp_by >= 0 && dp_by < DP_MAX ? dp_colour_name[dp_by] : "ANOTHER";
    const float *theirs = dp_by >= 0 && dp_by < DP_MAX ? dp_colour[dp_by] : dp_white;
    static const float red[3] = {255, 70, 60};
    float in = clampf((dp_t - (dp_result == DP_CRASHED ? 0.9f : 0.0f)) * 3.0f, 0, 1);
    int half = (int)(640.0f * in);
    dp_panel(fb, xa, xb, cx - half, cy - 250, cx + half, cy - 10, won ? mine : red, 90);
    if (in < 1) return;
    dp_lamps(fb, xa, xb, cx, cy - 226, won ? "YOU WIN" : dp_result == DP_CRASHED ? "DEREZZED" : "GRID LOCKED", 14, won ? ice : dp_white, won ? deep : red, 1.0f);
    if (dp_result == DP_WON) snprintf(text, sizeof(text), "THE LAST BIKE RUNNING");
    else if (dp_result == DP_CRASHED) snprintf(text, sizeof(text), "YOU RAN INTO %s'S TRAIL", by);
    else if (dp_result == DP_WON_GROUND) snprintf(text, sizeof(text), "GRID LOCKED: YOU HOLD THE MOST GROUND (%d)", me->ground);
    else snprintf(text, sizeof(text), "%s HOLDS MORE GROUND (%d TO YOUR %d)", by, dp_by >= 0 ? dp_bike[dp_by].ground : 0, me->ground);
    dp_text(fb, xa, xb, cx, cy - 104, text, 4, won ? ice : theirs, 0.95f);
    dp_text(fb, xa, xb, cx, cy - 52, "X: PLAY AGAIN        O: BACK TO THE RECEIVER", 3, amber, 0.9f);
}

#ifdef DATAPEDE_TEST
/* for tests/datapede_test.c: the round as numbers, and the player's bike ridden by the CPU's rules */
void dp_test_autopilot(int on) { dp_autopilot = on; }
int dp_test_state(void) { return dp_state; }
void dp_test_crash(int p) { if (dp_bike[p].alive) dp_crash(p, p ? 0 : 1); }
int dp_test_result(void) { return dp_result; }
int dp_test_alive(void) {
    int alive = 0;
    for (int p = 0; p < dp_players; p++) alive += dp_bike[p].alive;
    return alive;
}
int dp_test_ground(int p) { return dp_bike[p].ground; }
int dp_test_bike(int p, int *m, int *k, int *heading, float *t) {
    *m = dp_bike[p].m, *k = dp_bike[p].k, *heading = dp_bike[p].heading, *t = dp_bike[p].t;
    return dp_bike[p].alive;
}
/* where a place `ahead` units ahead and `right` units to the right of the player's bike is on the screen, as x */
float dp_test_screen_x(float ahead_by, float right_by) {
    const dp_bike_t *b = &dp_bike[0];
    float yaw = (float)dp_turn(b->heading, 1) * 1.5707963f, on = (float)b->heading * 1.5707963f;
    v3 n = dir_at(b->lam, b->phi), nn = north_at(b->lam, b->phi), e = east_at(b->lam);
    v3 a = vadd(vmul(nn, cosf(on)), vmul(e, sinf(on))), r = vadd(vmul(nn, cosf(yaw)), vmul(e, sinf(yaw)));
    cv_t c = to_camera(vadd(vmul(n, PLANET_R), vadd(vmul(a, ahead_by), vmul(r, right_by))), 0, 0);
    return CX + FOCAL * c.x / c.z;
}
#endif
