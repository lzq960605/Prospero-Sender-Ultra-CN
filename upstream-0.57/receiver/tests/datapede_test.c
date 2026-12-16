/* Prospero Receiver App 0.34: Datapede's rules, checked on the PC without a PS5 or a screen.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *   cd ~/ps5-build/receiver-app-0.34 && gcc -O2 -Wall -DDATAPEDE_TEST -Isrc -o /tmp/datapede_test tests/datapede_test.c src/viz.c -lm && /tmp/datapede_test
 * Plays whole rounds with every number of CPU bikes (the player's bike ridden by the CPU's rules)
 * and checks that each one ends, that the menu and the ways out work, and that "right" is right. */
#include "viz.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void dp_test_autopilot(int on);
int dp_test_state(void);
int dp_test_result(void);
int dp_test_alive(void);
int dp_test_ground(int p);
int dp_test_bike(int p, int *m, int *k, int *heading, float *t);
float dp_test_screen_x(float ahead_by, float right_by);

static viz_input_t in;
static int failed;
static void check(int ok, const char *what) {
    if (!ok) failed++, printf("FAILED: %s\n", what);
}
static void frame(uint32_t buttons, float lx) {
    viz_pad_t pad;
    memset(&pad, 0, sizeof(pad));
    pad.present = 1, pad.buttons = buttons, pad.lx = lx;
    viz_pad(&pad);
    viz_advance(&in, 1 / 30.0);
}
static void wait_frames(int n) {
    for (int i = 0; i < n; i++) frame(0, 0);
}

int main(void) {
    in.cache_max_mb = 10000;
    for (int i = 0; i < 30; i++) viz_advance(&in, 1 / 30.0);       /* no controller: nothing */
    check(dp_test_state() == 0 && !viz_game_on(), "off without a controller");
    wait_frames(10);
    frame(VIZ_PAD_CIRCLE, 0), frame(0, 0);
    check(dp_test_state() == 0, "O does not open it");
    frame(VIZ_PAD_CROSS, 0), frame(0, 0);
    check(dp_test_state() == 1, "X opens the menu");
    frame(VIZ_PAD_CIRCLE, 0), frame(0, 0);
    check(dp_test_state() == 0, "O closes the menu");
    frame(VIZ_PAD_CROSS, 0), frame(0, 0);
    for (int i = 0; i < 46 * 30; i++) viz_advance(&in, 1 / 30.0);  /* the controller goes away */
    check(dp_test_state() == 0, "the menu closes when the controller is gone");
    frame(VIZ_PAD_CROSS, 0);
    wait_frames(46 * 30);
    check(dp_test_state() == 0, "the menu closes when nothing is pressed for 45 s");

    /* right is right: a place ahead and to the right of the bike is right of the screen's middle */
    frame(VIZ_PAD_CROSS, 0), frame(0, 0), frame(VIZ_PAD_CROSS, 0);
    check(dp_test_state() == 2 && viz_game_on(), "X in the menu starts the countdown");
    wait_frames(60);
    check(dp_test_screen_x(30, 8) > VIZ_W / 2 + 20 && dp_test_screen_x(30, -8) < VIZ_W / 2 - 20, "a right turn is to the screen's right");
    wait_frames(40);
    check(dp_test_state() == 3, "the round starts after 3 s");
    /* a turn asked for with the stick is taken at the next crossing */
    int m, k, h, h0;
    float t;
    dp_test_bike(0, &m, &k, &h0, &t);
    for (int i = 0; i < 20; i++) frame(0, 1.0f);
    for (int i = 0; i < 200 && (dp_test_bike(0, &m, &k, &h, &t), h == h0); i++) frame(0, 0);
    check(h == ((h0 + 3) & 3), "stick right: the bike turns right at the next crossing");
    frame(VIZ_PAD_OPTIONS, 0), frame(0, 0);
    check(dp_test_state() == 0 && !viz_game_on(), "OPTIONS leaves the round");

    /* whole rounds */
    dp_test_autopilot(1);
    int rounds = 0, results[5] = {0}, longest = 0;
    double total = 0;
    for (int cpus = 1; cpus <= 11; cpus++) {
        frame(VIZ_PAD_CROSS, 0), frame(0, 0);                       /* the menu; set how many (it starts at what it was) */
        for (int i = 0; i < 12; i++) frame(VIZ_PAD_LEFT, 0), frame(0, 0);
        for (int i = 1; i < cpus; i++) frame(VIZ_PAD_RIGHT, 0), frame(0, 0);
        frame(VIZ_PAD_CROSS, 0), frame(0, 0);
        for (int round = 0; round < 25; round++) {
            int frames = 0;
            while (dp_test_state() != 4 && frames < 30 * 900) {
                frame(frames % 60 == 0 ? VIZ_PAD_UP : 0, 0);        /* something pressed now and then: somebody is there */
                frames++;
                for (int p = 0; p <= cpus; p++) {
                    dp_test_bike(p, &m, &k, &h, &t);
                    if (k < -4 || k > 4 || m < 0 || m >= 36 || h < 0 || h > 3 || t < 0 || t > 1.0f) check(0, "a bike left the grid"), frames = 1 << 30;
                }
            }
            check(dp_test_state() == 4, "a round ended within 15 minutes");
            check(dp_test_alive() == cpus + 1 || dp_test_result() != 0, "a result when it ended");
            if (dp_test_result() == 1) check(dp_test_alive() == 1, "won: nobody else is running");
            rounds++, results[dp_test_result() % 5]++, total += frames / 30.0;
            if (frames > longest) longest = frames;
            frame(VIZ_PAD_CROSS, 0), frame(0, 0);                   /* again */
        }
        frame(VIZ_PAD_OPTIONS, 0), frame(0, 0);
        check(dp_test_state() == 0, "OPTIONS leaves");
    }
    printf("%d rounds: %d won as the last bike, %d crashed, %d won on ground, %d lost on ground; %.0f s a round, the longest %.0f s\n", rounds,
           results[1], results[2], results[4], results[3], total / rounds, longest / 30.0);
    printf(failed ? "%d CHECKS FAILED\n" : "ALL CHECKS PASSED\n", failed);
    return failed ? 1 : 0;
}
