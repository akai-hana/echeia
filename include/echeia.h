/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia - low-latency audio transport with replaceable renderers.
 *
 * The transport owns the backend connection, render clock, bounded SPSC event
 * ring, listener snapshot, master gain, and output guard. Audio processing is
 * supplied by a renderer (the built-in default renderer, or a custom renderer
 * through echeia_renderer.h). The voice API in this header is a convenience
 * layer implemented by the default renderer; it is not part of the transport
 * model.
 *
 * Coordinates are right-handed with +Y up and -Z forward unless an adapter
 * maps its own convention. A listener basis uses right = cross(forward, up).
 * All timestamps are monotonic nanoseconds from ech_now_ns().
 */
#ifndef ECHEIA_H
#define ECHEIA_H

#include <stddef.h>
#include <stdint.h>

#define ECH_VERSION_MAJOR 3
#define ECH_VERSION_MINOR 1
#define ECH_VERSION_PATCH 0
#define ECH_VERSION_STRING "3.1.0"

/* Shared-library symbol visibility. Define ECH_STATIC when linking a static
 * library on Windows; builds of the library itself define
 * ECH_BUILDING_LIBRARY. The annotation is harmless on other platforms. */
#if defined(_WIN32)
#if defined(ECH_STATIC)
#define ECH_API
#elif defined(ECH_BUILDING_LIBRARY)
#define ECH_API __declspec(dllexport)
#else
#define ECH_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define ECH_API __attribute__((visibility("default")))
#else
#define ECH_API
#endif

/* Build configuration: 1 when the built-in voice renderer is available.
 * Prefer ech_has_default_renderer() at runtime; this macro is only reliable
 * when the consumer is compiled with the same definition as the library. */
#ifndef ECH_HAS_DEFAULT_RENDERER
#define ECH_HAS_DEFAULT_RENDERER 1
#endif

#define ECH_MIN_SAMPLE_RATE 8000u
#define ECH_MAX_SAMPLE_RATE 192000u
#define ECH_MIN_BUFFER_FRAMES 32u
#define ECH_MAX_BUFFER_FRAMES 2048u
#define ECH_MAX_VOICES_LIMIT 256u
#define ECH_MAX_RENDER_FRAMES (1u << 20)

/* Per-engine command ring depth. Power of two in this inclusive range. */
#define ECH_MIN_EVENT_CAPACITY 64u
#define ECH_MAX_EVENT_CAPACITY 4096u
#define ECH_DEFAULT_EVENT_CAPACITY 512u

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
    ECH_BACKEND_OFFLINE = 6,
    ECH_BACKEND_CUSTOM_MIN = 0x10000
} ech_backend;

static inline int ech_backend_is_custom(ech_backend backend) {
    return (int)backend >= (int)ECH_BACKEND_CUSTOM_MIN;
}

typedef enum ech_engine_status {
    ECH_STATUS_INITIALIZED = 0,
    ECH_STATUS_SILENT = 1,
    ECH_STATUS_FALLBACK = 2,
    ECH_STATUS_RENDERER_FAILED = 3
} ech_engine_status;

#define ECH_BACKEND_FEATURE_OFFLINE          (1u << 0)
#define ECH_BACKEND_FEATURE_REALTIME         (1u << 1)
#define ECH_BACKEND_FEATURE_DEVICE_SELECTION (1u << 2)
#define ECH_BACKEND_FEATURE_HOTPLUG          (1u << 3)
#define ECH_BACKEND_FEATURE_RENDERER_INFO    (1u << 4)
#define ECH_BACKEND_FEATURE_MANUAL_RENDER    (1u << 5)

typedef struct ech_capabilities {
    ech_backend backend;             /* selected backend, NONE when silent */
    const char *backend_name;        /* static or engine-owned string */
    const char *unavailable_reason;  /* NULL only when INITIALIZED */
    ech_engine_status status;
    uint32_t requested_sample_rate;
    uint32_t requested_buffer_frames;
    uint32_t effective_sample_rate;  /* 0 unless an output path is active */
    uint32_t effective_buffer_frames;
    uint32_t max_voices;
    uint32_t features;               /* ECH_BACKEND_FEATURE_* mask */
} ech_capabilities;

typedef struct ech_config {
    ech_backend backend;             /* default ECH_BACKEND_AUTO */
    const char *app_name;            /* default "echeia"; used during create */
    const char *device;              /* backend-specific; NULL = default */
    uint32_t sample_rate;            /* default 48000; [8000, 192000] */
    uint32_t buffer_frames;          /* default 256; [32, 2048] */
    uint32_t max_voices;             /* default 64; [1, 256] */
    uint32_t event_capacity;         /* default 512; power of two [64, 4096] */
} ech_config;

typedef struct ech_vec3 {
    float x, y, z;
} ech_vec3;

typedef struct ech_listener {
    ech_vec3 position;
    ech_vec3 forward;                /* default (0, 0, -1) */
    ech_vec3 up;                     /* default (0, 1, 0) */
} ech_listener;

typedef struct ech_pcm {
    /* Caller-owned interleaved float32 samples. The buffer must remain valid
     * and unmodified until the voice has finished, has been stopped, or the
     * engine has been destroyed. Echeia does not copy the sample data. */
    const float *samples;
    uint32_t frame_count;
    uint32_t sample_rate;
    uint8_t channels;                /* 1 mono or 2 stereo */
    uint8_t looped;                  /* 0 or 1 */
    uint32_t loop_start;             /* inclusive frame */
    uint32_t loop_end;               /* exclusive; 0 means frame_count */
} ech_pcm;

typedef uint64_t ech_voice;          /* 0 invalid; monotonic, wraps to 1 */

typedef struct ech_play_desc {
    const ech_pcm *pcm;
    ech_vec3 position;
    float gain;                      /* linear, default 1.0 */
    float pitch;                     /* > 0, default 1.0 */
    float min_distance;              /* default 1.0 */
    float max_distance;              /* default 64.0 */
    uint8_t spatial;                 /* 1 positional, 0 non-positional */
    uint8_t priority;                /* 0..255, higher wins; default 128 */
} ech_play_desc;

#define ECH_UPDATE_POSITION (1u << 0)
#define ECH_UPDATE_GAIN     (1u << 1)
#define ECH_UPDATE_PITCH    (1u << 2)

typedef struct ech_voice_update {
    uint32_t flags;
    ech_vec3 position;
    float gain;
    float pitch;
} ech_voice_update;

#define ECH_OK              0
#define ECH_ERR_INVALID    (-1)
#define ECH_ERR_FULL       (-2)
#define ECH_ERR_UNSUPPORTED (-3)

ECH_API ech_config ech_config_default(void);
ECH_API ech_play_desc ech_play_desc_default(void);
ECH_API int ech_has_default_renderer(void);

/* Creation. On success *err_buffer is an empty string when err_buffer != NULL.
 * On failure returns NULL and writes a stable reason when provided.
 *   ECH_BACKEND_NONE     always succeeds with a silent handle (status SILENT).
 *   explicit backend     fails creation if unavailable, uncompiled, or startup
 *                        fails; AUTO tries compiled realtime candidates in
 *                        priority order and otherwise returns a silent handle
 *                        with status FALLBACK and the accumulated reason.
 * ech_create() and ech_create_with_renderer() are wrappers that discard the
 * diagnostic string. ech_create requires the built-in default renderer. */
ECH_API ech *ech_create_ex(const ech_config *config, char *err,
                           size_t err_cap);
ECH_API ech *ech_create(const ech_config *config);
ECH_API void ech_destroy(ech *engine);

/* Capability metadata owned by the handle until ech_destroy(). The returned
 * pointer is a stable snapshot: a renderer failure publishes a new snapshot,
 * so callers should not assume the pointer stays identical across a failure,
 * but pointers previously returned remain valid until destroy(). Requested
 * fields always reflect config; effective fields are authoritative only once
 * an output path has activated (status INITIALIZED), otherwise they are 0.
 * All functions below accept NULL safely unless noted. */
ECH_API const ech_capabilities *ech_capabilities_get(const ech *engine);
ECH_API int ech_is_ready(const ech *engine);

/* Monotonic nanoseconds from the platform monotonic clock. */
ECH_API uint64_t ech_now_ns(void);

/* Listener is single-producer; degenerate/non-finite vectors keep the last
 * valid basis. Master gain is callable from any thread and is sanitized at the
 * next block boundary (NaN -> 1, <=0 -> 0, >=8 -> 8). */
ECH_API void ech_set_listener(ech *engine, const ech_listener *listener);
ECH_API void ech_set_master_gain(ech *engine, float gain);
ECH_API float ech_master_gain(const ech *engine);

/* Pull rendering. Valid when the active backend advertises
 * ECH_BACKEND_FEATURE_MANUAL_RENDER (offline and compatible custom backends).
 * out is interleaved stereo float32 (frames * 2); out may be NULL only when
 * frames == 0, which drains the bounded event budget without advancing time.
 * Must not run concurrently with other renders or destroy(). Never allocates.
 * Returns ECH_OK, ECH_ERR_INVALID, or ECH_ERR_UNSUPPORTED. */
ECH_API int ech_render(ech *engine, float *out, uint32_t frames,
                       uint64_t anchor_ns);

/* Built-in voice layer. Play validates descriptors (channels 1/2, finite
 * gain/pitch, sanitized distances/loops) and enqueues a PLAY event; returns a
 * nonzero voice id once enqueued, or 0. ech_play_now() uses timestamp 0
 * (immediate); ech_play_at() is an explicit alias for ech_play(). Stop,
 * stop_all, and update return ECH_OK, ECH_ERR_INVALID, ECH_ERR_FULL, or
 * ECH_ERR_UNSUPPORTED. On a silent/fallback handle these calls are validated
 * no-ops; on an active renderer without ECH_RENDERER_CAP_PCM_SOURCES they
 * return ECH_ERR_UNSUPPORTED. Update fields are sanitized like play; priority
 * is fixed at play time. All are one producer thread. */
ECH_API ech_voice ech_play(ech *engine, const ech_play_desc *desc,
                           uint64_t timestamp_ns);
ECH_API ech_voice ech_play_now(ech *engine, const ech_play_desc *desc);
ECH_API ech_voice ech_play_at(ech *engine, const ech_play_desc *desc,
                              uint64_t timestamp_ns);
ECH_API int ech_stop(ech *engine, ech_voice voice);
ECH_API int ech_stop_all(ech *engine);
ECH_API int ech_update_voice(ech *engine, ech_voice voice,
                             const ech_voice_update *update);
ECH_API int ech_set_voice_position(ech *engine, ech_voice voice,
                                   ech_vec3 position);
ECH_API int ech_set_voice_gain(ech *engine, ech_voice voice, float gain);
ECH_API int ech_set_voice_pitch(ech *engine, ech_voice voice, float pitch);

/* Event-ring drops and renderer-reported dropped voices (any thread). */
ECH_API uint64_t ech_dropped_commands(const ech *engine);
ECH_API uint64_t ech_dropped_voices(const ech *engine);

/* Engine-owned stable error string, or NULL when healthy / deliberately
 * silent. Safe from any thread. ech_last_error() returns the most relevant
 * error (renderer, backend, or unavailable reason), or NULL when healthy. */
ECH_API const char *ech_backend_error(const ech *engine);
ECH_API const char *ech_last_error(const ech *engine);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_H */
