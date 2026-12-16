/* Prospero Receiver App 0.12: the "data city" picture, on a tiny planet (0.4 to 0.7: a flat city). SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PW_VIZ_H
#define PW_VIZ_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define VIZ_W 1920
#define VIZ_H 1080
#define VIZ_FILES 48
#define VIZ_NAME 44
#define VIZ_LINKS 6
#define VIZ_LINK 72

typedef struct {
    float rate;                 /* MB/s arriving, smoothed */
    float written;              /* MB/s written to the drive, smoothed */
    float cache_mb;             /* held in memory */
    float cache_max_mb;
    int connections;
    int file_count;             /* names[0..file_count): the newest last */
    uint32_t file_serial;       /* files seen since the start */
    char names[VIZ_FILES][VIZ_NAME];
    float sizes[VIZ_FILES];     /* 0..1, a file's size on a log scale */
    float progress;             /* 0.12: how far the send is, 0..1; below 0: not known (no send, or an older sender) */
    float remaining_s;          /* seconds until it is whole at the speed it is going; below 0: not known */
    int link_count;             /* 0.11: links[0..link_count): a line for each adapter, its chip and its address */
    char links[VIZ_LINKS][VIZ_LINK];
} viz_input_t;

/* 0.34: Datapede, a game in the picture. The controller as the picture's thread read it; a picture
 * that is never given one (the previews, a PS5 without the controller library) is as it was. */
#define VIZ_PAD_CROSS 1u
#define VIZ_PAD_CIRCLE 2u
#define VIZ_PAD_LEFT 4u
#define VIZ_PAD_RIGHT 8u
#define VIZ_PAD_UP 16u
#define VIZ_PAD_DOWN 32u
#define VIZ_PAD_OPTIONS 64u
#define VIZ_PAD_R3 128u
typedef struct {
    int present;                /* a controller answers */
    uint32_t buttons;           /* VIZ_PAD_* */
    float lx, ly, rx, ry;       /* the sticks, -1..1: right and down are positive */
    float l2, r2;               /* the triggers, 0..1 */
} viz_pad_t;
void viz_pad(const viz_pad_t *pad);                                 /* once a frame, before viz_advance */
int viz_game_on(void);                                              /* 1 while Datapede has the camera */

/* 0.40: beat-synced tower pulse. phase 0..1 within the current beat (128 BPM). */
void viz_beat(float phase);

void viz_finale(void);                                              /* 0.12: the send is whole: the starburst */
void viz_firework(float size);                                       /* a large file is whole: size 0..1 */
void viz_advance(const viz_input_t *in, double dt);                 /* once a frame, before the strips */
void viz_render(uint32_t *fb, const viz_input_t *in, int xa, int xb);   /* columns [xa, xb) of a VIZ_W x VIZ_H frame, 0xAABBGGRR */
void viz_glow_prepare(const uint32_t *fb);                           /* after every strip is drawn */
void viz_glow_add(uint32_t *fb, int xa, int xb);                     /* adds the glow to columns [xa, xb) */
#ifdef __cplusplus
}
#endif
#endif
