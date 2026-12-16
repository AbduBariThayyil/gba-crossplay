#ifndef GBA_CROSSPLAY_AUDIO_H
#define GBA_CROSSPLAY_AUDIO_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool gba_audio_init(int sample_rate, int channels);
void gba_audio_deinit(void);

/* Feeds 16-bit interleaved stereo PCM samples at native 32768 Hz into audio resampler */
void gba_audio_feed(const int16_t* samples, size_t sample_count, bool is_turbo);

/* Sets current speed scale (e.g. 0.25, 0.5, 0.75, 1.0, 2.0, 3.0) for pitch/rate-accurate resampling */
void gba_audio_set_speed(float speed_scale);

/* Resets/clears audio buffer */
void gba_audio_clear(void);
void gba_audio_set_muted(bool muted);

#ifdef __cplusplus
}
#endif

#endif /* GBA_CROSSPLAY_AUDIO_H */
