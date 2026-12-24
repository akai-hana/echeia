/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia - decoupled low-latency real-time audio engine.
 *
 * Owns an audio device, a dedicated audio thread, a lock-free SPSC command
 * ring, a lock-free triple-buffered listener snapshot, a preallocated voice
 * table, and a lightweight spatial mixer. All persistent memory is allocated
 * once in ech_create(); ech_offline_render() and backend callbacks perform no
 * allocation, locking, file I/O, or unbounded work.
 *
 * Coordinates:
 *   OpenGL right-handed world space: +X right, +Y up, -Z forward.
 *   A listener snapshot stores position, normalized forward, and normalized
 *   up. The audio side derives right = normalize(cross(forward, up)).
 *   Default listener: position (0,0,0), forward (0,0,-1), up (0,1,0).
 *
 * Time:
 *   All timestamps are monotonic nanoseconds from the same clock as
 *   ech_now_ns(). A play timestamp of 0 means immediate (no sub-buffer
 *   scheduling). Past timestamps start at frame 0 of the current period.
 *
 * PCM ownership:
 *   PCM descriptors and sample buffers are caller-owned and immutable while
 *   any voice can still reference them (or until ech_destroy()). Echeia does
 *   not copy or free PCM memory in 0.1.0.
 *
 * Threading:
 *   - ech_create, ech_destroy: one owner thread, at startup/shutdown.
 *   - ech_play, ech_stop, ech_stop_all, ech_update_voice, ech_set_listener:
 *     one producer (application/simulation) thread.
 *   - ech_set_master_gain: any thread (atomic scalar).
 *   - ech_offline_render: one render thread; not concurrent with destroy.
 *   - ech_capabilities_get, ech_master_gain, ech_dropped_commands, ech_now_ns:
 *     any thread.
 *
 * Play descriptor validation:
 *   - pcm->channels must be 1 or 2; frame_count > 0; sample_rate > 0;
 *     samples != NULL. Loop fields are sanitized: loop_end == 0 means
 *     frame_count, the range is clamped to frame_count, and ranges shorter
 *     than two frames or with loop_start >= loop_end disable looping.
 *   - gain must be finite; negative values clamp to 0, values above 8 clamp
 *     to 8. pitch must be finite and > 0 (clamped to [1/16, 16]); rejected
 *     otherwise. Non-finite positions are sanitized to 0.
 *   - min_distance/max_distance must be finite with 0 < min < max; otherwise
 *     they fall back toward the defaults (min 1, max 64, with max > min).
 *   - spatial is treated as a boolean.
 */
#ifndef ECHEIA_H
#define ECHEIA_H

#include <stddef.h>
#include <stdint.h>

#define ECH_VERSION_MAJOR 0
#define ECH_VERSION_MINOR 1
#define ECH_VERSION_PATCH 0
#define ECH_VERSION_STRING "0.1.0"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ech ech;

typedef enum ech_backend {
    ECH_BACKEND_NONE = 0,
    ECH_BACKEND_AUTO = 1,
    ECH_BACKEND_PIPEWIRE = 2,
    ECH_BACKEND_ALSA = 3,
    ECH_BACKEND_WASAPI = 4,
    ECH_BACKEND_COREAUDIO = 5,
    ECH_BACKEND_OFFLINE = 6
} ech_backend;

typedef struct ech_capabilities {
    ech_backend backend;
    const char *backend_name;
    const char *unavailable_reason; /* non-NULL only when backend == NONE */
    uint32_t sample_rate;           /* actual negotiated rate */
    uint32_t buffer_frames;         /* nominal period */
    uint32_t max_voices;
} ech_capabilities;

typedef struct ech_config {
    ech_backend backend;            /* default ECH_BACKEND_AUTO */
    const char *app_name;           /* default "echeia"; used during create */
    const char *device;             /* default NULL (backend default device) */
    uint32_t sample_rate;           /* default 48000; [8000, 192000] */
    uint32_t buffer_frames;         /* default 256; [32, 2048] */
    uint32_t max_voices;            /* default 64; [1, 256] */
} ech_config;

typedef struct ech_vec3 {
    float x, y, z;
} ech_vec3;

typedef struct ech_listener {
    ech_vec3 position;
    ech_vec3 forward;               /* unit; OpenGL forward, default (0,0,-1) */
    ech_vec3 up;                    /* unit; default (0,1,0) */
} ech_listener;

typedef struct ech_pcm {
    const float *samples;           /* interleaved float32, caller-owned */
    uint32_t frame_count;
    uint32_t sample_rate;
    uint8_t channels;               /* 1 mono or 2 stereo */
    uint8_t looped;                 /* 0 or 1 */
    uint32_t loop_start;            /* inclusive frame; 0 allowed */
    uint32_t loop_end;              /* exclusive frame; 0 means frame_count */
} ech_pcm;

typedef uint64_t ech_voice;         /* 0 invalid; monotonic, never reused */

typedef struct ech_play_desc {
    const ech_pcm *pcm;
    ech_vec3 position;              /* world space (OpenGL RH) */
    float gain;                     /* linear, default 1.0 */
    float pitch;                    /* > 0, default 1.0 */
    float min_distance;             /* default 1.0 */
    float max_distance;             /* default 64.0 */
    uint8_t spatial;                /* 1 positional, 0 non-positional */
    uint8_t priority;               /* 0..255, higher wins; default 128 */
} ech_play_desc;

#define ECH_UPDATE_POSITION (1u << 0)
#define ECH_UPDATE_GAIN     (1u << 1)
#define ECH_UPDATE_PITCH    (1u << 2)

typedef struct ech_voice_update {
    uint32_t flags;                 /* ECH_UPDATE_* bitmask */
    ech_vec3 position;
    float gain;
    float pitch;
} ech_voice_update;

#define ECH_OK              0
#define ECH_ERR_INVALID    (-1)
#define ECH_ERR_FULL       (-2)
#define ECH_ERR_UNSUPPORTED (-3)

/* Defaults: AUTO, "echeia", NULL device, 48000 Hz, 256 frames, 64 voices. */
ech_config ech_config_default(void);

/* Defaults: gain 1, pitch 1, min_distance 1, max_distance 64, spatial 1,
 * priority 128; pcm/position zeroed. */
ech_play_desc ech_play_desc_default(void);

/* NULL config uses ech_config_default(). Returns NULL for invalid/uncompiled
 * explicit backend or allocation failure; backend runtime failure returns a
 * handle reporting backend NONE with unavailable_reason. */
ech *ech_create(const ech_config *config);
void ech_destroy(ech *engine);

/* Capabilities are immutable and valid until destroy. */
const ech_capabilities *ech_capabilities_get(const ech *engine);

/* Monotonic nanoseconds, same clock semantics as tactus_now_ns(). */
uint64_t ech_now_ns(void);

/* Single producer thread: latest listener snapshot / master gain.
 * Listener forward/up zero or non-finite vectors fall back to the last valid
 * basis (or the default basis); degenerate bases fall back to default.
 * Master gain is clamped to [0, 8]; NaN becomes 1. */
void ech_set_listener(ech *engine, const ech_listener *listener);
void ech_set_master_gain(ech *engine, float gain);
float ech_master_gain(const ech *engine);

/* Single producer thread. timestamp_ns is the monotonic trigger time
 * (0 = immediate). Returns voice id > 0, or 0 on failure. Invalid args,
 * backend NONE, and a full ring return 0; ring-full drops increment
 * ech_dropped_commands(). Gain must be finite (negative clamps to 0);
 * pitch must be finite and > 0. */
ech_voice ech_play(ech *engine, const ech_play_desc *desc, uint64_t timestamp_ns);

/* Enqueue STOP / STOP_ALL. Returns ECH_OK, ECH_ERR_INVALID for NULL engine or
 * voice 0, or ECH_ERR_FULL if the command ring is full. Stale/unknown voice
 * ids are ignored by the audio side. */
int ech_stop(ech *engine, ech_voice voice);
int ech_stop_all(ech *engine);

/* Enqueue UPDATE_VOICE. Unknown/stolen ids are ignored; gain is clamped to
 * [0, 8], pitch must be finite and > 0 (invalid pitch updates are ignored).
 * Priority is fixed at play time. */
int ech_update_voice(ech *engine, ech_voice voice,
                     const ech_voice_update *update);

/* Number of commands rejected because the SPSC ring was full. */
uint64_t ech_dropped_commands(const ech *engine);

/* Offline deterministic renderer, only valid for ECH_BACKEND_OFFLINE.
 * out is interleaved stereo float32 (frames * 2). period_start_ns is the
 * monotonic time of output frame 0 of this block. Never allocates. */
int ech_offline_render(ech *engine, float *out, uint32_t frames,
                       uint64_t period_start_ns);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_H */
