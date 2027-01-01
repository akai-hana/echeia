/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia renderer ABI, version 3.
 *
 * A renderer owns audio generation for each block. The transport owns backend
 * callbacks, the render clock, event ring, listener snapshots, chunking, and
 * the final output guard. Transport output is always interleaved stereo
 * float32; init must advertise ECH_RENDER_FORMAT_F32_INTERLEAVED and 2
 * channels, and the transport rejects incompatible renderers.
 *
 * Threading: init/shutdown run on the owner thread outside audio callbacks.
 * process runs on the active audio thread, must be real-time safe (no
 * allocation, locking, I/O, logging, compilation, or unbounded work), and must
 * accept 0..max_block_frames frames (0 = unlimited). A frames == 0 block with
 * out == NULL drains events and must not advance renderer timeline state.
 * stats, when present, may be called from any thread and must be lock-free and
 * thread-safe.
 */
#ifndef ECHEIA_RENDERER_H
#define ECHEIA_RENDERER_H

#include "echeia.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ECH_RENDERER_ABI_VERSION 3u
/* Largest user/core event payload. The built-in voice commands fit in 80
 * bytes, keeping the ring compact for embedded and multi-engine use. */
#define ECH_RENDER_EVENT_PAYLOAD_MAX 80u
#define ECH_RENDER_EVENT_USER_MIN 0x10000u

#define ECH_RENDER_FORMAT_F32_INTERLEAVED 1u

#define ECH_RENDERER_CAP_PCM_SOURCES (1u << 0)
/* Renderer guarantees output is already finite, clamped to [-1, 1], and
 * denormal-free; the transport skips its redundant final guard pass. */
#define ECH_RENDERER_CAP_OUTPUT_GUARDED (1u << 1)

/* Core event types; user/renderer types start at ECH_RENDER_EVENT_USER_MIN. */
#define ECH_RENDER_EVENT_PLAY 1u
#define ECH_RENDER_EVENT_STOP 2u
#define ECH_RENDER_EVENT_STOP_ALL 3u
#define ECH_RENDER_EVENT_UPDATE_VOICE 4u

typedef struct ech_render_event {
    uint32_t type;
    uint32_t payload_size;
    uint64_t timestamp_ns;
    uint64_t sequence;
    union {
        uint64_t alignment;
        void *pointer;
        unsigned char bytes[ECH_RENDER_EVENT_PAYLOAD_MAX];
    } payload;
} ech_render_event;

typedef struct ech_render_play_event {
    ech_voice voice;
    ech_pcm pcm;
    ech_vec3 position;
    float gain;
    float pitch;
    float min_distance;
    float max_distance;
    uint8_t spatial;
    uint8_t priority;
} ech_render_play_event;

typedef struct ech_render_voice_event {
    ech_voice voice;
} ech_render_voice_event;

typedef struct ech_render_update_event {
    ech_voice voice;
    ech_voice_update update;
} ech_render_update_event;

typedef struct ech_renderer_init {
    uint32_t abi_version;
    uint32_t sample_rate;       /* effective engine rate */
    uint32_t buffer_frames;     /* effective period metadata */
    uint32_t channels;          /* transport requests 2 */
    uint32_t format;            /* transport requests F32 interleaved */
    uint32_t max_voices;        /* configured engine voice bound */
} ech_renderer_init;

typedef struct ech_renderer_info {
    uint32_t max_block_frames;        /* 0 = unlimited */
    uint32_t preferred_block_frames;  /* 0 = no preference */
    uint32_t format;                  /* negotiated; must be F32 interleaved */
    uint32_t channels;                /* negotiated; must be 2 */
    uint32_t caps;                    /* ECH_RENDERER_CAP_* mask */
} ech_renderer_info;

typedef struct ech_renderer_stats {
    uint64_t dropped_voices;
} ech_renderer_stats;

typedef struct ech_render_block {
    float *out;                       /* interleaved stereo, NULL when frames=0 */
    uint32_t frames;
    uint64_t frame_index;             /* absolute output frame of out[0] */
    uint64_t anchor_ns;               /* presentation time of out[0] */
    float master_gain;                /* sanitized global gain */
    const ech_render_event *events;
    uint32_t event_count;
    ech_listener listener;            /* sanitized listener snapshot */
} ech_render_block;

typedef struct ech_renderer {
    uint32_t abi_version;
    const char *name;
    void *state; /* initial state; init receives &state and may replace it */
    int (*init)(void **state, const ech_renderer_init *cfg,
                ech_renderer_info *info, char *err, size_t err_cap);
    int (*process)(void *state, const ech_render_block *block);
    void (*shutdown)(void *state);
    /* Optional. Used by ech_dropped_voices(); may be NULL. */
    void (*stats)(void *state, ech_renderer_stats *out);
} ech_renderer;

/* renderer == NULL selects the built-in default renderer; if this build has
 * no default renderer, creation fails with a clear error. The descriptor is
 * copied; init owns resources it creates via *state and shutdown releases
 * them (including any replacement of descriptor state). */
ECH_API struct ech *ech_create_with_renderer_ex(const struct ech_config *config,
                                                const ech_renderer *renderer,
                                                char *err, size_t err_cap);
ECH_API struct ech *ech_create_with_renderer(const struct ech_config *config,
                                             const ech_renderer *renderer);

/* Single-producer event posting. type >= ECH_RENDER_EVENT_USER_MIN; returns
 * ECH_OK, ECH_ERR_INVALID, ECH_ERR_UNSUPPORTED (no active renderer or failed),
 * or ECH_ERR_FULL (ring full; increments ech_dropped_commands()). */
ECH_API int ech_post_render_event(struct ech *engine, uint32_t type,
                                  const void *payload, uint32_t payload_size,
                                  uint64_t timestamp_ns);

/* Active renderer diagnostics; NULL when none is active. Pointers remain
 * valid until destroy() (renderer_error becomes stable once published). */
ECH_API const ech_renderer_info *ech_renderer_info_get(
    const struct ech *engine);
ECH_API const char *ech_renderer_name(const struct ech *engine);
ECH_API const char *ech_renderer_error(const struct ech *engine);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_RENDERER_H */
