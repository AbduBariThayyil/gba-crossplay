#include "audio.h"
#include <SDL2/SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define AUDIO_RING_FRAMES 32768u
#define AUDIO_RING_MASK   (AUDIO_RING_FRAMES - 1u)

static SDL_AudioDeviceID g_audio_dev = 0;
static int g_in_rate = 32768;
static int g_out_rate = 48000;
static int g_channels = 2;
static _Atomic bool g_muted = false;
static _Atomic float g_speed_scale = 1.0f;

static int16_t g_ring[AUDIO_RING_FRAMES * 2];
static _Atomic uint32_t g_write_idx = 0;
static _Atomic uint32_t g_read_idx = 0;

/* Callback-side resampler state (owned exclusively by SDL audio callback thread) */
static float g_frac_pos = 0.0f;
static int16_t g_prev_l = 0, g_prev_r = 0;
static int16_t g_cur_l = 0, g_cur_r = 0;
static bool g_have_pair = false;

static void sdl_audio_callback(void* userdata, Uint8* stream, int len) {
    (void)userdata;
    int16_t* out = (int16_t*)stream;
    int out_frames = len / ((int)sizeof(int16_t) * g_channels);

    if (atomic_load_explicit(&g_muted, memory_order_relaxed)) {
        memset(stream, 0, (size_t)len);
        atomic_store_explicit(&g_read_idx, atomic_load_explicit(&g_write_idx, memory_order_acquire), memory_order_release);
        g_have_pair = false;
        g_frac_pos = 0.0f;
        return;
    }

    float scale = atomic_load_explicit(&g_speed_scale, memory_order_relaxed);
    if (scale <= 0.0f) scale = 1.0f;
    float step = ((float)g_in_rate * scale) / (float)g_out_rate;

    uint32_t w = atomic_load_explicit(&g_write_idx, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&g_read_idx, memory_order_relaxed);

    /* Gently trim only if latency exceeds ~95ms of native GBA audio (prevents slow drift) */
    uint32_t max_lag = (uint32_t)((float)g_in_rate * 0.095f * (scale > 1.0f ? scale : 1.0f));
    if (max_lag < 1024u) max_lag = 1024u;
    if ((w - r) > max_lag) {
        r = w - (max_lag / 2u);
        g_have_pair = false;
        g_frac_pos = 0.0f;
    }

    if (!g_have_pair && (w - r) >= 2u) {
        uint32_t i0 = (r & AUDIO_RING_MASK) * 2u;
        uint32_t i1 = ((r + 1u) & AUDIO_RING_MASK) * 2u;
        g_prev_l = g_ring[i0]; g_prev_r = g_ring[i0 + 1u];
        g_cur_l  = g_ring[i1]; g_cur_r  = g_ring[i1 + 1u];
        r += 2u;
        g_have_pair = true;
        g_frac_pos = 0.0f;
    }

    for (int f = 0; f < out_frames; f++) {
        if (!g_have_pair) {
            /* Graceful decay on brief underrun instead of popping/clicking */
            g_prev_l = (int16_t)(g_prev_l * 0.96f);
            g_prev_r = (int16_t)(g_prev_r * 0.96f);
            out[f * 2] = g_prev_l;
            if (g_channels > 1) out[f * 2 + 1] = g_prev_r;
            continue;
        }

        int32_t sl = (int32_t)g_prev_l + (int32_t)((float)(g_cur_l - g_prev_l) * g_frac_pos);
        int32_t sr = (int32_t)g_prev_r + (int32_t)((float)(g_cur_r - g_prev_r) * g_frac_pos);
        out[f * 2] = (int16_t)sl;
        if (g_channels > 1) out[f * 2 + 1] = (int16_t)sr;

        g_frac_pos += step;
        while (g_frac_pos >= 1.0f) {
            if ((w - r) > 0u) {
                uint32_t idx = (r & AUDIO_RING_MASK) * 2u;
                g_prev_l = g_cur_l;
                g_prev_r = g_cur_r;
                g_cur_l = g_ring[idx];
                g_cur_r = g_ring[idx + 1u];
                r++;
                g_frac_pos -= 1.0f;
            } else {
                g_have_pair = false;
                g_frac_pos = 0.0f;
                break;
            }
        }
    }

    atomic_store_explicit(&g_read_idx, r, memory_order_release);
}

bool gba_audio_init(int sample_rate, int channels) {
    if (g_audio_dev != 0) return true;

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
        fprintf(stderr, "SDL Audio init failed: %s\n", SDL_GetError());
        return false;
    }

    g_in_rate = (sample_rate > 0) ? sample_rate : 32768;
    g_channels = (channels > 0) ? channels : 2;
    atomic_store_explicit(&g_write_idx, 0, memory_order_relaxed);
    atomic_store_explicit(&g_read_idx, 0, memory_order_relaxed);
    g_have_pair = false;
    g_frac_pos = 0.0f;
    g_prev_l = g_prev_r = g_cur_l = g_cur_r = 0;

    SDL_AudioSpec desired, obtained;
    SDL_zero(desired);
    desired.freq = 48000; /* Native PipeWire/PulseAudio hardware clock avoids cheap CVT glitches */
    desired.format = AUDIO_S16SYS;
    desired.channels = (Uint8)g_channels;
    desired.samples = 512;
    desired.callback = sdl_audio_callback;

    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &desired, &obtained, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
    if (g_audio_dev == 0) {
        fprintf(stderr, "SDL OpenAudioDevice failed: %s\n", SDL_GetError());
        return false;
    }
    g_out_rate = (obtained.freq > 0) ? obtained.freq : 48000;

    SDL_PauseAudioDevice(g_audio_dev, 0);
    return true;
}

void gba_audio_deinit(void) {
    if (g_audio_dev != 0) {
        SDL_CloseAudioDevice(g_audio_dev);
        g_audio_dev = 0;
    }
}

void gba_audio_set_speed(float speed_scale) {
    if (speed_scale < 0.1f) speed_scale = 1.0f;
    atomic_store_explicit(&g_speed_scale, speed_scale, memory_order_relaxed);
}

void gba_audio_feed(const int16_t* samples, size_t sample_count, bool is_turbo) {
    (void)is_turbo;
    if (g_audio_dev == 0 || atomic_load_explicit(&g_muted, memory_order_relaxed) || !samples || sample_count == 0) return;

    uint32_t w = atomic_load_explicit(&g_write_idx, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&g_read_idx, memory_order_acquire);

    for (size_t i = 0; i < sample_count; i++) {
        if ((w - r) >= AUDIO_RING_FRAMES - 1u) break;
        uint32_t idx = (w & AUDIO_RING_MASK) * 2u;
        g_ring[idx] = samples[i * (size_t)g_channels];
        g_ring[idx + 1u] = (g_channels > 1) ? samples[i * (size_t)g_channels + 1u] : samples[i * (size_t)g_channels];
        w++;
    }

    atomic_store_explicit(&g_write_idx, w, memory_order_release);
}

void gba_audio_clear(void) {
    if (g_audio_dev != 0) {
        SDL_LockAudioDevice(g_audio_dev);
        atomic_store_explicit(&g_read_idx, atomic_load_explicit(&g_write_idx, memory_order_acquire), memory_order_release);
        g_have_pair = false;
        g_frac_pos = 0.0f;
        g_prev_l = g_prev_r = g_cur_l = g_cur_r = 0;
        SDL_UnlockAudioDevice(g_audio_dev);
    }
}

void gba_audio_set_muted(bool muted) {
    atomic_store_explicit(&g_muted, muted, memory_order_relaxed);
    if (muted) {
        gba_audio_clear();
    }
}
