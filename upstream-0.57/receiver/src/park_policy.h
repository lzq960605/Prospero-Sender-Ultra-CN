/* park_policy.h (receiver app 0.44): when the USB lanes are parked. Plain C, no system calls:
 * tests/test_park_policy.c runs it on the PC.
 *
 * "Away" is the app minimised (the system's isInBackgroundExecution), or covered by the system's menu
 * (isSystemUiOverlaid) when on_overlay is set. That is where another app can be started from, and an app
 * starting while this one holds USB transfers is what has brought the console down.
 *
 *   mode PARK_IDLE (default): away and no data for idle_ms and no stream install open -> park.
 *                             Away during a transfer: the lanes stay up until it has been idle.
 *   mode PARK_ALWAYS:         away -> park at once, a transfer in progress is cut.
 *   mode PARK_NEVER:          never (0.43's behaviour).
 * Back in front (not away for unpark_ms) -> unpark; the lanes open their adapters again.
 */
#ifndef PARK_POLICY_H
#define PARK_POLICY_H
#include <stdint.h>

enum { PARK_NEVER = 0, PARK_IDLE = 1, PARK_ALWAYS = 2 };
enum { PARK_EV_NONE = 0, PARK_EV_PARKED = 1, PARK_EV_UNPARKED = 2, PARK_EV_HELD = 3 };

typedef struct {
    int mode;
    int on_overlay;
    unsigned idle_ms;      /* no data for this long counts as idle */
    unsigned unpark_ms;    /* in front again for this long before the lanes come back */
} park_conf_t;

typedef struct {
    int init, parked, held_said;
    uint64_t last_bytes, last_change_ms, front_since_ms;
} park_state_t;

static inline void park_conf_default(park_conf_t *c)
{
    c->mode = PARK_IDLE;
    c->on_overlay = 1;
    c->idle_ms = 250;   /* park within 250ms of PS button when idle, before Close Game can race USB DMA */
    c->unpark_ms = 300;
}

/* One step. bytes: everything received so far (any growing count); stream_busy: a stream install is open.
 * Returns what happened; s->parked is the state to apply. */
static inline int park_step(park_state_t *s, const park_conf_t *c, uint64_t now_ms, int ui_overlaid, int in_background,
                            uint64_t bytes, int stream_busy)
{
    if (!s->init) {
        s->init = 1;
        s->last_bytes = bytes;
        s->last_change_ms = now_ms;
    }
    if (bytes != s->last_bytes) {
        s->last_bytes = bytes;
        s->last_change_ms = now_ms;
    }
    int idle = !stream_busy && now_ms - s->last_change_ms >= c->idle_ms;
    int away = in_background || (ui_overlaid && c->on_overlay);

    if (!s->parked) {
        if (!away) {
            s->held_said = 0;
            return PARK_EV_NONE;
        }
        if (c->mode == PARK_NEVER)
            return PARK_EV_NONE;
        if (c->mode == PARK_ALWAYS || idle) {
            s->parked = 1;
            s->front_since_ms = 0;
            s->held_said = 0;
            return PARK_EV_PARKED;
        }
        if (!s->held_said) {
            s->held_said = 1;
            return PARK_EV_HELD;
        }
        return PARK_EV_NONE;
    }
    if (away) {
        s->front_since_ms = 0;
        return PARK_EV_NONE;
    }
    if (!s->front_since_ms)
        s->front_since_ms = now_ms ? now_ms : 1;
    if (now_ms - s->front_since_ms >= c->unpark_ms) {
        s->parked = 0;
        s->front_since_ms = 0;
        return PARK_EV_UNPARKED;
    }
    return PARK_EV_NONE;
}
#endif
