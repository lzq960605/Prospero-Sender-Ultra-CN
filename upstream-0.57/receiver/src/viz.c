/* Prospero Receiver App 0.12: the "data city" picture, on a tiny planet, drawn on the CPU.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A city of see-through neon towers that covers a planet small enough for the streets to fall
 * away over the horizon and the towers beyond it to lean back. The camera starts in orbit, flies
 * down into a street, follows the streets (turning at some crossings), and now and then climbs
 * back to orbit and comes down again. What moves the picture is the transfer:
 *   a connection arriving   the view cuts to orbit and flies down from there
 *   data arriving (MB/s)    the flight's speed, the streaks in the streets, how fast the names
 *                           scroll, and how fast the towers rise and fall. Every tower moves
 *                           all the time (0.10; in 0.8 and 0.9 its height was set by the speed,
 *                           so at a steady speed, or with nothing arriving, the city stood
 *                           still), between two heights, in four kinds, a quarter each:
 *                             kind 0   from nothing up to its whole height, and back
 *                             kind 1   from its whole height down to nothing, and back
 *                             kind 2   from half its height down to nothing, and back
 *                             kind 3   from half its height up to its whole height, and back
 *                           There and back takes about 13 seconds with nothing arriving and
 *                           about 4 at 1500 MB/s.
 *   held in memory          the city's colour: green when empty, through cyan and violet to
 *                           magenta when full, and the glow round the planet
 *   each file's size        the whole height of the towers that carry its name
 *   a file over 100 MB      a firework beyond the horizon when it is whole (viz_firework)
 *   the files themselves    the writing on the towers' walls, small: rows typed out a letter at a
 *                           time with a white-hot newest letter, columns of letters with a head
 *                           running down them, scrolling lists, and the tower's own name
 *   how far the send is     an inner light in every tower, brighter the nearer the send is to
 *                           its end (0.12; the sender says how large the send is). For the end
 *                           the camera goes up to orbit and waits there; when the last byte is
 *                           written the planet shakes and the light leaves the towers as a
 *                           starburst (viz_finale)
 * The ground is a circuit board: glowing tracks along every street and from them to every tower's
 * foot, with pulses running along them, faster as more data arrives.
 * The stars are fixed in the sky, so they turn as the camera goes round the planet. Nothing
 * stays where it is, so nothing burns in. One frame is drawn in vertical strips, each by its
 * own thread: every drawing function here takes the strip's columns [xa, xb). */
#include "viz.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define FOCAL (VIZ_W * 0.66f)           /* 74 degrees across: wide, so the planet's curve shows */
#define CX (VIZ_W * 0.5f)
#define CY (VIZ_H * 0.50f)
#define ZNEAR 3.0f
#define ZFAR 900.0f
#define NSTREAK 260

/* 5x7 letters; lower case is drawn as upper */
static const unsigned char font_rows[64][7] = {
    [' ' - 32] = {0, 0, 0, 0, 0, 0, 0},        ['.' - 32] = {0, 0, 0, 0, 0, 12, 12},      [':' - 32] = {0, 12, 12, 0, 12, 12, 0},
    ['-' - 32] = {0, 0, 0, 31, 0, 0, 0},       ['%' - 32] = {24, 25, 2, 4, 8, 19, 3},     ['/' - 32] = {1, 1, 2, 4, 8, 16, 16},
    ['_' - 32] = {0, 0, 0, 0, 0, 0, 31},       ['(' - 32] = {2, 4, 8, 8, 8, 4, 2},        [')' - 32] = {8, 4, 2, 2, 2, 4, 8},
    ['+' - 32] = {0, 4, 4, 31, 4, 4, 0},       ['=' - 32] = {0, 0, 31, 0, 31, 0, 0},      ['#' - 32] = {10, 10, 31, 10, 31, 10, 10},
    ['!' - 32] = {4, 4, 4, 4, 4, 0, 4},        ['\'' - 32] = {4, 4, 8, 0, 0, 0, 0},       [',' - 32] = {0, 0, 0, 0, 12, 4, 8},
    ['&' - 32] = {12, 18, 20, 8, 21, 18, 13},  ['[' - 32] = {14, 8, 8, 8, 8, 8, 14},      [']' - 32] = {14, 2, 2, 2, 2, 2, 14},
    ['0' - 32] = {14, 17, 19, 21, 25, 17, 14}, ['1' - 32] = {4, 12, 4, 4, 4, 4, 14},      ['2' - 32] = {14, 17, 1, 2, 4, 8, 31},
    ['3' - 32] = {30, 1, 1, 14, 1, 1, 30},     ['4' - 32] = {2, 6, 10, 18, 31, 2, 2},     ['5' - 32] = {31, 16, 16, 30, 1, 1, 30},
    ['6' - 32] = {14, 16, 16, 30, 17, 17, 14}, ['7' - 32] = {31, 1, 2, 4, 8, 8, 8},       ['8' - 32] = {14, 17, 17, 14, 17, 17, 14},
    ['9' - 32] = {14, 17, 17, 15, 1, 1, 14},   ['A' - 32] = {14, 17, 17, 31, 17, 17, 17}, ['B' - 32] = {30, 17, 17, 30, 17, 17, 30},
    ['C' - 32] = {14, 17, 16, 16, 16, 17, 14}, ['D' - 32] = {30, 17, 17, 17, 17, 17, 30}, ['E' - 32] = {31, 16, 16, 30, 16, 16, 31},
    ['F' - 32] = {31, 16, 16, 30, 16, 16, 16}, ['G' - 32] = {14, 17, 16, 23, 17, 17, 14}, ['H' - 32] = {17, 17, 17, 31, 17, 17, 17},
    ['I' - 32] = {31, 4, 4, 4, 4, 4, 31},      ['J' - 32] = {7, 2, 2, 2, 18, 18, 12},     ['K' - 32] = {17, 18, 20, 24, 20, 18, 17},
    ['L' - 32] = {16, 16, 16, 16, 16, 16, 31}, ['M' - 32] = {17, 27, 21, 21, 17, 17, 17}, ['N' - 32] = {17, 25, 21, 19, 17, 17, 17},
    ['O' - 32] = {14, 17, 17, 17, 17, 17, 14}, ['P' - 32] = {30, 17, 17, 30, 16, 16, 16}, ['Q' - 32] = {14, 17, 17, 17, 21, 18, 13},
    ['R' - 32] = {30, 17, 17, 30, 20, 18, 17}, ['S' - 32] = {15, 16, 16, 14, 1, 1, 30},   ['T' - 32] = {31, 4, 4, 4, 4, 4, 4},
    ['U' - 32] = {17, 17, 17, 17, 17, 17, 14}, ['V' - 32] = {17, 17, 17, 17, 17, 10, 4},  ['W' - 32] = {17, 17, 17, 21, 21, 21, 10},
    ['X' - 32] = {17, 17, 10, 4, 10, 17, 17},  ['Y' - 32] = {17, 17, 10, 4, 4, 4, 4},     ['Z' - 32] = {31, 1, 2, 4, 8, 16, 31},
};

static const unsigned char *glyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c < 32 || c > 95) c = '.';
    return font_rows[c - 32];
}

static const char *const idle_names[] = {
    "WAITING FOR DATA", "PROSPERO RECEIVER", "LINK IDLE", "0X00FF41 7F 3A C2 9E", "NO CARRIER", "LISTENING ON 9030",
    "A4 1C 00 9B E7 52 0D", "READY", "GAME MEMORY FREE", "STANDING BY", "5E 0F B1 66 2A D8 93", "SEND SOMETHING",
};
#define IDLE_COUNT ((int)(sizeof(idle_names) / sizeof(idle_names[0])))

static uint32_t h32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}
static float hf(uint32_t x) { return (float)(h32(x) & 0xffffff) / 16777216.0f; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }


/* ---- vectors ---- */
typedef struct {
    float x, y, z;
} v3;
static inline v3 vec(float x, float y, float z) {
    v3 r = {x, y, z};
    return r;
}
static inline v3 vadd(v3 a, v3 b) { return vec(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline v3 vsub(v3 a, v3 b) { return vec(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline v3 vmul(v3 a, float s) { return vec(a.x * s, a.y * s, a.z * s); }
static inline float vdot(v3 a, v3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline v3 vcross(v3 a, v3 b) { return vec(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static inline v3 vnorm(v3 a) {
    float l = sqrtf(vdot(a, a));
    return l > 1e-9f ? vmul(a, 1.0f / l) : vec(0, 1, 0);
}
/* the direction of a place on the planet (longitude, latitude), and north and east there */
static inline v3 dir_at(float lam, float phi) { return vec(cosf(phi) * cosf(lam), sinf(phi), cosf(phi) * sinf(lam)); }
static inline v3 north_at(float lam, float phi) { return vec(-sinf(phi) * cosf(lam), cosf(phi), -sinf(phi) * sinf(lam)); }
static inline v3 east_at(float lam) { return vec(-sinf(lam), 0, cosf(lam)); }

/* ---- the planet and its city ----
 * Ring streets run round the planet every PITCH units of latitude, meridian streets from ring
 * -RING_MAX to ring RING_MAX; between them a lot with one tower. Nearer the poles there are
 * fewer lots round the planet, and a spire stands on each pole. The camera follows
 * the streets between the rings -RING_MAX..RING_MAX and at some crossings turns into the next. */
#define PLANET_R 400.0f
#define PITCH 72.0f
#define STREET_W 28.0f
#define MERIDIANS 36
#define RING_MAX 7                      /* 0.40: full globe — bikes can ride to the poles */
#define RING_LAST 7                     /* the last ring street with lots on both sides; past it, the pole's spire */
#define RING_STEP (PITCH / PLANET_R)    /* radians of latitude between two ring streets */
#define LAM_STEP (6.2831853f / MERIDIANS)
#define TURN_R 15.0f
#define MAX_LOTS 560                     /* 0.40: 36 * 15 = 540 lots with RING_MAX=7, plus margin */
#define MAX_BURSTS 8
#define NSTAR 1500
#define MAX_TRACES 20000
#define ALT_ORBIT 1500.0f               /* above the ground, when the whole planet is in view */
#define PITCH_STREET 0.27f              /* radians the camera looks down by in the street */
#define BURST_LIFE 2.4f
#define BURST_RISE 0.8f                 /* its rocket climbs for this long first */

typedef struct {
    v3 n;                               /* its middle, a direction from the planet's centre */
    v3 kerb[4];                         /* the lot's corners, and the tower's: directions too */
    v3 base[4];
    uint32_t seed;
    float tall;                         /* its tower's height before the file's size and the speed */
} lot_t;

typedef struct {
    const lot_t *lot;
    float h;
    float col[3];
    int file;
    float far2;                         /* how far from the camera, squared */
    int beyond;                         /* its foot is over the horizon: drawn before the ground */
} tower_t;

/* ---- what viz_advance keeps, read by every strip ---- */
static double v_time;
static float v_scroll, v_activity, v_swing, v_cache, v_speed;     /* v_swing: the towers' clock, in times there and back */
static float v_col[3] = {40, 255, 90};          /* the city's colour, 0-255 */
static float v_beat_phase;                       /* 0.40: 0..1 within the current 128 BPM beat */
static float v_beat_pulse;                       /* 0.40: smoothed pulse intensity for tower glow */

/* 0.40: Datapede tower coloring — set by datapede.inc each frame, read by tower_make.
 * dp_tower_players: how many bike colors are active. dp_tower_bike[i]: direction (nx,ny,nz)
 * from planet centre and color of each active bike. Set to 0 when no game is running. */
#define DP_TOWER_MAX 6
static int dp_tower_players;
static struct { float nx, ny, nz, col[3]; } dp_tower_bike[DP_TOWER_MAX];
static v3 v_cam, v_right, v_up, v_fwd, v_sub;   /* the camera: where, its axes, the ground below it */
static float v_alt = ALT_ORBIT, v_zoom = 1;     /* above the ground; 0 in the street .. 1 in orbit */
static float v_fog_near, v_fog_range = ZFAR;
static lot_t v_lot[MAX_LOTS];
static int v_lot_count;
static tower_t v_tower[MAX_LOTS];
static int v_tower_count;
static struct {
    v3 d;
    float mag;
    uint32_t seed;
} v_star[NSTAR];
static struct {
    int axis, street;                   /* 0: a meridian street (number street); 1: a ring street */
    float off, y, pos, v, len;
    int colour;
} v_streak[NSTREAK];
/* the circuit on the ground: straight pieces of track, each part of a line (its "net") along which pulses run */
typedef struct {
    v3 a, b;                            /* its ends, directions from the planet's centre */
    float s0, s1;                       /* how far along their net the ends are */
    float phase;                        /* its net's */
} trace_t;
static trace_t v_trace[MAX_TRACES];
static int v_trace_count;
static unsigned char glyph_bits[64][5]; /* a letter's columns, bit 0 the top */
static int v_ready;
static struct {
    v3 at, up, foot;                    /* where it bursts, which way is up there, where its rocket starts */
    float age, scale, size;
    uint32_t seed;
    int live;                           /* 2: asked for, not placed yet */
} v_burst[MAX_BURSTS];
static uint32_t v_burst_serial;
/* the flight: heading 0 north, 1 east, 2 south, 3 west; towards the crossing of meridian
 * p_node_m and ring p_node_k */
static int p_heading = 1, p_node_m = 1, p_node_k, p_turning, p_turns;
static float p_lam, p_phi, p_left, p_angle, p_turn_lam, p_turn_phi;
static int p_turn_from;
/* the zoom: 0 holding in orbit, 1 flying down, 2 in the streets, 3 climbing */
static int z_phase;
static float z_t, z_stay = 45;
static int z_connections = -1;
/* 0.12: the send's end. v_inner: the towers' inner light, 0..1 (how far the send is). f_near: the end
 * is seconds away, so the camera goes up and waits in orbit. f_age: seconds since the end, while the
 * planet shakes and the light flies out (below 0: not now). */
#define FINALE_NEAR_S 14.0f
#define FINALE_LIFE 5.0f
static float v_inner, v_light, f_age = -1;       /* v_light: what the walls show of it, with the flash at the end */
static int f_near, f_asked;
static const float streak_colours[8][3] = {
    {60, 230, 255}, {255, 60, 200}, {255, 220, 60}, {120, 255, 120}, {255, 130, 40}, {150, 120, 255}, {255, 255, 255}, {60, 150, 255},
};
static const float head_e[4] = {0, 1, 0, -1}, head_n[4] = {1, 0, -1, 0};
/* 0.34: where the camera is over the planet, which way it faces and how high (0..1), whoever set it:
 * the flight above, or Datapede (datapede.inc, included further down) while a round is played */
static float k_lam, k_phi, k_yaw, k_zoom = 1;
static void dp_advance(float dt);
static void dp_camera(float dt);

/* a firework for a large file that is whole; size 0..1. Placed by the next viz_advance. */
void viz_firework(float size) {
    for (int i = 0; i < MAX_BURSTS; i++) {
        if (v_burst[i].live) continue;
        v_burst[i].size = clampf(size, 0, 1);
        v_burst[i].live = 2;
        return;
    }
}

/* the send is whole: the starburst. Begun by the next viz_advance. */
void viz_finale(void) { f_asked = 1; }

/* 0.40: beat pulse from the audio thread. The phase drives tower brightness modulation. */
void viz_beat(float phase) {
    v_beat_phase = phase;
    /* sharp attack, smooth decay: pulse peaks at beat start, decays over the beat */
    float raw = 1.0f - phase;
    v_beat_pulse = raw * raw;   /* quadratic decay: snappy */
}

/* ---- the city's plan, made once ---- */
static float ring_phi(int k) { return (float)k * RING_STEP; }
static v3 lot_corner(float lam0, float lam1, float phi0, float phi1, float fa, float fb) {
    float lo = phi0 + STREET_W * 0.5f / PLANET_R, hi = phi1 - STREET_W * 0.5f / PLANET_R;
    float phi = lo + (hi - lo) * fb;
    float inset = STREET_W * 0.5f / (PLANET_R * cosf(phi));
    return dir_at(lam0 + inset + (lam1 - lam0 - 2 * inset) * fa, phi);
}

static void lot_tall(lot_t *lot) {
    float c = hf(lot->seed + 202u), e = hf(lot->seed + 808u);
    lot->tall = e < 0.42f ? 26.0f + 40.0f * c : e < 0.80f ? 66.0f + 74.0f * c : 140.0f + 90.0f * c;
}

static void trace_add(float lam0, float phi0, float lam1, float phi1, float s0, float s1, float phase) {
    /* in pieces short enough to follow the ground */
    float span = PLANET_R * sqrtf((phi1 - phi0) * (phi1 - phi0) + (lam1 - lam0) * (lam1 - lam0) * cosf(phi0) * cosf(phi0));
    int pieces = (int)(span / 22.0f) + 1;
    for (int i = 0; i < pieces && v_trace_count < MAX_TRACES; i++) {
        float t0 = (float)i / (float)pieces, t1 = (float)(i + 1) / (float)pieces;
        trace_t *t = &v_trace[v_trace_count++];
        t->a = dir_at(lam0 + (lam1 - lam0) * t0, phi0 + (phi1 - phi0) * t0);
        t->b = dir_at(lam0 + (lam1 - lam0) * t1, phi0 + (phi1 - phi0) * t1);
        t->s0 = s0 + (s1 - s0) * t0;
        t->s1 = s0 + (s1 - s0) * t1;
        t->phase = phase;
    }
}

/* The tracks that run along a street, one block of it: several side by side, some stepping
 * sideways half way. along 0: a ring street (x is longitude); 1: a meridian street (x is latitude). */
static void bus_make(int along, float fixed, float from, float to, float length, float start, uint32_t street, uint32_t block) {
    static const float lanes[6] = {-9.0f, -5.4f, -1.8f, 1.8f, 5.4f, 9.0f};
    for (int lane = 0; lane < 6; lane++) {
        uint32_t k = h32(street * 7919u + block * 104729u + (uint32_t)lane * 31u);
        if ((lane == 1 || lane == 4 || lane == 2) && hf(k) < 0.45f) continue;       /* the outer two always: the towers' tracks end on them */
        float phase = hf(h32(street * 7919u + (uint32_t)lane * 31u + 5u));
        float y0 = lanes[lane], y1 = y0;
        float bend = 0.25f + 0.4f * hf(k + 1);
        int beside = lane + (hf(k + 3) < 0.5f ? -1 : 1);
        if (beside >= 1 && beside <= 4 && hf(k + 2) < 0.35f) y1 = lanes[beside];      /* never onto the outer two */
        float step = fabsf(y1 - y0) / length;                       /* as much forwards as sideways */
        float x[4] = {0, bend, bend + step, 1}, y[4] = {y0, y0, y1, y1};
        for (int i = 0; i < 3; i++) {
            if (x[i + 1] <= x[i]) continue;
            float xa = from + (to - from) * x[i], xb = from + (to - from) * x[i + 1];
            if (along == 0) {
                trace_add(xa, fixed + y[i] / PLANET_R, xb, fixed + y[i + 1] / PLANET_R, start + length * x[i], start + length * x[i + 1], phase);
            } else {
                trace_add(fixed + y[i] / (PLANET_R * cosf(xa)), xa, fixed + y[i + 1] / (PLANET_R * cosf(xb)), xb, start + length * x[i],
                          start + length * x[i + 1], phase);
            }
        }
    }
}

/* A place in a lot: east and north of (lam, phi), in the world's units */
static v3 lot_at(float lam, float phi, float east, float north) {
    float p = phi + north / PLANET_R;
    return dir_at(lam + east / (PLANET_R * cosf(p)), p);
}

/* The tracks from a tower's foot to the streets round it, each with a bar where it meets the tower.
 * The tower stands at (lam, phi), half_e wide to each side and half_n deep. */
static void stubs_make(float lam0, float lam1, float phi0, float phi1, float lam, float phi, float half_e, float half_n, uint32_t seed) {
    const float lane = 9.0f, bar = 1.6f;
    for (int side = 0; side < 4; side++) {
        int n = 1 + (int)(h32(seed + (uint32_t)side * 53u) % 3u);
        for (int i = 0; i < n; i++) {
            uint32_t k = h32(seed + (uint32_t)side * 53u + (uint32_t)i * 977u + 1u);
            float at = (0.12f + 0.76f * ((float)i + hf(k)) / (float)n) * 2 - 1, phase = hf(k + 1);
            if (side == 0 || side == 2) {                           /* south and north: to the ring streets */
                float p = phi + (side == 0 ? -half_n : half_n) / PLANET_R, l = lam + at * half_e / (PLANET_R * cosf(p));
                float end = side == 0 ? phi0 + lane / PLANET_R : phi1 - lane / PLANET_R;
                float away = fabsf(p - end) * PLANET_R, across = bar / (PLANET_R * cosf(p));
                trace_add(l, end, l, p, 0, away, phase);
                trace_add(l - across, p, l + across, p, away, away, phase);
            } else {                                                /* east and west: to the streets between the lots */
                float p = phi + at * half_n / PLANET_R, l = lam + (side == 1 ? half_e : -half_e) / (PLANET_R * cosf(p));
                float end = side == 1 ? lam1 - lane / (PLANET_R * cosf(p)) : lam0 + lane / (PLANET_R * cosf(p));
                float away = fabsf(l - end) * PLANET_R * cosf(p);
                trace_add(end, p, l, p, 0, away, phase);
                trace_add(l, p - bar / PLANET_R, l, p + bar / PLANET_R, away, away, phase);
            }
        }
    }
}

static void city_make(void) {
    static const float fa[4] = {0, 1, 1, 0}, fb[4] = {0, 0, 1, 1};
    int count = 0;
    for (int c = 0; c < 64; c++)
        for (int gx = 0; gx < 5; gx++) {
            int bits = 0;
            for (int gy = 0; gy < 7; gy++)
                if ((font_rows[c][gy] >> (4 - gx)) & 1) bits |= 1 << gy;
            glyph_bits[c][gx] = (unsigned char)bits;
        }
    /* the circuit: tracks along every street, a block at a time */
    for (int k = -RING_LAST; k <= RING_LAST; k++) {
        float length = PLANET_R * cosf(ring_phi(k)) * LAM_STEP;
        for (int m = 0; m < MERIDIANS; m++)
            bus_make(0, ring_phi(k), (float)m * LAM_STEP, (float)(m + 1) * LAM_STEP, length, (float)m * length, (uint32_t)(k + 32), (uint32_t)m);
    }
    for (int m = 0; m < MERIDIANS; m++)
        for (int k = -RING_MAX; k < RING_MAX; k++)
            bus_make(1, (float)m * LAM_STEP, ring_phi(k), ring_phi(k + 1), PITCH, (float)(k + RING_MAX) * PITCH, (uint32_t)(m + 100), (uint32_t)(k + 32));
    for (int pole = -1; pole <= 1; pole += 2)                       /* and from the last ring street to each spire */
        for (int i = 0; i < 12; i++) {
            float lam = ((float)i + 0.5f) * 6.2831853f / 12.0f, from = ring_phi(RING_LAST) + 9.0f / PLANET_R, to = 1.5707963f - 0.052f;
            trace_add(lam, (float)pole * from, lam, (float)pole * to, 0, (to - from) * PLANET_R, hf((uint32_t)(i * 2 + pole + 900)));
        }
    for (int k = -RING_LAST; k < RING_LAST; k++) {                  /* the lots between ring k and ring k + 1 */
        int round = MERIDIANS;
        if (k < -RING_MAX || k >= RING_MAX) round = (int)(6.2831853f * PLANET_R * cosf(((float)k + 0.5f) * RING_STEP) / (PITCH * 1.15f));
        float step = 6.2831853f / (float)round;
        for (int m = 0; m < round; m++) {
            lot_t *lot = &v_lot[count++];
            float lam0 = (float)m * step, lam1 = lam0 + step, phi0 = (float)k * RING_STEP, phi1 = phi0 + RING_STEP;
            uint32_t seed = h32((uint32_t)(m + 64) * 73856093u ^ (uint32_t)(k + 64) * 19349663u) + 7919u;
            /* 0.12: every tower much the same in plan, 22 to 32 units a side and nearly square, wherever its
             * lot is (the lots near the poles are wider, and their towers were as wide as they were) */
            float half_e = 11.0f + 5.0f * hf(seed), half_n = clampf(half_e * (0.85f + 0.30f * hf(seed + 101u)), 11.0f, 16.0f);
            float mid_lam = (lam0 + lam1) * 0.5f, mid_phi = (phi0 + phi1) * 0.5f;
            float room_e = (lam1 - lam0) * 0.5f * PLANET_R * cosf(mid_phi) - STREET_W * 0.5f - half_e - 2.0f;
            float room_n = (PITCH - STREET_W) * 0.5f - half_n - 2.0f;
            if (room_e > 14.0f) room_e = 14.0f;                     /* in a wide lot, still near its middle */
            float east = room_e > 0 ? (hf(seed + 909u) * 2 - 1) * room_e : 0, north = room_n > 0 ? (hf(seed + 1010u) * 2 - 1) * room_n : 0;
            float lam = mid_lam + east / (PLANET_R * cosf(mid_phi)), phi = mid_phi + north / PLANET_R;
            lot->seed = seed;
            lot->n = dir_at(lam, phi);
            for (int i = 0; i < 4; i++) {
                lot->kerb[i] = lot_corner(lam0, lam1, phi0, phi1, fa[i], fb[i]);
                lot->base[i] = lot_at(lam, phi, (fa[i] * 2 - 1) * half_e, (fb[i] * 2 - 1) * half_n);
            }
            lot_tall(lot);
            stubs_make(lam0, lam1, phi0, phi1, lam, phi, half_e, half_n, seed);
        }
    }
    for (int pole = -1; pole <= 1; pole += 2) {                     /* the two spires */
        lot_t *lot = &v_lot[count++];
        lot->seed = h32(pole > 0 ? 4242u : 2424u);
        lot->n = vec(0, (float)pole, 0);
        for (int i = 0; i < 4; i++) {
            float lam = (float)(pole > 0 ? i : 3 - i) * 1.5707963f;
            lot->kerb[i] = dir_at(lam, (float)pole * (1.5707963f - 0.24f));
            lot->base[i] = dir_at(lam, (float)pole * (1.5707963f - 0.052f));       /* 0.12: 29 units a side, like the others */
        }
        lot->tall = 235.0f;
    }
    v_lot_count = count;
    for (int s = 0; s < NSTAR; s++) {
        uint32_t k = (uint32_t)s * 2654435761u + 99u;
        float z = hf(k) * 2 - 1, a = hf(k + 1) * 6.2831853f, r = sqrtf(1 - z * z);
        v_star[s].d = vec(r * cosf(a), z, r * sinf(a));
        float m = hf(k + 2);
        v_star[s].mag = 0.22f + 0.78f * m * m;                  /* most of them faint */
        v_star[s].seed = h32(k + 3);
    }
    for (int s = 0; s < NSTREAK; s++) {
        uint32_t k = (uint32_t)s * 977u + 13u;
        v_streak[s].axis = hf(k) < 0.62f;
        v_streak[s].street = v_streak[s].axis ? (int)(h32(k + 8) % (2u * RING_MAX + 1u)) - RING_MAX : (int)(h32(k + 8) % (uint32_t)MERIDIANS);
        v_streak[s].off = (hf(k + 9) * 2 - 1) * (STREET_W * 0.5f - 1.5f);
        v_streak[s].y = hf(k + 1) < 0.72f ? 0.4f + hf(k + 2) * 3.0f : 8.0f + hf(k + 2) * 60.0f;
        v_streak[s].pos = (hf(k + 3) * 2 - 1) * 3.1415927f * PLANET_R;
        v_streak[s].v = (hf(k + 4) < 0.5f ? -1.0f : 1.0f) * (50.0f + hf(k + 5) * 230.0f);
        v_streak[s].len = 12.0f + hf(k + 6) * 50.0f;
        v_streak[s].colour = (int)(h32(k + 7) % 8u);
    }
}

/* ---- the flight along the streets ---- */
static float block_length(int heading, int ring) { return heading & 1 ? PLANET_R * cosf(ring_phi(ring)) * LAM_STEP : PITCH; }

static void node_step(void) {
    p_node_m += (int)head_e[p_heading];
    p_node_k += (int)head_n[p_heading];
}

static void fly(float distance) {
    while (distance > 0) {
        if (!p_turning) {
            /* does it turn at the crossing ahead? about one in three; never off the last ring
             * towards the pole, and never while the camera is high (the whole picture would spin) */
            uint32_t pick = h32((uint32_t)p_node_m * 73856093u ^ (uint32_t)p_node_k * 19349663u ^ (uint32_t)p_turns * 83492791u);
            int turn = pick % 100u < 36u ? (pick & 256u ? 1 : -1) : 0;
            int up_soon = f_near || f_age >= 0;                     /* 0.12: on its way to orbit for the send's end */
            if (!(p_heading & 1) && up_soon && !turn && p_left >= TURN_R) turn = pick & 512u ? 1 : -1;     /* onto a ring street, to climb from */
            if (p_heading & 1) {
                if (v_zoom > 0.02f || z_phase == 3 || up_soon || p_left < TURN_R) turn = 0;
                int to = turn ? (p_heading + (turn > 0 ? 1 : 3)) % 4 : -1;
                if ((to == 0 && p_node_k >= RING_MAX) || (to == 2 && p_node_k <= -RING_MAX)) turn = -turn;
            } else if ((p_heading == 0 && p_node_k >= RING_MAX) || (p_heading == 2 && p_node_k <= -RING_MAX)) {
                if (!turn) turn = pick & 512u ? 1 : -1;
            }
            float until = turn ? p_left - TURN_R : p_left;
            float step = distance < until ? distance : until;
            if (step > 0) {
                if (p_heading & 1) p_lam += head_e[p_heading] * step / (PLANET_R * cosf(p_phi));
                else p_phi += head_n[p_heading] * step / PLANET_R;
                p_left -= step;
                distance -= step;
            }
            if (distance <= 0 && p_left > (turn ? TURN_R : 0)) return;
            if (!turn) {
                if (p_node_m >= MERIDIANS || p_node_m < 0) p_node_m = ((p_node_m % MERIDIANS) + MERIDIANS) % MERIDIANS;
                p_lam = (float)p_node_m * LAM_STEP;
                p_phi = ring_phi(p_node_k);
                node_step();
                p_left = block_length(p_heading, p_node_k);
                p_turns++;
                continue;
            }
            p_turning = turn;
            p_turn_from = p_heading;
            p_angle = 0;
            p_turn_lam = (float)p_node_m * LAM_STEP;
            p_turn_phi = ring_phi(p_node_k);
        } else {
            /* a quarter circle of TURN_R, in the flat ground round the crossing: east and north of it */
            float fe = head_e[p_turn_from], fn = head_n[p_turn_from], re = fn, rn = -fe;       /* ahead, and to the right */
            float room = (1.5707963f - p_angle) * TURN_R;
            float step = distance < room ? distance : room;
            p_angle += step / TURN_R;
            distance -= step;
            float t = (float)p_turning;
            float e = TURN_R * (-fe + re * t - re * t * cosf(p_angle) + fe * sinf(p_angle));
            float n = TURN_R * (-fn + rn * t - rn * t * cosf(p_angle) + fn * sinf(p_angle));
            p_phi = p_turn_phi + n / PLANET_R;
            p_lam = p_turn_lam + e / (PLANET_R * cosf(p_phi));
            if (p_angle >= 1.5707963f - 1e-4f) {
                p_heading = (p_turn_from + (p_turning > 0 ? 1 : 3)) % 4;
                int ring = p_node_k;
                node_step();
                p_left = block_length(p_heading, ring) - TURN_R;
                p_turning = 0;
                p_angle = 0;
                p_turns++;
            }
        }
    }
}

/* onto the nearest ring street, eastwards: where a flight down from orbit begins */
static void fly_from_orbit(void) {
    int k = (int)floorf(p_phi / RING_STEP + 0.5f);
    k = k < -RING_MAX ? -RING_MAX : k > RING_MAX ? RING_MAX : k;
    float m = p_lam / LAM_STEP;
    p_node_m = (int)floorf(m) + 1;
    p_node_k = k;
    p_phi = ring_phi(k);
    p_heading = 1;
    p_turning = 0;
    p_angle = 0;
    p_left = ((float)p_node_m - m) * block_length(1, k);
}

static float smooth(float t) {
    t = clampf(t, 0, 1);
    return t * t * t * (t * (t * 6 - 15) + 10);
}

/* the t that smooth() turns into v */
static float unsmooth(float v) {
    float lo = 0, hi = 1;
    for (int i = 0; i < 24; i++) {
        float mid = (lo + hi) * 0.5f;
        if (smooth(mid) < v) lo = mid;
        else hi = mid;
    }
    return (lo + hi) * 0.5f;
}

static void zoom_advance(const viz_input_t *in, float dt) {
    const float dive = 10.0f, climb = 7.0f;
    int up = f_near || f_age >= 0;                  /* 0.12: the send's end is near or here: up to orbit, and stay */
    if (z_connections == 0 && in->connections > 0 && z_phase != 1 && !up) {       /* a connection: from orbit, down */
        fly_from_orbit();
        z_phase = 1;
        z_t = 0;
    }
    z_connections = in->connections;
    z_t += dt;
    if (up && z_phase == 1) {                       /* on its way down: back up from where it is */
        z_phase = 3;
        z_t = climb * unsmooth(v_zoom);
    }
    switch (z_phase) {
    case 0:
        v_zoom = 1;
        if (up) z_t = 0;
        else if (z_t > 5.0f) z_phase = 1, z_t = 0;
        break;
    case 1:
        v_zoom = 1 - smooth(z_t / dive);
        if (z_t >= dive) {
            z_phase = 2, z_t = 0;
            z_stay = 38.0f + 30.0f * hf((uint32_t)p_turns * 131u + 5u);
        }
        break;
    case 2:
        v_zoom = 0;
        if ((z_t > z_stay || up) && (p_heading & 1) && !p_turning) z_phase = 3, z_t = 0;   /* climbs from a ring street only */
        break;
    default:
        v_zoom = smooth(z_t / climb);
        if (z_t >= climb) z_phase = 0, z_t = 0;
        break;
    }
}

/* How much of its whole height a tower has now. Each goes from its first height to its second and
 * back, smoothly, on the towers' clock; no two keep quite the same time, so the city doesn't move as one. */
static float kind_part(uint32_t seed) {
    float turn = v_swing * (0.80f + 0.40f * hf(seed + 111u)) + 0.15f * hf(seed + 222u);
    float along = 0.5f - 0.5f * cosf(turn * 6.2831853f);       /* 0 at its first height, 1 at its second */
    switch (seed >> 5 & 3u) {
    case 0: return along;                   /* 0 -> 100 */
    case 1: return 1.0f - along;            /* 100 -> 0 */
    case 2: return 0.5f - 0.5f * along;     /* 50 -> 0 */
    default: return 0.5f + 0.5f * along;    /* 50 -> 100 */
    }
}

static void tower_make(const viz_input_t *in, const lot_t *lot, tower_t *t) {
    uint32_t seed = lot->seed;
    int n = in->file_count > 0 ? in->file_count : IDLE_COUNT;
    t->lot = lot;
    t->file = (int)(h32(seed + 404u) % (uint32_t)n);
    float size = in->file_count > 0 ? in->sizes[t->file] : hf(seed + 202u);
    float whole = lot->tall * (0.55f + 0.95f * size) * (0.92f + 0.16f * v_cache);
    if (whole > 300.0f) whole = 300.0f;
    t->h = whole * kind_part(seed);
    /* 0.40: beat pulse — towers pump height AND brightness to the 128 BPM beat.
     * Each tower responds at a slightly different phase so they ripple, not all at once. */
    if (v_beat_pulse > 0.01f) {
        float offset = hf(seed + 888u) * 0.15f;      /* per-tower phase jitter: up to ~15% of a beat late */
        float local = v_beat_pulse;                    /* already has quadratic decay */
        /* shift the pulse slightly for each tower */
        float shifted_phase = v_beat_phase + offset;
        if (shifted_phase > 1.0f) shifted_phase -= 1.0f;
        float raw = 1.0f - shifted_phase;
        local = raw * raw;
        t->h *= 1.0f + local * 0.35f;                 /* up to 35% taller on the beat */
    }
    float tint = 0.82f + 0.36f * hf(seed + 505u);
    for (int i = 0; i < 3; i++) t->col[i] = clampf(v_col[i] * tint, 0, 255);
    if (hf(seed + 606u) > 0.9f) {                                       /* one tower in ten in another colour */
        const float *other = streak_colours[h32(seed + 707u) % 8u];
        for (int i = 0; i < 3; i++) t->col[i] = t->col[i] * 0.35f + other[i] * 0.65f;
    }
    /* 0.40: beat pulse — color brightens too */
    if (v_beat_pulse > 0.01f) {
        float offset = hf(seed + 888u) * 0.15f;
        float shifted_phase = v_beat_phase + offset;
        if (shifted_phase > 1.0f) shifted_phase -= 1.0f;
        float raw = 1.0f - shifted_phase;
        float local = raw * raw;
        float boost = 1.0f + local * 0.5f;            /* up to 50% brighter on the beat */
        for (int i = 0; i < 3; i++) t->col[i] = clampf(t->col[i] * boost, 0, 255);
    }
    /* 0.40: during Datapede, color the tower based on nearest bike's trail.
     * lot->n and bike direction are both unit vectors on the planet; dot product = cos(angle). */
    if (dp_tower_players > 0) {
        float best_dot = -1.0f;
        int best = -1;
        float tn_x = lot->n.x, tn_y = lot->n.y, tn_z = lot->n.z;
        for (int p = 0; p < dp_tower_players; p++) {
            float d = tn_x * dp_tower_bike[p].nx + tn_y * dp_tower_bike[p].ny + tn_z * dp_tower_bike[p].nz;
            if (d > best_dot) { best_dot = d; best = p; }
        }
        /* best_dot close to 1.0 = very near; use a threshold around cos(30deg) ≈ 0.866 */
        if (best >= 0 && best_dot > 0.5f) {
            float strength = (best_dot - 0.5f) * 2.0f;  /* 0 at dot=0.5, 1 at dot=1.0 */
            strength = strength * strength * 0.85f;
            const float *pc = dp_tower_bike[best].col;
            for (int i = 0; i < 3; i++)
                t->col[i] = t->col[i] * (1.0f - strength) + pc[i] * strength;
        }
    }
}

void viz_advance(const viz_input_t *in, double dt) {
    if (dt > 0.25) dt = 0.25;
    v_time += dt;
    dp_advance((float)dt);              /* 0.34: Datapede; nothing unless a controller's X was pressed */
    float target = clampf(in->rate / 1500.0f, 0.0f, 1.2f);
    v_activity += (target - v_activity) * (float)(dt * 1.6 > 1 ? 1 : dt * 1.6);
    v_swing += (float)dt * (0.075f + 0.175f * clampf(v_activity, 0, 1));     /* there and back: 13 s at rest, 4 s at 1500 MB/s */
    float cache = in->cache_max_mb > 0 ? clampf(in->cache_mb / in->cache_max_mb, 0, 1) : 0;
    v_cache += (cache - v_cache) * (float)(dt * 1.2 > 1 ? 1 : dt * 1.2);
    if (!v_ready) {
        v_ready = 1;
        city_make();
        p_left = block_length(1, 0);
    }
    /* 0.12: the inner light follows how far the send is; the end, when it comes */
    {
        float want = in->progress > 0 ? clampf(in->progress, 0, 1) : 0;
        if (f_age >= 0) want = 0;                                           /* the light has left */
        v_inner += (want - v_inner) * (float)(dt * (f_age >= 0 ? 2.5 : 1.5) > 1 ? 1 : dt * (f_age >= 0 ? 2.5 : 1.5));
        f_near = in->progress >= 0 && in->remaining_s >= 0 && in->remaining_s < FINALE_NEAR_S && f_age < 0;
        if (f_asked) {
            f_asked = 0;
            f_age = 0;
        } else if (f_age >= 0 && (f_age += (float)dt) > FINALE_LIFE) {
            f_age = -1;
        }
    }
    v_light = 0.9f * v_inner * v_inner * v_inner + (f_age >= 0 && f_age < 0.4f ? 1.3f * (1.0f - f_age / 0.4f) : 0.0f);
    zoom_advance(in, (float)dt);
    v_speed = (9.0f + 52.0f * v_activity) * (1.0f - 0.6f * v_zoom);     /* slower over the ground when seen from high up */
    fly(v_speed * (float)dt);
    v_scroll += (float)dt * (0.9f + 7.0f * v_activity);

    /* the camera: over the place the flight has reached, looking along its heading and down */
    {
        float yaw = (float)(p_turning ? p_turn_from : p_heading) * 1.5707963f + (float)p_turning * p_angle +
                    0.045f * sinf((float)v_time * 0.17f) * (1 - v_zoom);
        float street = 30.0f + 5.0f * sinf((float)v_time * 0.11f) + 8.0f * clampf(v_activity, 0, 1);
        v_alt = street * powf(ALT_ORBIT / street, v_zoom);
        float pitch = PITCH_STREET + (1.5707963f - PITCH_STREET) * smooth(v_zoom);
        v3 n = dir_at(p_lam, p_phi);
        v3 ahead = vadd(vmul(north_at(p_lam, p_phi), cosf(yaw)), vmul(east_at(p_lam), sinf(yaw)));
        v_sub = n;
        v_cam = vmul(n, PLANET_R + v_alt);
        v_fwd = vsub(vmul(ahead, cosf(pitch)), vmul(n, sinf(pitch)));
        v_up = vadd(vmul(n, cosf(pitch)), vmul(ahead, sinf(pitch)));
        v_right = vcross(v_fwd, v_up);
        if (f_age >= 0 && f_age < 1.8f) {               /* 0.12: the planet shakes as the light goes */
            float much = (6.0f + 26.0f * v_zoom) * expf(-2.0f * f_age);
            v_cam = vadd(v_cam, vadd(vmul(v_right, much * sinf(f_age * 61.0f)), vmul(v_up, much * sinf(f_age * 73.0f + 1.3f))));
        }
        v_fog_near = v_alt * 0.9f;
        v_fog_range = ZFAR + 0.6f * v_alt;
        k_lam = p_lam, k_phi = p_phi, k_yaw = (float)p_heading * 1.5707963f, k_zoom = v_zoom;
    }
    dp_camera((float)dt);               /* 0.34: while a round of Datapede is on, the camera follows the player's bike */

    /* 0.40: city color cycles through RED ORANGE YELLOW GREEN BLUE PURPLE based on cache fill */
    static const float stops[7][3] = {
        { 40, 255,  90},    /* green (empty) */
        { 40, 130, 255},    /* blue */
        {140,  40, 255},    /* purple */
        {255,  40,  40},    /* red */
        {255, 140,  40},    /* orange */
        {255, 230,  50},    /* yellow */
        { 40, 255,  90},    /* back to green (wraps) */
    };
    float at = v_cache * 6.0f;
    if (at >= 6.0f) at = 5.999f;
    int i = (int)at;
    float f = at - (float)i;
    for (int c = 0; c < 3; c++) v_col[c] = stops[i][c] + (stops[i + 1][c] - stops[i][c]) * f;

    /* the streaks run along their streets, round the planet (a meridian's from the last ring to the other last ring) */
    for (int s = 0; s < NSTREAK; s++) {
        float half = v_streak[s].axis ? 3.1415927f * PLANET_R * cosf(ring_phi(v_streak[s].street)) : (float)RING_MAX * PITCH + STREET_W * 0.5f;
        v_streak[s].pos += v_streak[s].v * (0.35f + 1.1f * v_activity) * (float)dt;
        while (v_streak[s].pos > half) v_streak[s].pos -= 2 * half;
        while (v_streak[s].pos < -half) v_streak[s].pos += 2 * half;
    }

    /* the fireworks: a new one goes up beyond the horizon, ahead of the camera (from orbit: anywhere round the planet's edge) */
    float horizon = acosf(PLANET_R / (PLANET_R + v_alt));
    for (int b = 0; b < MAX_BURSTS; b++) {
        if (v_burst[b].live == 2) {
            uint32_t seed = h32(++v_burst_serial * 2654435761u);
            float azimuth = (hf(seed) * 2 - 1) * (0.55f + 2.6f * k_zoom);
            float away = horizon + 0.10f + (0.32f - 0.12f * k_zoom) * hf(seed + 1);
            float yaw = k_yaw + azimuth;
            v3 ahead = vadd(vmul(north_at(k_lam, k_phi), cosf(yaw)), vmul(east_at(k_lam), sinf(yaw)));
            v3 up = vnorm(vadd(vmul(v_sub, cosf(away)), vmul(ahead, sinf(away))));
            float height = (150.0f + 150.0f * hf(seed + 2)) * (1.0f - 0.3f * k_zoom);
            v_burst[b].up = up;
            v_burst[b].foot = vmul(up, PLANET_R);
            v_burst[b].at = vmul(up, PLANET_R + height);
            v3 to = vsub(v_burst[b].at, v_cam);
            /* as large on the screen from orbit as from the street */
            v_burst[b].scale = (0.8f + 0.9f * v_burst[b].size) * clampf(sqrtf(vdot(to, to)) / 450.0f, 1.0f, 3.0f);
            v_burst[b].seed = seed;
            v_burst[b].age = -BURST_RISE;
            v_burst[b].live = 1;
        } else if (v_burst[b].live && (v_burst[b].age += (float)dt) > BURST_LIFE) {
            v_burst[b].live = 0;
        }
    }

    /* the towers in view, the farthest first; those all behind the planet are left out */
    int count = 0;
    for (int l = 0; l < v_lot_count; l++) {
        tower_t *t = &v_tower[count];
        tower_make(in, &v_lot[l], t);
        float angle = acosf(clampf(vdot(v_lot[l].n, v_sub), -1, 1));
        if (t->h < 0.5f || angle > horizon + acosf(PLANET_R / (PLANET_R + t->h)) + 0.12f) continue;
        t->beyond = angle > horizon;
        v3 mid = vsub(vmul(v_lot[l].n, PLANET_R + t->h * 0.5f), v_cam);
        t->far2 = vdot(mid, mid);
        count++;
    }
    for (int a = 1; a < count; a++) {
        tower_t held = v_tower[a];
        int b = a - 1;
        for (; b >= 0 && v_tower[b].far2 < held.far2; b--) v_tower[b + 1] = v_tower[b];
        v_tower[b + 1] = held;
    }
    v_tower_count = count;
}

/* ---- pixels ---- */
static inline void add_px(uint32_t *p, int r, int g, int b) {
    uint32_t v = *p;
    int pr = (int)(v & 255) + r, pg = (int)((v >> 8) & 255) + g, pb = (int)((v >> 16) & 255) + b;
    if (pr > 255) pr = 255;
    if (pg > 255) pg = 255;
    if (pb > 255) pb = 255;
    *p = 0xff000000u | ((uint32_t)pb << 16) | ((uint32_t)pg << 8) | (uint32_t)pr;
}

/* keep/256 of what is there, plus a colour: a see-through face */
static inline void veil_px(uint32_t *p, int keep, int r, int g, int b) {
    uint32_t v = *p;
    int pr = (((int)(v & 255) * keep) >> 8) + r, pg = (((int)((v >> 8) & 255) * keep) >> 8) + g,
        pb = (((int)((v >> 16) & 255) * keep) >> 8) + b;
    if (pr > 255) pr = 255;
    if (pg > 255) pg = 255;
    if (pb > 255) pb = 255;
    *p = 0xff000000u | ((uint32_t)pb << 16) | ((uint32_t)pg << 8) | (uint32_t)pr;
}

static void line(uint32_t *fb, int xa, int xb, float x0, float y0, float x1, float y1, const float *col, float i0, float i1,
                 int width) {
    if ((x0 < xa && x1 < xa) || (x0 >= xb && x1 >= xb) || (y0 < 0 && y1 < 0) || (y0 >= VIZ_H && y1 >= VIZ_H)) return;
    float dx = x1 - x0, dy = y1 - y0;
    float longest = fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy);
    if (longest > 20000.0f) return;
    int steps = (int)longest + 1;
    float inv = 1.0f / (float)steps;
    for (int s = 0; s <= steps; s++) {
        float t = (float)s * inv;
        int x = (int)(x0 + dx * t), y = (int)(y0 + dy * t);
        if (x < xa - 4 || x >= xb + 4 || y < -4 || y >= VIZ_H + 4) continue;
        float i = i0 + (i1 - i0) * t;
        int r = (int)(col[0] * i), g = (int)(col[1] * i), b = (int)(col[2] * i);
        for (int oy = 0; oy < width; oy++) {
            int yy = y + oy - width / 2;
            if (yy < 0 || yy >= VIZ_H) continue;
            for (int ox = 0; ox < width; ox++) {
                int xx = x + ox - width / 2;
                if (xx < xa || xx >= xb) continue;
                add_px(fb + (size_t)yy * VIZ_W + xx, r, g, b);
            }
        }
    }
}

static void text2d(uint32_t *fb, int xa, int xb, int x, int y, const char *s, int scale, const float *col, float intensity) {
    int r = (int)(col[0] * intensity), g = (int)(col[1] * intensity), b = (int)(col[2] * intensity);
    for (; *s; s++, x += 6 * scale) {
        if (x + 6 * scale < xa || x >= xb) continue;
        const unsigned char *rows = glyph(*s);
        for (int gy = 0; gy < 7; gy++)
            for (int gx = 0; gx < 5; gx++) {
                if (!((rows[gy] >> (4 - gx)) & 1)) continue;
                for (int oy = 0; oy < scale; oy++) {
                    int yy = y + gy * scale + oy;
                    if (yy < 0 || yy >= VIZ_H) continue;
                    for (int ox = 0; ox < scale; ox++) {
                        int xx = x + gx * scale + ox;
                        if (xx >= xa && xx < xb) add_px(fb + (size_t)yy * VIZ_W + xx, r, g, b);
                    }
                }
            }
    }
}

/* ---- the names on a tower ---- */
static const char *name_at(const viz_input_t *in, int index, int *length) {
    const char *s;
    if (in->file_count > 0) {
        int n = in->file_count;
        s = in->names[((index % n) + n) % n];
    } else {
        s = idle_names[((index % IDLE_COUNT) + IDLE_COUNT) % IDLE_COUNT];
    }
    *length = (int)strlen(s);
    return s;
}


/* ---- the camera's view ---- */
typedef struct {
    float x, y, z, u, v;                /* in the camera's space (z ahead), and where on its face */
} cv_t;
typedef struct {
    float sx, sy, iw, uw, vw;           /* on the screen; 1/z, u/z, v/z */
} sv_t;

static inline cv_t to_camera(v3 p, float u, float v) {
    v3 d = vsub(p, v_cam);
    cv_t c = {vdot(d, v_right), vdot(d, v_up), vdot(d, v_fwd), u, v};
    return c;
}

static inline float fog_at(float z) {
    float fog = clampf(1.0f - (z - v_fog_near) / v_fog_range, 0.0f, 1.0f);
    return fog > 0.85f ? fog : fog * (0.35f + 0.65f * fog / 0.85f);
}

/* a line between two points of the world; what is behind the camera is cut off */
static void line3(uint32_t *fb, int xa, int xb, v3 p0, v3 p1, const float *col, float i0, float i1, int width) {
    cv_t a = to_camera(p0, 0, 0), b = to_camera(p1, 0, 0);
    if (a.z < ZNEAR && b.z < ZNEAR) return;
    if (a.z < ZNEAR) {
        float t = (ZNEAR - a.z) / (b.z - a.z);
        a.x += (b.x - a.x) * t;
        a.y += (b.y - a.y) * t;
        i0 += (i1 - i0) * t;
        a.z = ZNEAR;
    } else if (b.z < ZNEAR) {
        float t = (ZNEAR - b.z) / (a.z - b.z);
        b.x += (a.x - b.x) * t;
        b.y += (a.y - b.y) * t;
        i1 += (i0 - i1) * t;
        b.z = ZNEAR;
    }
    line(fb, xa, xb, CX + FOCAL * a.x / a.z, CY - FOCAL * a.y / a.z, CX + FOCAL * b.x / b.z, CY - FOCAL * b.y / b.z, col, i0, i1, width);
}

/* the part of a polygon in front of the camera; out has room for n + 1 corners */
static int clip_near(const cv_t *in, int n, cv_t *out) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const cv_t *a = &in[i], *b = &in[(i + 1) % n];
        if (a->z >= ZNEAR) out[m++] = *a;
        if ((a->z >= ZNEAR) != (b->z >= ZNEAR)) {
            float t = (ZNEAR - a->z) / (b->z - a->z);
            cv_t c = {a->x + (b->x - a->x) * t, a->y + (b->y - a->y) * t, ZNEAR, a->u + (b->u - a->u) * t, a->v + (b->v - a->v) * t};
            out[m++] = c;
        }
    }
    return m;
}

/* A wall's own colour: faint, and, as the send nears its end, the light inside the tower showing through it */
static inline void body_colour(const tower_t *t, float fog, int *r, int *g, int *b) {
    float body = (0.07f + 0.24f * v_light) * fog, white = 70.0f * v_light * fog;
    *r = (int)(t->col[0] * body + white);
    *g = (int)(t->col[1] * body + white * 0.95f);
    *b = (int)(t->col[2] * body + white * 0.80f);
}

/* what a face is filled with */
enum { FACE_FLAT, FACE_TITLE, FACE_LIST, FACE_TYPED, FACE_RAIN };
typedef struct {
    const viz_input_t *in;
    const tower_t *t;
    int kind;                           /* FACE_FLAT: one colour, see-through (keep, r, g, b) */
    int keep, r, g, b;
    int first_name;
    float row_h, text_gain, letters;    /* a row's height in the world; how many letters fit along the wall */
} face_t;

static inline int positive_mod(int a, int n) {
    int r = a % n;
    return r < 0 ? r + n : r;
}

/* One row of a face with writing on it. u counts letter places along the wall, v the height above
 * the street. The kinds:
 *   FACE_TITLE  the tower's own file name, large, over and over
 *   FACE_LIST   file names in rows that scroll up the wall
 *   FACE_TYPED  file names written across each row, a letter at a time; the newest letter is white
 *               hot and the few before it still glow, like phosphor; a row that is full starts again
 *   FACE_RAIN   columns of letters (the file names, read downwards) with a white head running
 *               down each and a tail fading behind it
 * Where the letters are too small to read they are drawn as blocks, so a far wall keeps its texture.
 * The light (fog, how sharp the letters are) is worked out once for every 16 pixels, and so is the
 * division that perspective needs: u and v run straight across those 16. */
static void span_text(uint32_t *p, int count, float iw, float uw, float vw, float diw, float duw, float dvw, const face_t *f) {
    const tower_t *t = f->t;
    const int kind = f->kind;
    int row = 0x7fffffff, key = 0x7fffffff, bits = 0, length = 1, lead = 0;
    const char *name = " ";
    int cr = 0, cg = 0, cb = 0;                                   /* the colour of the letter the pixel is in */
    float rows = 1.0f / f->row_h, scroll = kind == FACE_LIST ? v_scroll * rows : 0.0f, shift = 0;
    float clock = (float)v_time;
    float typed_rate = 16.0f + 46.0f * clampf(v_activity, 0, 1), typed_cycle = f->letters + 18.0f, typed_at = 0;
    while (count > 0) {
        int run = count < 16 ? count : 16;
        float half = (float)(run - 1) * 0.5f, iwm = iw + diw * half, zm = 1.0f / iwm, um = (uw + duw * half) * zm;
        float fog = fog_at(zm);
        int keep = 256 - (int)(150.0f * (0.35f + 0.65f * fog));  /* what is behind a face shows through, dimmed */
        int br, bg, bb;
        body_colour(t, fog, &br, &bg, &bb);
        /* letters where a pixel is small beside one; blocks where it is small beside a row; nothing beyond */
        float row_px = f->row_h * FOCAL * iwm, along = fabsf((duw - um * diw) * zm);
        float sharp = clampf((row_px / 9.0f - 0.55f) / 1.1f, 0.0f, 1.0f) *
                      clampf((1.0f / 6.0f / (along > 1e-5f ? along : 1e-5f) - 0.45f) / 0.9f, 0.0f, 1.0f);
        float coarse = clampf((row_px - 1.6f) / 2.0f, 0.0f, 1.0f) * clampf((0.7f - along) / 0.4f, 0.0f, 1.0f);
        int letters = sharp >= 0.5f;
        float ink = (letters ? sharp : 0.55f * coarse * (1.0f - sharp)) * f->text_gain;
        count -= run;
        if (ink < 0.02f) {
            for (int i = 0; i < run; i++) veil_px(p++, keep, br, bg, bb);
            iw += diw * (float)run, uw += duw * (float)run, vw += dvw * (float)run;
            continue;
        }
        ink *= 0.34f + 0.40f * fog;
        key = 0x7fffffff;                                       /* the light changed: the letter's colour is worked out again */
        float z0 = 1.0f / iw, z1 = 1.0f / (iw + diw * (float)run), step = 1.0f / (float)run;
        float u = uw * z0, v = vw * z0 * rows + scroll;
        float du = ((uw + duw * (float)run) * z1 - u) * step, dv = ((vw + dvw * (float)run) * z1 * rows + scroll - v) * step;
        iw += diw * (float)run, uw += duw * (float)run, vw += dvw * (float)run;
        for (int i = 0; i < run; i++, p++, u += du, v += dv) {
            int ri = (int)v;
            if (v < 0) ri--;
            int gy = (int)((1.0f - (v - (float)ri)) * 9.0f) - 1;
            if (gy == 7 && kind == FACE_LIST) {                 /* the faint line between two rows of names */
                veil_px(p, keep, br * 2, bg * 2, bb * 2);
                continue;
            }
            if (gy < 0 || gy >= 7) {
                veil_px(p, keep, br, bg, bb);
                continue;
            }
            if (ri != row) {
                row = ri;
                key = 0x7fffffff;
                if (kind == FACE_TITLE) {
                    name = name_at(f->in, t->file, &length);
                    shift = 0.5f;
                } else if (kind == FACE_LIST) {
                    name = name_at(f->in, f->first_name + ri * 5, &length);
                    shift = (float)(h32((uint32_t)ri * 31u + t->lot->seed) % 23u);
                } else if (kind == FACE_TYPED) {
                    name = name_at(f->in, f->first_name + ri * 7, &length);
                    shift = 0;
                    /* where this row's writing has got to */
                    float turn = clock * typed_rate / typed_cycle + hf((uint32_t)ri * 2246822519u + t->lot->seed + (uint32_t)f->first_name);
                    typed_at = (turn - floorf(turn)) * typed_cycle;
                }
            }
            float uu = u + shift;
            int k = (int)(uu * 6.0f);
            if (k != key) {                                     /* another column of a letter, or another letter */
                key = k;
                int ci = k / 6, gx = k - ci * 6;
                float level = 1.0f;
                char c = ' ';
                lead = 0;
                if (uu >= 0 && gx < 5) {
                    if (kind == FACE_RAIN) {
                        uint32_t column = h32((uint32_t)ci * 668265263u + t->lot->seed + (uint32_t)f->first_name);
                        name = name_at(f->in, f->first_name + (int)(column % 61u), &length);
                        int period = 26 + (int)(column >> 8) % 30, tail = 10 + (int)(column >> 16) % 12;
                        float speed = (5.0f + 9.0f * hf(column + 1)) * (0.6f + 1.2f * clampf(v_activity, 0, 1));
                        int behind = positive_mod(ri + (int)(clock * speed) + (int)(column >> 4), period);
                        c = name[positive_mod(-ri, length + 1)];           /* read downwards */
                        if (!c) c = ' ';
                        lead = behind == 0;
                        float fade = 1.0f - (float)behind / (float)tail;
                        level = behind < tail ? 0.30f + 1.5f * fade * fade : 0.16f;
                    } else {
                        int at = positive_mod(ci, length + 3);
                        c = at < length ? name[at] : ' ';
                        if (kind == FACE_TYPED) {
                            float behind = typed_at - (float)ci;
                            if (behind < 0) c = ' ';
                            lead = behind >= 0 && behind < 1.0f;
                            if (behind < 9.0f) level = 1.0f + 1.3f * (1.0f - behind / 9.0f) * (1.0f - behind / 9.0f);
                            if (lead && c == ' ') c = '_';             /* the cursor shows in a gap too */
                        }
                    }
                }
                if (c >= 'a' && c <= 'z') c = (char)(c - 32);
                if (c < 32 || c > 95) c = '.';
                bits = c == ' ' || gx >= 5 ? 0 : letters ? glyph_bits[c - 32][gx] : 0x7f;
                if (bits && !letters && c != '_' && !glyph_bits[c - 32][gx]) bits = 0;      /* a block has the letter's empty columns */
                float lit = ink * level;
                cr = br + (int)(t->col[0] * lit * 0.70f + 45 * lit);
                cg = bg + (int)(t->col[1] * lit * 0.70f + 45 * lit);
                cb = bb + (int)(t->col[2] * lit * 0.70f + 45 * lit);
                if (lead) {                                     /* white hot */
                    int hot = (int)(330.0f * ink);
                    cr += hot, cg += hot, cb += hot;
                }
            }
            if ((bits >> gy) & 1) veil_px(p, keep, cr, cg, cb);
            else if (lead && letters) veil_px(p, keep, br + cr / 6, bg + cg / 6, bb + cb / 6);      /* the newest letter's place glows */
            else veil_px(p, keep, br, bg, bb);
        }
    }
}

/* A flat polygon of the world (its corners in order round it), filled row by row. */
static void fill_face(uint32_t *fb, int xa, int xb, const cv_t *corner, int n, const face_t *f) {
    cv_t cut[8];
    sv_t s[8];
    n = clip_near(corner, n, cut);
    if (n < 3) return;
    float top = 1e9f, bottom = -1e9f, left = 1e9f, right = -1e9f, nearest = 1e9f;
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
        if (cut[i].z < nearest) nearest = cut[i].z;
    }
    if (right < (float)xa || left >= (float)xb || bottom < 0 || top >= VIZ_H) return;
    /* too far for a letter to show anywhere on it: one colour */
    int text = f->kind != FACE_FLAT && f->row_h * FOCAL / nearest > 1.7f;
    int flat_keep = f->keep, fr = f->r, fg = f->g, fbl = f->b;
    if (f->kind != FACE_FLAT && !text) {
        float fog = fog_at(nearest);
        flat_keep = 256 - (int)(150.0f * (0.35f + 0.65f * fog));
        body_colour(f->t, fog, &fr, &fg, &fbl);
    }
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
        uint32_t *p = fb + (size_t)y * VIZ_W + x0;
        if (!text) {
            for (int x = x0; x < x1; x++, p++) veil_px(p, flat_keep, fr, fg, fbl);
            continue;
        }
        float width = r.sx - l.sx, inv = width > 1e-3f ? 1.0f / width : 0.0f;
        float diw = (r.iw - l.iw) * inv, duw = (r.uw - l.uw) * inv, dvw = (r.vw - l.vw) * inv;
        float at = (float)x0 + 0.5f - l.sx;
        span_text(p, x1 - x0, l.iw + diw * at, l.uw + duw * at, l.vw + dvw * at, diw, duw, dvw, f);
    }
}

/* A tower: its roof, then the walls that face the camera, then its bright edges. */
static void tower_draw(uint32_t *fb, const viz_input_t *in, const tower_t *t, int xa, int xb) {
    const lot_t *lot = t->lot;
    v3 foot[4], head[4];
    for (int i = 0; i < 4; i++) {
        foot[i] = vmul(lot->base[i], PLANET_R);
        head[i] = vmul(lot->base[i], PLANET_R + t->h);
    }
    if (v_light > 0.02f) {                                              /* 0.12: the light inside it, up its middle */
        static const float warm[3] = {255, 236, 190};
        v3 low = vmul(lot->n, PLANET_R), high = vmul(lot->n, PLANET_R + t->h), to = vsub(high, v_cam);
        float far = sqrtf(vdot(to, to)), lit = (0.15f + 1.2f * v_light) * fog_at(far);
        line3(fb, xa, xb, low, high, warm, lit * 0.6f, lit, far < 90 ? 5 : far < 260 ? 3 : 2);
    }
    if (vdot(v_cam, lot->n) > vdot(head[0], lot->n)) {                 /* the camera is above its roof */
        cv_t c[4];
        float zmean = 0;
        for (int i = 0; i < 4; i++) {
            c[i] = to_camera(head[i], 0, 0);
            zmean += c[i].z * 0.25f;
        }
        float k = (0.16f + 0.5f * v_light) * fog_at(zmean < ZNEAR ? ZNEAR : zmean);
        face_t f = {in, t, FACE_FLAT, 170, (int)(t->col[0] * k), (int)(t->col[1] * k), (int)(t->col[2] * k), 0, 0, 0, 0};
        fill_face(fb, xa, xb, c, 4, &f);
    }
    for (int w = 0; w < 4; w++) {
        v3 a = foot[w], b = foot[(w + 1) & 3], a_top = head[w], b_top = head[(w + 1) & 3];
        /* the wall lies in the plane through the planet's centre and its two feet */
        v3 normal = vcross(a, b);
        if (vdot(normal, lot->n) > 0) normal = vmul(normal, -1.0f);    /* pointing out of the tower */
        if (vdot(v_cam, normal) <= 0) continue;                         /* seen from behind */
        /* its names read from left to right for someone outside with the sky above */
        if (vdot(vsub(b, a), vcross(lot->n, normal)) < 0) {
            v3 swap = a;
            a = b, b = swap;
            swap = a_top, a_top = b_top, b_top = swap;
        }
        v3 along = vsub(b, a);
        float length = sqrtf(vdot(along, along));
        /* what is written on it: of 20 walls, 3 the tower's name, 4 a scrolling list, 7 typed rows, 6 rain */
        static const float letter_w[5] = {0, 1.25f, 0.55f, 0.55f, 0.80f}, row_h[5] = {0, 2.8f, 1.1f, 1.1f, 1.05f},
                           gains[5] = {0, 0.75f, 1.0f, 1.0f, 1.0f};
        uint32_t pick = h32(lot->seed + (uint32_t)w * 17u) % 20u;
        int kind = pick < 3 ? FACE_TITLE : pick < 7 ? FACE_LIST : pick < 14 ? FACE_TYPED : FACE_RAIN;
        float letters = length / letter_w[kind];
        cv_t c[4] = {to_camera(a, 0, 0), to_camera(b, letters, 0), to_camera(b_top, letters, t->h), to_camera(a_top, 0, t->h)};
        face_t f = {in, t, kind, 0, 0, 0, 0, (int)(lot->seed % 97u) + w * 11, row_h[kind], gains[kind], letters};
        fill_face(fb, xa, xb, c, 4, &f);
        /* its edges, bright: the top, the foot, the two uprights */
        float fa = fog_at(c[0].z < ZNEAR ? ZNEAR : c[0].z), fb_ = fog_at(c[1].z < ZNEAR ? ZNEAR : c[1].z);
        float ia = 0.80f * fa * fa + 0.04f, ib = 0.80f * fb_ * fb_ + 0.04f;
        int wide = (c[0].z < 130 || c[1].z < 130) ? 2 : 1;
        line3(fb, xa, xb, a_top, b_top, t->col, ia, ib, wide);
        line3(fb, xa, xb, a, b, t->col, ia * 0.5f, ib * 0.5f, 1);
        line3(fb, xa, xb, a, a_top, t->col, ia, ia, wide);
        line3(fb, xa, xb, b, b_top, t->col, ib, ib, wide);
    }
}

static void stars(uint32_t *fb, int xa, int xb) {
    for (int s = 0; s < NSTAR; s++) {
        float z = vdot(v_star[s].d, v_fwd);
        if (z < 0.2f) continue;
        float sx = CX + FOCAL * vdot(v_star[s].d, v_right) / z, sy = CY - FOCAL * vdot(v_star[s].d, v_up) / z;
        int x = (int)sx, y = (int)sy;
        if (x < xa - 2 || x >= xb + 2 || y < 1 || y >= VIZ_H - 1) continue;
        uint32_t seed = v_star[s].seed;
        float twinkle = 0.78f + 0.22f * sinf((float)v_time * (1.3f + 2.4f * hf(seed)) + (float)(seed & 1023u));
        float m = v_star[s].mag * twinkle;
        /* most are white, some blue, some warm */
        int tint = (int)(seed >> 10) % 10;
        float r = tint == 0 ? 0.70f : 1.0f, g = tint == 0 ? 0.82f : tint == 1 ? 0.86f : 1.0f, b = tint == 1 ? 0.62f : 1.0f;
        int cr = (int)(255 * m * r), cg = (int)(255 * m * g), cb = (int)(255 * m * b);
        if (x >= xa && x < xb) add_px(fb + (size_t)y * VIZ_W + x, cr, cg, cb);
        if (v_star[s].mag > 0.3f && x + 1 >= xa && x + 1 < xb) add_px(fb + (size_t)y * VIZ_W + x + 1, cr / 2, cg / 2, cb / 2);
        if (v_star[s].mag > 0.5f) {                             /* a bright one: a small cross */
            for (int d = -1; d <= 1; d += 2) {
                if (x + d >= xa && x + d < xb) add_px(fb + (size_t)y * VIZ_W + x + d, cr / 3, cg / 3, cb / 3);
                if (x >= xa && x < xb) add_px(fb + (size_t)(y + d) * VIZ_W + x, cr / 3, cg / 3, cb / 3);
            }
        }
    }
}

/* in the world, beyond the horizon: the planet and the city are drawn over them */
static void fireworks(uint32_t *fb, int xa, int xb) {
    for (int n = 0; n < MAX_BURSTS; n++) {
        if (v_burst[n].live != 1) continue;
        float age = v_burst[n].age, scale = v_burst[n].scale;
        const float *one = streak_colours[v_burst[n].seed % 8u], *two = streak_colours[(v_burst[n].seed >> 8) % 8u];
        if (age < 0) {                                          /* the rocket, on its way up */
            float done = 1.0f + age / BURST_RISE, was = done - 0.22f < 0 ? 0 : done - 0.22f;
            done = 1 - (1 - done) * (1 - done);
            was = 1 - (1 - was) * (1 - was);
            v3 way = vsub(v_burst[n].at, v_burst[n].foot);
            static const float white[3] = {255, 240, 200};
            line3(fb, xa, xb, vadd(v_burst[n].foot, vmul(way, done)), vadd(v_burst[n].foot, vmul(way, was)), white, 1.0f, 0.0f, 2);
            continue;
        }
        float life = 1.0f - age / BURST_LIFE;
        int sparks = 150;
        float past = age > 0.16f ? age - 0.16f : 0.0f;          /* each spark trails where it was a moment ago */
        for (int s = 0; s < sparks; s++) {
            uint32_t k = v_burst[n].seed + (uint32_t)s * 7919u;
            float z = hf(k) * 2 - 1, a = hf(k + 3) * 6.2832f, r = sqrtf(1 - z * z);
            v3 d = vec(r * cosf(a), z, r * sinf(a));
            float speed = (70.0f + 190.0f * hf(k + 1)) * scale;
            float far_now = speed * (1.0f - expf(-2.4f * age)) / 2.4f, far_past = speed * (1.0f - expf(-2.4f * past)) / 2.4f;
            float bright = life * (0.9f + 0.9f * hf(k + 2));
            if (age < 0.18f) bright += (0.18f - age) * 12.0f;      /* the flash as it bursts */
            v3 now = vadd(v_burst[n].at, vsub(vmul(d, far_now), vmul(v_burst[n].up, 5.0f * scale * age * age)));
            v3 then = vadd(v_burst[n].at, vsub(vmul(d, far_past), vmul(v_burst[n].up, 5.0f * scale * past * past)));
            line3(fb, xa, xb, now, then, s & 1 ? one : two, bright, bright * 0.25f, 3);
        }
    }
}

/* 0.12: the send is whole. The light leaves every tower through its roof and flies out from the planet. */
static void starburst(uint32_t *fb, int xa, int xb) {
    if (f_age < 0) return;
    float head = 2600.0f * (1.0f - expf(-2.0f * f_age)), behind = f_age > 0.55f ? f_age - 0.55f : 0.0f;
    float tail = 2600.0f * (1.0f - expf(-2.0f * behind));
    float bright = 2.0f * expf(-0.75f * f_age) * clampf((FINALE_LIFE - f_age) / 1.2f, 0, 1);
    for (int n = 0; n < v_tower_count; n++) {
        const tower_t *t = &v_tower[n];
        float col[3];
        for (int i = 0; i < 3; i++) col[i] = t->col[i] * 0.45f + 255.0f * 0.55f;
        float top = PLANET_R + t->h, each = 0.75f + 0.5f * hf(t->lot->seed + 5151u);       /* no two the same length */
        v3 from = vmul(t->lot->n, top + tail * each), to = vmul(t->lot->n, top + head * each);
        line3(fb, xa, xb, to, from, col, bright, bright * 0.12f, v_alt < 200 ? 4 : 3);
    }
}

#include "datapede.inc"                 /* 0.34: the game: its rules, its camera, its bikes and trails, its writing */

void viz_render(uint32_t *fb, const viz_input_t *in, int xa, int xb) {
    static const float ground_base[3] = {3, 5, 12};
    short ground_a[VIZ_H], ground_b[VIZ_H];                 /* the planet's columns in every row of this strip */
    if (xa < 0) xa = 0;
    if (xb > VIZ_W) xb = VIZ_W;
    /* the sky: black, with the planet's air lit in the city's colour round its edge. A pixel
     * looks along (px, py, FOCAL); the planet's centre is at c, both in the camera's space. */
    float glow = 0.10f + 0.30f * clampf(v_activity, 0, 1) + 0.25f * v_cache + 0.35f * v_inner * v_inner;
    if (f_age >= 0) glow += 1.6f * expf(-1.4f * f_age);        /* the air lights up with the starburst */
    v3 c = vec(-vdot(v_cam, v_right), -vdot(v_cam, v_up), -vdot(v_cam, v_fwd));
    float cc = vdot(v_cam, v_cam), r2 = PLANET_R * PLANET_R, k = cc - r2, inv_r2 = 1.0f / r2;
    for (int y = 0; y < VIZ_H; y++) {
        float py = CY - ((float)y + 0.5f), base = py * c.y + FOCAL * c.z, e = py * py + FOCAL * FOCAL;
        uint32_t *p = fb + (size_t)y * VIZ_W + xa;
        int first = xb, last = xa;
        for (int x = xa; x < xb; x++, p++) {
            float px = (float)x + 0.5f - CX, b = px * c.x + base, dd = px * px + e;
            if (b > 0 && b * b >= k * dd) {                    /* this pixel sees the planet */
                if (x < first) first = x;
                last = x + 1;
                continue;
            }
            /* how far from the planet's edge the pixel's line of sight passes */
            float q = b > 0 ? cc - b * b / dd : cc + 8.0f * b * b / dd;
            float t = 1.0f + 6.0f * (q - r2) * inv_r2;
            float g = glow / (t * t);
            int r = (int)(v_col[0] * g * 0.5f), gg = (int)(v_col[1] * g * 0.5f), bl = (int)(v_col[2] * g * 0.6f + 4 + 14 * g);
            *p = 0xff000000u | ((uint32_t)(bl > 255 ? 255 : bl) << 16) | ((uint32_t)(gg > 255 ? 255 : gg) << 8) | (uint32_t)(r > 255 ? 255 : r);
        }
        ground_a[y] = (short)first;
        ground_b[y] = (short)last;
    }
    stars(fb, xa, xb);
    fireworks(fb, xa, xb);
    /* the towers whose feet are over the horizon, the farthest first: the planet hides their lower parts */
    for (int n = 0; n < v_tower_count; n++)
        if (v_tower[n].beyond) tower_draw(fb, in, &v_tower[n], xa, xb);
    /* the ground: dark, lighter towards the planet's edge */
    for (int y = 0; y < VIZ_H; y++) {
        if (ground_a[y] >= ground_b[y]) continue;
        float py = CY - ((float)y + 0.5f), base = py * c.y + FOCAL * c.z, e = py * py + FOCAL * FOCAL;
        uint32_t *p = fb + (size_t)y * VIZ_W + ground_a[y];
        for (int x = ground_a[y]; x < ground_b[y]; x++, p++) {
            float px = (float)x + 0.5f - CX, b = px * c.x + base, dd = px * px + e;
            float rim = (cc - b * b / dd) * inv_r2;
            rim = rim < 0 ? 0 : rim > 1 ? 1 : rim;
            float rim2 = rim * rim, g = 0.012f + (0.03f + 0.20f * glow) * rim2 * rim2 * rim2;
            int r = (int)(ground_base[0] + v_col[0] * g), gg = (int)(ground_base[1] + v_col[1] * g), bl = (int)(ground_base[2] + v_col[2] * g);
            *p = 0xff000000u | ((uint32_t)(bl > 255 ? 255 : bl) << 16) | ((uint32_t)(gg > 255 ? 255 : gg) << 8) | (uint32_t)(r > 255 ? 255 : r);
        }
    }
    float see = PLANET_R / (PLANET_R + v_alt);
    /* the circuit on the ground, this side of the horizon: every track glows, and pulses run along it */
    {
        static const float violet[3] = {190, 120, 255};
        float track[3], run = (float)v_time * (0.22f + 0.9f * clampf(v_activity, 0, 1)), breath = 0.85f + 0.15f * sinf((float)v_time * 1.7f);
        for (int i = 0; i < 3; i++) track[i] = violet[i] * 0.85f + v_col[i] * 0.15f;
        for (int n = 0; n < v_trace_count; n++) {
            const trace_t *t = &v_trace[n];
            if (vdot(t->a, v_sub) < see) continue;
            v3 pa = vmul(t->a, PLANET_R), pb = vmul(t->b, PLANET_R), to = vsub(pa, v_cam);
            float far = sqrtf(vdot(to, to)), fog = fog_at(far);
            float wa = t->s0 / 150.0f - run + t->phase, wb = t->s1 / 150.0f - run + t->phase;
            wa -= floorf(wa), wb -= floorf(wb);
            if (wb < wa && t->s1 > t->s0) wa = 0;               /* a pulse's head is inside this piece */
            wa *= wa, wb *= wb;
            float ia = fog * fog * breath * (0.30f + 1.3f * wa * wa * wa), ib = fog * fog * breath * (0.30f + 1.3f * wb * wb * wb);
            int wide = far < 45 ? 5 : far < 100 ? 4 : far < 200 ? 3 : far < 500 ? 2 : 1;
            if (wide > 2) ia *= 0.55f, ib *= 0.55f;              /* a wide line is drawn over itself */
            line3(fb, xa, xb, pa, pb, track, ia, ib, wide);
        }
    }
    /* the streets: the kerb round every lot this side of the horizon */
    for (int l = 0; l < v_lot_count; l++) {
        const lot_t *lot = &v_lot[l];
        if (vdot(lot->n, v_sub) < see - 0.10f) continue;
        for (int i = 0; i < 4; i++) {
            v3 a = lot->kerb[i], b = lot->kerb[(i + 1) & 3], m = vnorm(vadd(a, b));
            if (vdot(m, v_sub) < see) continue;
            v3 pa = vmul(a, PLANET_R), pm = vmul(m, PLANET_R), pb = vmul(b, PLANET_R);
            float da = fog_at(sqrtf(vdot(vsub(pa, v_cam), vsub(pa, v_cam)))), dm = fog_at(sqrtf(vdot(vsub(pm, v_cam), vsub(pm, v_cam)))),
                  db = fog_at(sqrtf(vdot(vsub(pb, v_cam), vsub(pb, v_cam))));
            int wide = v_alt < 60 && vdot(vsub(pm, v_cam), vsub(pm, v_cam)) < 90.0f * 90.0f ? 2 : 1;
            line3(fb, xa, xb, pa, pm, v_col, 0.4f * da * da, 0.4f * dm * dm, wide);
            line3(fb, xa, xb, pm, pb, v_col, 0.4f * dm * dm, 0.4f * db * db, wide);
        }
    }
    /* the towers this side of the horizon, the farthest first */
    for (int n = 0; n < v_tower_count; n++)
        if (!v_tower[n].beyond) tower_draw(fb, in, &v_tower[n], xa, xb);
    /* the streaks: as many, and as bright, as there is data arriving */
    int shown = 40 + (int)((NSTREAK - 40) * clampf(v_activity, 0, 1));
    for (int s = 0; s < shown; s++) {
        float reach = v_streak[s].len * (0.6f + 1.1f * clampf(v_activity, 0, 1)) * (v_streak[s].v > 0 ? -1.0f : 1.0f);
        v3 p[3];
        for (int i = 0; i < 3; i++) {                           /* its head, its middle, its tail: it bends with the street */
            float along = v_streak[s].pos + reach * (float)i * 0.5f, lam, phi;
            if (v_streak[s].axis) {
                float ring = ring_phi(v_streak[s].street);
                phi = ring + v_streak[s].off / PLANET_R;
                lam = along / (PLANET_R * cosf(ring));
            } else {
                phi = along / PLANET_R;
                lam = (float)v_streak[s].street * LAM_STEP + v_streak[s].off / (PLANET_R * cosf(phi));
            }
            p[i] = vmul(dir_at(lam, phi), PLANET_R + v_streak[s].y);
        }
        if (vdot(p[0], v_sub) < see * (PLANET_R + v_streak[s].y)) continue;      /* over the horizon */
        v3 to = vsub(p[0], v_cam);
        float far = sqrtf(vdot(to, to));
        float bright = (0.60f + 1.00f * clampf(v_activity, 0, 1)) * (0.30f + 0.70f * fog_at(far));
        int w = far < 60 ? 4 : far < 160 ? 3 : far < 420 ? 2 : v_alt > 300 ? 2 : 1;
        line3(fb, xa, xb, p[0], p[1], streak_colours[v_streak[s].colour], bright, bright * 0.5f, w);
        line3(fb, xa, xb, p[1], p[2], streak_colours[v_streak[s].colour], bright * 0.5f, 0.0f, w);
    }
    dp_render(fb, xa, xb);              /* 0.34: Datapede's trails and bikes */
    starburst(fb, xa, xb);
    /* 0.40: single-row status along the bottom */
    {
        char text[512];
        int at = snprintf(text, sizeof(text), "PROSPERO   %d MB/S IN   %d MB/S TO DRIVE   %.1f GB MEMORY   %d CONN",
                          (int)(in->rate + 0.5f), (int)(in->written + 0.5f), (double)in->cache_mb / 1024.0, in->connections);
        /* append link names inline */
        int count = in->link_count < 0 ? 0 : in->link_count > VIZ_LINKS ? VIZ_LINKS : in->link_count;
        for (int l = 0; l < count && at < (int)sizeof(text) - 80; l++) {
            at += snprintf(text + at, sizeof(text) - (size_t)at, "   %s", in->links[l]);
        }
        int width = (int)strlen(text) * 12;
        int x = (int)((VIZ_W - width) * (0.5f + 0.45f * sinf((float)v_time * 0.05f)));
        int y = VIZ_H - 50 + (int)(12.0f * sinf((float)v_time * 0.08f));
        text2d(fb, xa, xb, x, y, text, 2, v_col, 0.85f);
        dp_hud(fb, xa, xb, x, y - 32);
    }
}

/* ---- the glow: the frame at an eighth of its size, blurred, added back ---- */
#define GW (VIZ_W / 8)
#define GH (VIZ_H / 8)
static unsigned short glow_map[GH][GW][3];

void viz_glow_prepare(const uint32_t *fb) {
    static unsigned short tmp[GH][GW][3];
    for (int gy = 0; gy < GH; gy++)
        for (int gx = 0; gx < GW; gx++) {
            unsigned r = 0, g = 0, b = 0;
            for (int y = 0; y < 8; y += 2) {                 /* every second pixel is enough for a blur */
                const uint32_t *p = fb + (size_t)(gy * 8 + y) * VIZ_W + gx * 8;
                for (int x = 0; x < 8; x += 2) {
                    uint32_t v = p[x];
                    r += v & 255;
                    g += (v >> 8) & 255;
                    b += (v >> 16) & 255;
                }
            }
            glow_map[gy][gx][0] = (unsigned short)(r / 16);
            glow_map[gy][gx][1] = (unsigned short)(g / 16);
            glow_map[gy][gx][2] = (unsigned short)(b / 16);
        }
    for (int pass = 0; pass < 2; pass++) {
        for (int y = 0; y < GH; y++)
            for (int x = 0; x < GW; x++)
                for (int c = 0; c < 3; c++) {
                    unsigned sum = 0;
                    for (int d = -3; d <= 3; d++) {
                        int xx = x + d < 0 ? 0 : x + d >= GW ? GW - 1 : x + d;
                        sum += glow_map[y][xx][c];
                    }
                    tmp[y][x][c] = (unsigned short)(sum / 7);
                }
        for (int y = 0; y < GH; y++)
            for (int x = 0; x < GW; x++)
                for (int c = 0; c < 3; c++) {
                    unsigned sum = 0;
                    for (int d = -3; d <= 3; d++) {
                        int yy = y + d < 0 ? 0 : y + d >= GH ? GH - 1 : y + d;
                        sum += tmp[yy][x][c];
                    }
                    glow_map[y][x][c] = (unsigned short)(sum / 7);
                }
    }
}

void viz_glow_add(uint32_t *fb, int xa, int xb) {
    for (int y = 0; y < VIZ_H; y++) {
        int fy = y * 32 - 112;                               /* in 1/256ths of a glow cell */
        if (fy < 0) fy = 0;
        int gy = fy >> 8, wy = fy & 255;
        if (gy >= GH - 1) { gy = GH - 2; wy = 256; }
        uint32_t *p = fb + (size_t)y * VIZ_W + xa;
        for (int x = xa; x < xb; x++, p++) {
            int fx = x * 32 - 112;
            if (fx < 0) fx = 0;
            int gx = fx >> 8, wx = fx & 255;
            if (gx >= GW - 1) { gx = GW - 2; wx = 256; }
            int add[3];
            for (int c = 0; c < 3; c++) {
                int top = glow_map[gy][gx][c] * (256 - wx) + glow_map[gy][gx + 1][c] * wx;
                int bot = glow_map[gy + 1][gx][c] * (256 - wx) + glow_map[gy + 1][gx + 1][c] * wx;
                add[c] = (((top >> 8) * (256 - wy) + (bot >> 8) * wy) >> 8) * 9 / 8;
            }
            add_px(p, add[0], add[1], add[2]);
        }
    }
}
