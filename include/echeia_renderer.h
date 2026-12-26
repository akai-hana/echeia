/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia optional renderer ABI (1.x additive).
 *
 * A renderer owns the complete per-block audio graph and writes interleaved
 * stereo float32 output. Echeia's transport owns the backend/device, the
 * render clock and anchors, the bounded SPSC event queue, listener snapshots,
 * block splitting, and the final finite/range output guard.
 *
 * All callbacks except process() run on the engine owner thread outside the
 * audio callback. process() runs on the active backend's render thread (or
 * the OFFLINE caller thread) and must not allocate, lock, perform file I/O,
 * log, compile code, or run unbounded work. A renderer must accept any frame
 * count from 0 through its advertised maximum (0 means unlimited). A frames
 * value of 0 is an event-drain call with out == NULL and must not advance
 * internal musical/output time; events still arrive normally.
 */
#ifndef ECHEIA_RENDERER_H
#define ECHEIA_RENDERER_H

#include "echeia.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ech;

#define ECH_RENDERER_ABI_VERSION 1u
#define ECH_RENDER_EVENT_PAYLOAD_MAX 128u
#define ECH_RENDER_EVENT_USER_MIN 0x10000u

#define ECH_RENDER_FORMAT_F32_INTERLEAVED 1u

#define ECH_RENDERER_CAP_PCM_SOURCES (1u << 0)

/* Core-reserved event types. User/renderer event types start at
 * ECH_RENDER_EVENT_USER_MIN. */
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
        max_align_t alignment;
        unsigned char bytes[ECH_RENDER_EVENT_PAYLOAD_MAX];
    } payload;
} ech_render_event;

/* Core event payload for ECH_RENDER_EVENT_PLAY. The voice id and sanitized
 * play fields are those used by the default renderer. pcm memory remains
 * caller-owned and immutable while the voice can reference it. */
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
    uint32_t sample_rate;          /* effective engine rate */
    uint32_t buffer_frames;        /* effective/requested period metadata */
    uint32_t channels;             /* always 2 */
    uint32_t format;               /* ECH_RENDER_FORMAT_F32_INTERLEAVED */
    uint32_t max_voices;           /* configured engine voice bound */
} ech_renderer_init;

typedef struct ech_renderer_info {
    uint32_t max_block_frames;       /* 0 = unlimited */
    uint32_t preferred_block_frames; /* advisory, may be 0 */
    uint32_t caps;                   /* ECH_RENDERER_CAP_* mask */
} ech_renderer_info;

typedef struct ech_render_block {
    float *out;                    /* interleaved stereo, frames * 2; NULL at 0 */
    uint32_t frames;               /* 0 = event drain only */
    uint64_t frame_index;          /* absolute output frame of out[0] */
    uint64_t anchor_ns;            /* presentation estimate of out[0] */
    float master_gain;             /* sanitized current global gain */
    const ech_render_event *events;
    uint32_t event_count;
    ech_listener listener;         /* current sanitized listener snapshot */
} ech_render_block;

typedef struct ech_renderer {
    uint32_t abi_version;
    const char *name;
    void *state;                   /* caller-owned; must outlive engine */
    int (*init)(void *state, const ech_renderer_init *cfg,
                ech_renderer_info *info, char *err, size_t err_cap);
    int (*process)(void *state, const ech_render_block *block);
    void (*shutdown)(void *state);
} ech_renderer;

/* Additive creation entry point. renderer == NULL selects the built-in
 * default renderer (same behavior as ech_create). Echeia copies the renderer
 * descriptor but never owns/frees its state. Returns NULL for invalid config
 * or an unsupported/faulty renderer; backend startup failure keeps the usual
 * ECH_BACKEND_NONE fallback when backend selection itself can fall back. */
struct ech *ech_create_with_renderer(const struct ech_config *config,
                                     const ech_renderer *renderer);

/* Single-producer event posting. type must be >= ECH_RENDER_EVENT_USER_MIN;
 * timestamp_ns uses ech_now_ns time (0 means immediate). Returns ECH_OK,
 * ECH_ERR_INVALID, ECH_ERR_UNSUPPORTED (no active renderer or renderer
 * failure latched), or ECH_ERR_FULL (ring full; increments
 * ech_dropped_commands()). payload may be NULL only when payload_size == 0. */
int ech_post_render_event(struct ech *engine, uint32_t type,
                          const void *payload, uint32_t payload_size,
                          uint64_t timestamp_ns);

/* Active renderer diagnostics. NULL when no renderer is active. The info is
 * immutable until destroy; the error pointer is stable and valid until
 * destroy once published. */
const ech_renderer_info *ech_renderer_info_get(const struct ech *engine);
const char *ech_renderer_name(const struct ech *engine);
const char *ech_renderer_error(const struct ech *engine);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_RENDERER_H */
