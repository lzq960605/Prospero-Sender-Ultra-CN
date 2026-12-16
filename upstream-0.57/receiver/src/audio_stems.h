/* audio_stems.h — 5-stem looping music mixer for the receiver app.
 * 128 BPM cyberpunk beat with per-stem volume modulation.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef AUDIO_STEMS_H
#define AUDIO_STEMS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define STEM_COUNT 5
#define STEM_BASS   0
#define STEM_DRUMS  1
#define STEM_GUITAR 2
#define STEM_KEYS   3
#define STEM_OTHER  4

#define AUDIO_BPM 128
#define AUDIO_RATE 48000

/* Load an MP3 file for one stem. Call before audio_start(). Returns 0 on failure. */
int audio_load_stem(int stem, const uint8_t *mp3_data, uint32_t mp3_size);

/* Start the audio output thread. Call after all stems are loaded. */
void audio_start(void);

/* Set a stem's volume, 0.0 (silent) to 1.0 (full). Thread-safe, takes effect within one block. */
void audio_stem_volume(int stem, float vol);

/* Get a stem's current volume. */
float audio_stem_get_volume(int stem);

/* Set the master volume, 0.0 to 1.0. */
void audio_master_volume(float vol);

/* Returns 1 on a beat boundary (checked once per frame at ~30fps).
 * phase: 0.0 to 1.0 within the current beat. */
int audio_on_beat(float *phase);

/* Returns the current playback position in samples (for sync). */
uint64_t audio_position(void);

#ifdef __cplusplus
}
#endif
#endif
