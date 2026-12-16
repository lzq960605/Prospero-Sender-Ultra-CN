/* Prospero Receiver App 0.8: frames of the picture (src/viz.c) as PPM files, and how long a frame takes.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *   viz_preview <MB/s> <cache MB> <out prefix> <seconds> [<seconds> ...]
 * The transfer starts at second 2 (a connection arrives: the view cuts to orbit and flies down).
 * A firework is asked for every 3 seconds. The send takes 60 seconds: it is whole at second 62
 * (the starburst). */
#include "viz.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static uint32_t fb[VIZ_W * VIZ_H];
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
int main(int argc, char **argv) {
    if (argc < 5) return 2;
    static viz_input_t in;
    static const char *names[] = {"EBOOT.BIN", "PARAM.JSON", "WORLD_CITY_01.PAK", "TEXTURES_4K.ARC", "AUDIO_EN.BNK", "SHADERS.CACHE",
                                  "MOVIE_INTRO.MP4", "LEVEL_07.DAT", "ICON0.PNG", "FONTS.BIN", "CHARACTERS.PAK", "SAVE_TEMPLATE.DAT"};
    float rate = (float)atof(argv[1]), cache = (float)atof(argv[2]);
    in.cache_max_mb = 10000;
    in.link_count = 2;
    strcpy(in.links[0], "RTL8156B  1000 MBIT  192.168.1.173  (CABLE 10.0.2.2)");
    strcpy(in.links[1], "RTL8157  5000 MBIT  10.0.3.2");
    double t = 0, next_burst = 3;
    for (int a = 4; a < argc; a++) {
        double until = atof(argv[a]);
        for (; t < until; t += 1 / 30.0) {
            int sending = t >= 2 && rate > 0;
            in.rate = sending ? rate : 0;
            in.written = in.rate * 0.97f;
            in.cache_mb = sending ? cache : 0;
            in.connections = sending ? 53 : 0;
            in.progress = sending ? (float)((t - 2) / 60.0) : -1;
            in.remaining_s = sending ? (float)(62 - t) : -1;
            if (t >= 62 && t < 62 + 1 / 30.0) viz_finale();
            if (t >= 62) in.progress = -1, in.remaining_s = -1, in.rate = 0;
            in.file_count = sending ? 12 : 0;
            for (int i = 0; i < 12; i++) {
                strncpy(in.names[i], names[i], VIZ_NAME - 1);
                in.sizes[i] = (float)((i * 37 + 20) % 100) / 100.f;
            }
            if (sending && t >= next_burst) {
                viz_firework((float)((int)t % 5) / 4.0f);
                next_burst += 3;
            }
            viz_advance(&in, 1 / 30.0);
        }
        double began = now();
        viz_render(fb, &in, 0, VIZ_W);
        double drawn = now();
        viz_glow_prepare(fb);
        viz_glow_add(fb, 0, VIZ_W);
        double done = now();
        char path[400];
        snprintf(path, sizeof(path), "%s-%04d.ppm", argv[3], (int)(until * 10));
        printf("%s: second %.1f, drawn in %.1f ms on one thread (+ %.1f ms glow)\n", path, until, (drawn - began) * 1000, (done - drawn) * 1000);
        FILE *f = fopen(path, "wb");
        if (!f) return 1;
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
    return 0;
}
