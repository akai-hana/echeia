/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Internal contract shared by the core, platform backends, and tests.
 * Not installed; public callers use echeia.h.
 */
#ifndef ECHEIA_INTERNAL_H
#define ECHEIA_INTERNAL_H

#include "echeia.h"

#include <float.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define ECH_CMD_CAPACITY 2048u
#define ECH_CMD_MASK (ECH_CMD_CAPACITY - 1u)
#define ECH_REASON_CAPACITY 256u
#define ECH_ITD_DELAY_FRAMES 256u
#define ECH_ITD_MASK (ECH_ITD_DELAY_FRAMES - 1u)
#define ECH_MIN_SAMPLE_RATE 8000u
#define ECH_MAX_SAMPLE_RATE 192000u
#define ECH_MIN_BUFFER_FRAMES 32u
#define ECH_MAX_BUFFER_FRAMES 2048u
#define ECH_MAX_VOICES_LIMIT 256u
#define ECH_MAX_GAIN 8.0f
#define ECH_MIN_PITCH 0.0625f
#define ECH_MAX_PITCH 16.0f

#if defined(_MSC_VER)
#define ECH_ALIGNAS(n) __declspec(align(n))
#else
#define ECH_ALIGNAS(n) _Alignas(n)
#endif

/* Portable flush-to-zero helper: rejects non-finite values and flushes
 * subnormals below FLT_MIN to 0. */
static inline float ech_clean_f32(float value) {
    if (!isfinite(value)) return 0.0f;
    if (value > -FLT_MIN && value < FLT_MIN) return 0.0f;
    return value;
}

static inline float ech_clampf(float value, float lo, float hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

/* ------------------------------------------------------------------------- */
/* Lock-free SPSC command ring                                               */
/* ------------------------------------------------------------------------- */

typedef enum ech_cmd_type {
    ECH_CMD_PLAY = 1,
    ECH_CMD_STOP = 2,
    ECH_CMD_STOP_ALL = 3,
    ECH_CMD_UPDATE_VOICE = 4
} ech_cmd_type;

typedef struct ech_play_payload {
    ech_pcm pcm; /* sanitized copy, including loop range */
    ech_vec3 position;
    float gain;
    float pitch;
    float min_distance;
    float max_distance;
    uint8_t spatial;
    uint8_t priority;
} ech_play_payload;

typedef struct ech_command {
    uint8_t type;
    uint64_t voice;
    uint64_t timestamp_ns; /* PLAY trigger; 0 = immediate */
    union {
        ech_play_payload play;
        ech_voice_update update;
    } as;
} ech_command;

typedef struct ech_cmd_ring {
    ECH_ALIGNAS(64) ech_command slots[ECH_CMD_CAPACITY];
    ECH_ALIGNAS(64) _Atomic uint64_t head; /* producer-owned write index */
    ECH_ALIGNAS(64) _Atomic uint64_t tail; /* consumer-owned read index */
    ECH_ALIGNAS(64) _Atomic uint64_t dropped;
} ech_cmd_ring;

void ech_cmd_ring_init(ech_cmd_ring *ring);
int ech_cmd_ring_push(ech_cmd_ring *ring, const ech_command *command);
int ech_cmd_ring_pop(ech_cmd_ring *ring, ech_command *out);
uint64_t ech_cmd_ring_dropped(const ech_cmd_ring *ring);

/* ------------------------------------------------------------------------- */
/* Listener triple buffer                                                    */
/* ------------------------------------------------------------------------- */

typedef struct ech_listener_tb {
    ECH_ALIGNAS(64) ech_listener slots[3];
    ECH_ALIGNAS(64) _Atomic uint32_t state; /* index << 1 | dirty */
    uint32_t back;  /* producer-owned */
    uint32_t front; /* consumer-owned */
} ech_listener_tb;

void ech_listener_tb_init(ech_listener_tb *tb, const ech_listener *initial);
void ech_listener_tb_publish(ech_listener_tb *tb,
                             const ech_listener *listener);
void ech_listener_tb_read(ech_listener_tb *tb, ech_listener *out);

typedef struct ech_listener_basis {
    ech_vec3 position;
    ech_vec3 forward;
    ech_vec3 up;
    ech_vec3 right;
} ech_listener_basis;

void ech_listener_default(ech_listener *listener);
int ech_listener_sanitize(const ech_listener *input,
                          const ech_listener *last_valid,
                          ech_listener *out);
ech_listener_basis ech_compute_listener_basis(const ech_listener *listener);

/* ------------------------------------------------------------------------- */
/* Time helpers                                                              */
/* ------------------------------------------------------------------------- */

/* Signed wrap-safe difference timestamp - anchor in nanoseconds. */
int64_t ech_time_delta_ns(uint64_t timestamp_ns, uint64_t anchor_ns);
/* Round(delta_ns * sample_rate / 1e9) for delta_ns > 0. */
uint64_t ech_timestamp_frame_offset(int64_t delta_ns, uint32_t sample_rate);

/* ------------------------------------------------------------------------- */
/* Voice table                                                               */
/* ------------------------------------------------------------------------- */

typedef enum ech_voice_state {
    ECH_VOICE_FREE = 0,
    ECH_VOICE_PENDING = 1,
    ECH_VOICE_PLAYING = 2,
    ECH_VOICE_STOPPING = 3
} ech_voice_state;

typedef struct ech_voice_slot {
    ech_voice_state state;
    uint64_t id;
    uint32_t priority;
    uint64_t start_order;

    ech_pcm pcm;
    uint32_t loop_start;
    uint32_t loop_end;
    uint8_t looped;
    double cursor; /* source frame position, double precision */
    float pitch_current;
    float pitch_target;
    float step_src; /* source frames per output sample */

    uint64_t pending_trigger_ns;
    uint32_t start_frame; /* sub-buffer start offset for the current period */

    float gain_current;
    float gain_target;

    uint32_t stop_remaining;
    uint32_t stop_total;

    uint32_t spatial;
    ech_vec3 position;
    float min_distance;
    float max_distance;

    int spatial_initialized;
    float ctl_att, ctl_att_step;
    float ctl_gain_l, ctl_gain_l_step;
    float ctl_gain_r, ctl_gain_r_step;
    float ctl_lp_l, ctl_lp_l_step;
    float ctl_lp_r, ctl_lp_r_step;
    float ctl_delay_l, ctl_delay_l_step;
    float ctl_delay_r, ctl_delay_r_step;
    float ctl_high_gain, ctl_high_gain_step;

    float itd_line[ECH_ITD_DELAY_FRAMES];
    uint32_t itd_write;
    float head_lp_l;
    float head_lp_r;
    float shelf_lp_state;
} ech_voice_slot;

/* Select a free slot, or the lowest-priority/oldest victim if the incoming
 * priority is at least the victim's. Returns NULL when the incoming voice
 * should be dropped because every active voice has higher priority. */
ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority);

/* ------------------------------------------------------------------------- */
/* Engine and backend contract                                               */
/* ------------------------------------------------------------------------- */

typedef struct ech_backend_ops {
    const char *name;
    int (*start)(ech *engine, char *err, size_t err_cap);
    void (*stop)(ech *engine);
} ech_backend_ops;

struct ech {
    ech_capabilities caps;
    char reason[ECH_REASON_CAPACITY];
    ech_config config;

    const ech_backend_ops *ops;
    void *backend;
    ech_backend resolved_backend;

    ech_cmd_ring ring;
    ech_listener_tb listener_tb;
    ech_listener last_listener; /* producer-owned, always normalized/valid */
    _Atomic float master_gain;

    ech_voice_slot *voices;
    uint32_t voice_count;

    uint64_t next_voice_id; /* producer-owned */
    uint64_t start_order;   /* consumer-owned */
    uint64_t dropped_voices_internal;
};

/* Single mixer entry used by offline and real backends. Renders interleaved
 * stereo float32 at engine->caps.sample_rate for frames output frames whose
 * frame 0 corresponds to anchor_ns. Never allocates or locks. */
void ech_core_render(ech *engine, float *out, uint32_t frames,
                     uint64_t anchor_ns);

/* Voice DSP entry used by ech_core_render. Mixes frames [start_frame, frames)
 * of the current period; marks the voice FREE when finished. */
void ech_mix_voice(ech *engine, ech_voice_slot *voice,
                   const ech_listener_basis *basis, float *out,
                   uint32_t frames, uint32_t start_frame);

/* Apply master gain, hard limiter, finite check, and denormal flush. */
void ech_master_process(float *out, uint32_t frames, float master_gain);

/* Void temp release after render. */

extern const ech_backend_ops ech_offline_ops;
#ifdef ECHEIA_HAS_PIPEWIRE
extern const ech_backend_ops ech_pipewire_ops;
#endif
#ifdef ECHEIA_HAS_ALSA
extern const ech_backend_ops ech_alsa_ops;
#endif
#ifdef ECHEIA_HAS_WASAPI
extern const ech_backend_ops ech_wasapi_ops;
#endif
#ifdef ECHEIA_HAS_COREAUDIO
extern const ech_backend_ops ech_coreaudio_ops;
#endif

#endif /* ECHEIA_INTERNAL_H */
