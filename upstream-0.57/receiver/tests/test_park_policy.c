/* test_park_policy.c (0.44): the lane-parking rules, on the PC.
 * cd ~/ps5-build/receiver-app-0.44 && gcc -std=gnu11 -Wall -Wextra -o /tmp/test_park_policy tests/test_park_policy.c && /tmp/test_park_policy */
#include <stdio.h>
#include "../src/park_policy.h"

static int fails, checks;
#define CHECK(c, what) do { checks++; if (!(c)) { fails++; printf("FAIL: %s (line %d)\n", what, __LINE__); } } while (0)

int main(void)
{
    park_conf_t c;
    park_state_t s = {0};
    park_conf_default(&c);
    uint64_t t = 1000, bytes = 0;

    /* in front, idle: nothing */
    for (int i = 0; i < 200; i++, t += 20) CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_NONE, "front idle");
    CHECK(!s.parked, "not parked in front");
    /* the system menu comes up while idle: parked at once */
    CHECK(park_step(&s, &c, t, 1, 0, bytes, 0) == PARK_EV_PARKED && s.parked, "overlay while idle parks");
    t += 20;
    /* menu to home screen: stays parked, no second event */
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_NONE && s.parked, "background keeps it parked");
    t += 5000;
    /* back in front: not before unpark_ms */
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_NONE && s.parked, "front: waits unpark_ms");
    t += 100;
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_NONE && s.parked, "front 100 ms: still parked");
    t += 250;
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_UNPARKED && !s.parked, "front 350 ms: unparked");
    /* a flicker to the front does not unpark */
    t += 5000;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_PARKED, "background again parks");
    t += 20;
    park_step(&s, &c, t, 0, 0, bytes, 0);
    t += 100;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_NONE && s.parked, "front for 100 ms then away: parked");
    t += 400;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_NONE && s.parked, "still away: parked");
    t += 20;
    park_step(&s, &c, t, 0, 0, bytes, 0);
    t += 400;
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_UNPARKED, "front for good: unparked");

    /* minimised during a transfer: park after the configured idle interval */
    int held = 0;
    for (int i = 0; i < 300; i++, t += 20) {
        bytes += 1000000;
        int ev = park_step(&s, &c, t, 0, 1, bytes, 0);
        held += ev == PARK_EV_HELD;
        CHECK(ev != PARK_EV_PARKED, "no park while data comes");
    }
    CHECK(held == 1 && !s.parked, "held said once");
    int parked_at = -1;
    for (int i = 0; i < 200 && parked_at < 0; i++, t += 20)
        if (park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_PARKED) parked_at = i * 20;
    CHECK(parked_at >= (int)c.idle_ms - 20 && parked_at <= (int)c.idle_ms + 20,
          "parked after the configured idle interval");
    t += 1000;
    park_step(&s, &c, t, 0, 0, bytes, 0);
    t += 400;
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_UNPARKED, "front again");

    /* a stream install open counts as busy even with no data moving */
    t += 10000;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 1) == PARK_EV_HELD && !s.parked, "stream open: held");
    t += 10000;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 0) == PARK_EV_PARKED, "stream closed: parked");
    t += 20;
    park_step(&s, &c, t, 0, 0, bytes, 0);
    t += 400;
    park_step(&s, &c, t, 0, 0, bytes, 0);

    /* always: cut a transfer */
    c.mode = PARK_ALWAYS;
    bytes += 5;
    t += 20;
    CHECK(park_step(&s, &c, t, 0, 1, bytes, 1) == PARK_EV_PARKED, "always: parks during a transfer");
    t += 20;
    park_step(&s, &c, t, 0, 0, bytes, 0);
    t += 400;
    CHECK(park_step(&s, &c, t, 0, 0, bytes, 0) == PARK_EV_UNPARKED, "always: back");

    /* never */
    c.mode = PARK_NEVER;
    t += 10000;
    CHECK(park_step(&s, &c, t, 1, 1, bytes, 0) == PARK_EV_NONE && !s.parked, "never: nothing");

    /* overlay off: only the background counts */
    c.mode = PARK_IDLE;
    c.on_overlay = 0;
    t += 10000;
    CHECK(park_step(&s, &c, t, 1, 0, bytes, 0) == PARK_EV_NONE && !s.parked, "overlay ignored when off");
    CHECK(park_step(&s, &c, t, 1, 1, bytes, 0) == PARK_EV_PARKED, "background parks");

    printf("%d checks, %d failed\n", checks, fails);
    puts(fails ? "FAILED" : "ALL CHECKS PASSED");
    return fails ? 1 : 0;
}
