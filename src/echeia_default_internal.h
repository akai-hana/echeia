/* SPDX-License-Identifier: MPL-2.0 */
/* Private state and DSP declarations for the built-in default renderer. */
#ifndef ECHEIA_DEFAULT_INTERNAL_H
#define ECHEIA_DEFAULT_INTERNAL_H

#include "echeia_internal.h"

/* Covers the maximum 0.65 ms interaural delay at 192 kHz (125 frames). */
#define ECH_ITD_DELAY_FRAMES 128u
#define ECH_ITD_MASK (ECH_ITD_DELAY_FRAMES - 1u)
#define ECH_CONTROL_SMOOTH_SECONDS 0.005
#define ECH_STOP_FADE_SECONDS 0.002

typedef enum ech_voice_state {
    ECH_VOICE_FREE = 0,
    ECH_VOICE_PENDING = 1,
    ECH_VOICE_PLAYING = 2,
    ECH_VOICE_STOPPING = 3
} ech_voice_state;

typedef enum ech_spatial_control {
    ECH_SPATIAL_ATT = 0,
    ECH_SPATIAL_GAIN_L,
    ECH_SPATIAL_GAIN_R,
    ECH_SPATIAL_LP_L,
    ECH_SPATIAL_LP_R,
    ECH_SPATIAL_DELAY_L,
    ECH_SPATIAL_DELAY_R,
    ECH_SPATIAL_HIGH_GAIN,
    ECH_SPATIAL_CONTROL_COUNT
} ech_spatial_control;

typedef struct ech_ramp {
    float current;
    float step;
    float target;
} ech_ramp;

static inline float ech_smooth_frames_for_rate(uint32_t sample_rate) {
    const double frames = ECH_CONTROL_SMOOTH_SECONDS * (double)sample_rate;
    return frames < 1.0 ? 1.0f : (float)frames;
}

static inline void ech_ramp_reset(ech_ramp *ramp, float value) {
    ramp->current = value;
    ramp->step = 0.0f;
    ramp->target = value;
}

/* Retarget a linear control only when the requested target actually changes.
 * The step spans a fixed duration independent of the render block size. */
static inline void ech_ramp_retarget(ech_ramp *ramp, float new_target,
                                     float frames) {
    if (new_target == ramp->target) return;
    ramp->target = new_target;
    const float delta =
        (float)(((double)new_target - (double)ramp->current) / (double)frames);
    if (delta == 0.0f) {
        ramp->current = new_target;
        ramp->step = 0.0f;
    } else {
        ramp->step = delta;
    }
}

static inline void ech_ramp_advance(ech_ramp *ramp) {
    if (ramp->step == 0.0f) {
        ramp->current = ramp->target;
        return;
    }
    const float next = ramp->current + ramp->step;
    if ((ramp->step > 0.0f && next >= ramp->target) ||
        (ramp->step < 0.0f && next <= ramp->target)) {
        ramp->current = ramp->target;
        ramp->step = 0.0f;
    } else {
        ramp->current = next;
    }
}

typedef struct ech_voice_slot {
    ech_voice_state state;
    uint64_t id;
    uint32_t priority;
    uint64_t start_order;

    ech_pcm pcm;
    uint32_t loop_start;
    uint32_t loop_end;
    uint8_t looped;
    double cursor;
    ech_ramp pitch;

    uint64_t pending_trigger_ns;
    uint32_t start_frame;

    ech_ramp gain;

    uint32_t stop_remaining;
    uint32_t stop_total;

    uint32_t spatial;
    ech_vec3 position;
    float min_distance;
    float max_distance;

    int spatial_initialized;
    int spatial_has_basis;
    ech_listener_basis spatial_basis;
    ech_ramp spatial_ctl[ECH_SPATIAL_CONTROL_COUNT];

    float itd_line[ECH_ITD_DELAY_FRAMES];
    uint32_t itd_write;
    float head_lp_l;
    float head_lp_r;
    float shelf_lp_state;
} ech_voice_slot;

typedef struct ech_default_state {
    uint32_t sample_rate;
    uint32_t voice_count;
    uint64_t start_order;
    ech_voice_slot *voices;
    _Atomic uint64_t dropped_voices;
    int listener_basis_valid;
    ech_listener listener_snapshot;
    ech_listener_basis listener_basis;
} ech_default_state;

ECH_INTERNAL_API ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority);

ECH_INTERNAL_API void ech_mix_voice(ech_default_state *state, ech_voice_slot *voice,
                   const ech_listener_basis *basis, float *out,
                   uint32_t frames, uint32_t start_frame);

ECH_INTERNAL_API void ech_master_process(float *out, uint32_t frames, float master_gain);

ECH_INTERNAL_API const ech_renderer *ech_default_renderer_descriptor(void);

#endif /* ECHEIA_DEFAULT_INTERNAL_H */
