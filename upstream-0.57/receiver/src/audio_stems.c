/* audio_stems.c — 5-stem looping MP3 music mixer with per-stem volume.
 * Decodes all stems to PCM at load time, then a thread mixes and feeds
 * sceAudioOutOutput at 48 kHz stereo. 128 BPM beat clock for visuals.
 * SPDX-License-Identifier: GPL-3.0-or-later */

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include "audio_stems.h"

#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <stdatomic.h>

/* PS5 audio — declared here, linked via SDK stub */
extern int sceAudioOutInit(void);
extern int sceAudioOutOpen(int32_t userId, int32_t type, int32_t index,
                           uint32_t granularity, uint32_t sampleRate, uint32_t paramType);
extern int sceAudioOutOutput(int32_t handle, const void *buffer);

#define BLOCK_FRAMES 256                    /* samples per sceAudioOutOutput call */
#define SAMPLES_PER_BEAT (AUDIO_RATE * 60 / AUDIO_BPM)   /* 48000*60/128 = 22500 */

/* One decoded stem: interleaved stereo int16, looping */
typedef struct {
    int16_t *pcm;               /* decoded PCM, stereo interleaved */
    uint32_t total_frames;      /* number of stereo frames */
    int loaded;
} stem_t;

static stem_t stems[STEM_COUNT];
static atomic_int stem_vol_i[STEM_COUNT];   /* volume × 1000 (0-1000), atomic for lock-free */
static atomic_int master_vol_i;             /* master volume × 1000 */
static atomic_uint_fast64_t play_pos;       /* current playback position in frames */
static int audio_running;

void audio_stem_volume(int stem, float vol)
{
    if (stem < 0 || stem >= STEM_COUNT) return;
    int v = (int)(vol * 1000.0f);
    if (v < 0) v = 0;
    if (v > 1000) v = 1000;
    atomic_store(&stem_vol_i[stem], v);
}

float audio_stem_get_volume(int stem)
{
    if (stem < 0 || stem >= STEM_COUNT) return 0.0f;
    return (float)atomic_load(&stem_vol_i[stem]) / 1000.0f;
}

void audio_master_volume(float vol)
{
    int v = (int)(vol * 1000.0f);
    if (v < 0) v = 0;
    if (v > 1000) v = 1000;
    atomic_store(&master_vol_i, v);
}

int audio_load_stem(int stem, const uint8_t *mp3_data, uint32_t mp3_size)
{
    if (stem < 0 || stem >= STEM_COUNT || !mp3_data || mp3_size == 0) return 0;

    /* Decode entire MP3 to PCM */
    mp3dec_t dec;
    mp3dec_init(&dec);

    /* First pass: count total frames */
    uint32_t total = 0;
    {
        const uint8_t *p = mp3_data;
        uint32_t left = mp3_size;
        mp3dec_frame_info_t info;
        int16_t tmp[MINIMP3_MAX_SAMPLES_PER_FRAME];
        while (left > 0) {
            int samples = mp3dec_decode_frame(&dec, p, (int)left, tmp, &info);
            if (info.frame_bytes == 0) break;
            total += (uint32_t)samples;
            p += info.frame_bytes;
            left -= (uint32_t)info.frame_bytes;
        }
    }
    if (total == 0) return 0;

    /* Allocate PCM buffer */
    int16_t *pcm = (int16_t *)malloc((size_t)total * 2 * sizeof(int16_t));  /* stereo */
    if (!pcm) return 0;

    /* Second pass: decode into buffer */
    mp3dec_init(&dec);
    {
        const uint8_t *p = mp3_data;
        uint32_t left = mp3_size;
        uint32_t at = 0;
        mp3dec_frame_info_t info;
        int16_t tmp[MINIMP3_MAX_SAMPLES_PER_FRAME];
        while (left > 0 && at < total) {
            int samples = mp3dec_decode_frame(&dec, p, (int)left, tmp, &info);
            if (info.frame_bytes == 0) break;
            /* minimp3 outputs interleaved stereo if channels == 2, mono if 1 */
            if (info.channels == 2) {
                memcpy(pcm + at * 2, tmp, (size_t)samples * 2 * sizeof(int16_t));
            } else {
                /* mono → stereo */
                for (int i = 0; i < samples; i++) {
                    pcm[(at + (uint32_t)i) * 2 + 0] = tmp[i];
                    pcm[(at + (uint32_t)i) * 2 + 1] = tmp[i];
                }
            }
            at += (uint32_t)samples;
            p += info.frame_bytes;
            left -= (uint32_t)info.frame_bytes;
        }
    }

    stems[stem].pcm = pcm;
    stems[stem].total_frames = total;
    stems[stem].loaded = 1;
    atomic_store(&stem_vol_i[stem], 700);  /* default 70% volume */
    return 1;
}

static void *audio_thread(void *arg)
{
    (void)arg;

    sceAudioOutInit();

    /* userId 0xFF = system, type 1 = main, granularity = BLOCK_FRAMES,
       rate = 48000, paramType = s16 stereo (0x01) */
    int port = sceAudioOutOpen(0xFF, 1, 0, BLOCK_FRAMES, AUDIO_RATE, 0x01);
    if (port <= 0) return NULL;

    int16_t buf[2][BLOCK_FRAMES * 2];     /* double buffer, stereo */
    int cur = 0;
    uint64_t pos = 0;

    /* Find the shortest stem for the loop length */
    uint32_t loop_len = 0;
    for (int s = 0; s < STEM_COUNT; s++)
        if (stems[s].loaded && (loop_len == 0 || stems[s].total_frames < loop_len))
            loop_len = stems[s].total_frames;
    if (loop_len == 0) return NULL;

    for (;;) {
        int32_t mix[BLOCK_FRAMES * 2];
        memset(mix, 0, sizeof(mix));

        int master = atomic_load(&master_vol_i);

        for (int s = 0; s < STEM_COUNT; s++) {
            if (!stems[s].loaded) continue;
            int vol = atomic_load(&stem_vol_i[s]);
            if (vol == 0) continue;

            /* vol and master are 0-1000; combined scale = vol*master/1000000 applied to int16 */
            uint32_t slen = stems[s].total_frames;
            const int16_t *pcm = stems[s].pcm;

            for (int f = 0; f < BLOCK_FRAMES; f++) {
                uint32_t idx = (uint32_t)((pos + (uint64_t)f) % slen);
                int32_t l = (int32_t)pcm[idx * 2 + 0];
                int32_t r = (int32_t)pcm[idx * 2 + 1];
                /* scale: (sample * vol * master) / 1000000 */
                mix[f * 2 + 0] += (int32_t)((int64_t)l * vol * master / 1000000);
                mix[f * 2 + 1] += (int32_t)((int64_t)r * vol * master / 1000000);
            }
        }

        /* Clamp to int16 */
        int16_t *out = buf[cur];
        for (int i = 0; i < BLOCK_FRAMES * 2; i++) {
            int32_t v = mix[i];
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[i] = (int16_t)v;
        }

        sceAudioOutOutput(port, out);       /* blocks until the previous block played */
        pos += BLOCK_FRAMES;
        if (pos >= loop_len) pos -= loop_len;   /* seamless loop */
        atomic_store(&play_pos, pos);
        cur ^= 1;
    }
    return NULL;
}

void audio_start(void)
{
    if (audio_running) return;
    audio_running = 1;
    atomic_store(&master_vol_i, 800);   /* default master 80% */

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_create(&th, &attr, audio_thread, NULL);
    pthread_detach(th);
}

int audio_on_beat(float *phase)
{
    uint64_t pos = atomic_load(&play_pos);
    uint32_t within = (uint32_t)(pos % SAMPLES_PER_BEAT);
    if (phase) *phase = (float)within / (float)SAMPLES_PER_BEAT;
    /* "on beat" = within the first ~1/30s of a beat (one frame at 30fps) */
    return within < (AUDIO_RATE / 30);
}

uint64_t audio_position(void)
{
    return atomic_load(&play_pos);
}
