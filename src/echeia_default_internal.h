/* SPDX-License-Identifier: MPL-2.0 */
/* Private state and DSP declarations for the built-in default renderer. */
#ifndef ECHEIA_DEFAULT_INTERNAL_H
#define ECHEIA_DEFAULT_INTERNAL_H

#include "echeia_internal.h"

#define ECH_ITD_DELAY_FRAMES 256u
#define ECH_ITD_MASK (ECH_ITD_DELAY_FRAMES - 1u)
#define ECH_CONTROL_SMOOTH_SECONDS 0.005
#define ECH_STOP_FADE_SECONDS 0.002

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
    double cursor;
    float pitch_current;
    float pitch_target;
    float pitch_step;
    float step_src;

    uint64_t pending_trigger_ns;
    uint32_t start_frame;

    float gain_current;
    float gain_target;
    float gain_step;

    uint32_t stop_remaining;
    uint32_t stop_total;

    uint32_t spatial;
    ech_vec3 position;
    float min_distance;
    float max_distance;

    int spatial_initialized;
    float ctl_att, ctl_att_step, ctl_att_target;
    float ctl_gain_l, ctl_gain_l_step, ctl_gain_l_target;
    float ctl_gain_r, ctl_gain_r_step, ctl_gain_r_target;
    float ctl_lp_l, ctl_lp_l_step, ctl_lp_l_target;
    float ctl_lp_r, ctl_lp_r_step, ctl_lp_r_target;
    float ctl_delay_l, ctl_delay_l_step, ctl_delay_l_target;
    float ctl_delay_r, ctl_delay_r_step, ctl_delay_r_target;
    float ctl_high_gain, ctl_high_gain_step, ctl_high_gain_target;

    float itd_line[ECH_ITD_DELAY_FRAMES];
    uint32_t itd_write;
    float head_lp_l;
    float head_lp_r;
    float shelf_lp_state;
} ech_voice_slot;

typedef struct ech_default_state {
    uint32_t sample_rate;
    uint32_t max_voices;
    uint32_t voice_count;
    uint64_t start_order;
    ech_voice_slot *voices;
    _Atomic uint64_t dropped_voices;
} ech_default_state;

ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority);

void ech_mix_voice(ech_default_state *state, ech_voice_slot *voice,
                   const ech_listener_basis *basis, float *out,
                   uint32_t frames, uint32_t start_frame);

void ech_master_process(float *out, uint32_t frames, float master_gain);

const ech_renderer *ech_default_renderer_descriptor(void);

#endif /* ECHEIA_DEFAULT_INTERNAL_H */
