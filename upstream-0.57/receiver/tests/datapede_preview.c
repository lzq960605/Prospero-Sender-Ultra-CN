/* Prospero Receiver App 0.34: frames of Datapede (src/datapede.inc) as PPM files, on the PC.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *   cd ~/ps5-build/receiver-app-0.34 && gcc -O2 -DDATAPEDE_TEST -Isrc -o /tmp/datapede_preview tests/datapede_preview.c src/viz.c -lm && /tmp/datapede_preview /tmp/datapede
 * A controller is played from a script: the prompt, the menu (5 CPU bikes), the countdown, then a
 * round with the player's bike ridden by the CPU's rules while the camera is zoomed out to orbit,
 * the planet is turned, and the camera comes back in. Prints what each frame cost to draw. */
#include "viz.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
void dp_test_autopilot(int on);
void dp_test_crash(int p);
int dp_test_state(void);
static uint32_t fb[VIZ_W * VIZ_H];
static viz_input_t in;
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static void shot(const char *prefix, const char *name) {
    double began = now();
    viz_render(fb, &in, 0, VIZ_W);
    double drawn = now();
    viz_glow_prepare(fb);
    viz_glow_add(fb, 0, VIZ_W);
    char path[400];
    snprintf(path, sizeof(path), "%s-%s.ppm", prefix, name);
    printf("%s: drawn in %.1f ms on one thread\n", path, (drawn - began) * 1000);
    FILE *f = fopen(path, "wb");
    if (!f) exit(1);
    fprintf(f, "P6\n%d %d\n255\n", VIZ_W, VIZ_H);
    static unsigned char rgb[VIZ_W * VIZ_H * 3];
    for (int i = 0; i < VIZ_W * VIZ_H; i++) {
        rgb[i * 3] = (unsigned char)(fb[i] & 255);
        rgb[i * 3 + 1] = (unsigned char)((fb[i] >> 8) & 255);
        rgb[i * 3 + 2] = (unsigned char)((fb[i] >> 16) & 255);
    }
    fwrite(rgb, 1, sizeof(rgb), f);
    fclose(f);
}
static void run(double seconds, uint32_t buttons, float l2, float r2, float rx, float ry) {
    for (double t = 0; t < seconds; t += 1 / 30.0) {
        viz_pad_t pad;
        memset(&pad, 0, sizeof(pad));
        pad.present = 1, pad.buttons = buttons, pad.l2 = l2, pad.r2 = r2, pad.rx = rx, pad.ry = ry;
        viz_pad(&pad);
        viz_advance(&in, 1 / 30.0);
    }
}
static void tap(uint32_t button) {
    run(1 / 30.0, button, 0, 0, 0, 0);
    run(1 / 30.0, 0, 0, 0, 0, 0);
}
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *prefix = argv[1];
    in.cache_max_mb = 10000;
    in.link_count = 2;
    strcpy(in.links[0], "RTL8156B  1000 MBIT  192.168.1.173  (CABLE 10.0.2.2)");
    strcpy(in.links[1], "RTL8157  5000 MBIT  10.0.3.2");
    in.progress = in.remaining_s = -1;
    run(22, 0, 0, 0, 0, 0);
    shot(prefix, "1-prompt");
    tap(VIZ_PAD_CROSS), tap(VIZ_PAD_RIGHT), tap(VIZ_PAD_RIGHT);
    run(1, 0, 0, 0, 0, 0);
    shot(prefix, "2-menu");
    tap(VIZ_PAD_CROSS);
    run(1.5, 0, 0, 0, 0, 0);
    shot(prefix, "3-countdown");
    dp_test_autopilot(1);
    run(11, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "4-street");
    run(0.45, VIZ_PAD_UP, 0.5f, 0, 1, 0);
    shot(prefix, "4b-look-round");
    run(0.9, VIZ_PAD_UP, 0, 0.55f, 0, 0);
    run(0.55, 0, 0, 1, 0, 0);
    run(4, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "5-higher");
    run(0.6, 0, 0, 1, 0, 0);
    run(6, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "6-high");
    run(1.0, 0, 0, 1, 0, 0);
    run(8, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "7-orbit");
    run(0.9, 0, 0, 0, 1, 0.4f);
    run(2, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "8-planet-turned");
    tap(VIZ_PAD_R3);
    run(3.2, 0, 1, 0, 0, 0);
    run(3, VIZ_PAD_UP, 0, 0, 0, 0);
    shot(prefix, "9-close");
    run(0.5, VIZ_PAD_UP | VIZ_PAD_CROSS, 0, 0.3f, 0, 0);
    dp_test_crash(0);                                           /* the player's bike ends: slowly, then the panel */
    run(0.2, 0, 0, 0, 0, 0);
    shot(prefix, "9b-derez-1");
    run(0.5, 0, 0, 0, 0, 0);
    shot(prefix, "9c-derez-2");
    run(1.4, 0, 0, 0, 0, 0);
    shot(prefix, "9d-derezzed");
    tap(VIZ_PAD_CROSS);                                         /* again, to its end */
    run(3.2, 0, 0, 0, 0, 0);
    for (int i = 0; i < 30 * 600 && dp_test_state() == 3; i++) run(1 / 30.0, VIZ_PAD_UP, 0, 0, 0, 0);
    run(0.7, 0, 0, 0, 0, 0);
    shot(prefix, "10-over");
    return 0;
}
