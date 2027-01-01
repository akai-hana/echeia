/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia voice mixer: wide-precision linear resampling, loops, gain smoothing,
 * distance attenuation, lightweight binaural spatialization (ITD fractional
 * delay + ILD head-shadow low-pass + elevation spectral tilt), denormal
 * flushing, and master limiter.
 */
#include "echeia_default_internal.h"

#define ECH_PI 3.14159265358979323846
#define ECH_MIN_DISTANCE_EPS 1e-6
#define ECH_ITD_SECONDS 0.00065
#define ECH_MIN_CUTOFF_HZ 20.0
#define ECH_MAX_CUTOFF_RATIO 0.45
#define ECH_SHADOW_MAX_FC_HZ 18000.0
#define ECH_SHADOW_MIN_FC_HZ 1800.0
#define ECH_DISTANCE_FADE_START 0.9
#define ECH_PAN_SIDE_WIDTH 0.5
#define ECH_ELEVATION_HIGH_GAIN 0.35
#define ECH_SHELF_SIGMA 0.6f
#define ECH_SHELF_CUTOFF_HZ 6000.0

static double clamp_unit(double value) {
    if (value < -1.0) return -1.0;
    if (value > 1.0) return 1.0;
    return value;
}

static float read_delay_line(const float *line, uint32_t write_pos,
                             float delay) {
    double pos = (double)write_pos - (double)delay;
    while (pos < 0.0) pos += (double)ECH_ITD_DELAY_FRAMES;
    while (pos >= (double)ECH_ITD_DELAY_FRAMES) {
        pos -= (double)ECH_ITD_DELAY_FRAMES;
    }
    const uint32_t i0 = (uint32_t)pos & ECH_ITD_MASK;
    const float frac = (float)(pos - (double)(uint32_t)pos);
    const uint32_t i1 = (i0 + 1u) & ECH_ITD_MASK;
    return line[i0] + (line[i1] - line[i0]) * frac;
}

static float lp_coeff_for_cutoff(double cutoff_hz, uint32_t sample_rate) {
    const double max_cutoff = ECH_MAX_CUTOFF_RATIO * (double)sample_rate;
    if (cutoff_hz < ECH_MIN_CUTOFF_HZ) cutoff_hz = ECH_MIN_CUTOFF_HZ;
    if (cutoff_hz > max_cutoff) cutoff_hz = max_cutoff;
    const double a = 1.0 - exp(-2.0 * ECH_PI * cutoff_hz /
                               (double)sample_rate);
    if (a < 0.0) return 0.0f;
    if (a > 1.0) return 1.0f;
    return (float)a;
}

typedef struct spatial_projection {
    double distance;
    double pan;
    double elevation;
} spatial_projection;

static void spatial_project(const ech_voice_slot *voice,
                            const ech_listener_basis *basis,
                            spatial_projection *out) {
    const double rx = (double)voice->position.x - (double)basis->position.x;
    const double ry = (double)voice->position.y - (double)basis->position.y;
    const double rz = (double)voice->position.z - (double)basis->position.z;
    const double distance = sqrt(rx * rx + ry * ry + rz * rz);
    const double denom =
        distance > ECH_MIN_DISTANCE_EPS ? distance : ECH_MIN_DISTANCE_EPS;
    const double x = rx * (double)basis->right.x +
                     ry * (double)basis->right.y +
                     rz * (double)basis->right.z;
    const double y = rx * (double)basis->up.x + ry * (double)basis->up.y +
                     rz * (double)basis->up.z;

    out->distance = distance;
    out->pan = clamp_unit(x / denom);
    out->elevation = clamp_unit(y / denom);
}

static double distance_attenuation(const ech_voice_slot *voice,
                                   double distance) {
    const double min_d = (double)voice->min_distance;
    const double max_d = (double)voice->max_distance;
    if (distance >= max_d) return 0.0;
    const double d0 = distance > min_d ? distance : min_d;
    const double base = min_d / d0;
    double fade = 1.0;
    const double fade_start = max_d * ECH_DISTANCE_FADE_START;
    if (distance > fade_start) {
        const double fade_span = max_d - fade_start;
        fade = fade_span > 0.0 ? (max_d - distance) / fade_span : 0.0;
        fade = clamp_unit(fade);
    }
    return base * fade;
}

static void spatial_shadow_amounts(double pan, double *left, double *right) {
    *left = pan > 0.0 ? pan : 0.0;
    *right = pan < 0.0 ? -pan : 0.0;
}

static void spatial_filter_targets(double pan, uint32_t rate, float *lp_l,
                                   float *lp_r) {
    double shadow_l;
    double shadow_r;
    spatial_shadow_amounts(pan, &shadow_l, &shadow_r);
    const double max_fc_l =
        ECH_SHADOW_MAX_FC_HZ +
        (ECH_SHADOW_MIN_FC_HZ - ECH_SHADOW_MAX_FC_HZ) * shadow_l;
    const double max_fc_r =
        ECH_SHADOW_MAX_FC_HZ +
        (ECH_SHADOW_MIN_FC_HZ - ECH_SHADOW_MAX_FC_HZ) * shadow_r;
    *lp_l = lp_coeff_for_cutoff(max_fc_l, rate);
    *lp_r = lp_coeff_for_cutoff(max_fc_r, rate);
}

static void spatial_delay_targets(double pan, uint32_t rate, float *delay_l,
                                  float *delay_r) {
    double shadow_l;
    double shadow_r;
    spatial_shadow_amounts(pan, &shadow_l, &shadow_r);
    const double max_itd = ECH_ITD_SECONDS * (double)rate;
    const double max_delay = (double)(ECH_ITD_DELAY_FRAMES - 2u);
    double left = shadow_l * max_itd;
    double right = shadow_r * max_itd;
    if (left > max_delay) left = max_delay;
    if (right > max_delay) right = max_delay;
    *delay_l = (float)left;
    *delay_r = (float)right;
}

static void spatial_gain_targets(double pan, double elev, float *gain_l,
                                 float *gain_r, float *high_gain) {
    *gain_l = (float)sqrt(0.5 * (1.0 - ECH_PAN_SIDE_WIDTH * pan));
    *gain_r = (float)sqrt(0.5 * (1.0 + ECH_PAN_SIDE_WIDTH * pan));
    *high_gain = (float)(1.0 + ECH_ELEVATION_HIGH_GAIN * elev);
}

static void spatial_smooth_targets(ech_voice_slot *voice,
                                   const float targets[ECH_SPATIAL_CONTROL_COUNT],
                                   uint32_t rate) {
    if (!voice->spatial_initialized) {
        for (uint32_t i = 0; i < ECH_SPATIAL_CONTROL_COUNT; ++i) {
            ech_ramp_reset(&voice->spatial_ctl[i], targets[i]);
        }
        voice->spatial_initialized = 1;
        return;
    }

    const float frames = ech_smooth_frames_for_rate(rate);
    for (uint32_t i = 0; i < ECH_SPATIAL_CONTROL_COUNT; ++i) {
        ech_ramp_retarget(&voice->spatial_ctl[i], targets[i], frames);
    }
}

static int vec3_equal(ech_vec3 a, ech_vec3 b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

static int basis_equal(const ech_listener_basis *a,
                       const ech_listener_basis *b) {
    return vec3_equal(a->position, b->position) &&
           vec3_equal(a->forward, b->forward) && vec3_equal(a->up, b->up) &&
           vec3_equal(a->right, b->right);
}

static void mix_voice_spatial_setup(ech_voice_slot *voice,
                                    const ech_listener_basis *basis,
                                    uint32_t rate) {
    if (voice->spatial_has_basis &&
        basis_equal(&voice->spatial_basis, basis)) {
        return;
    }
    voice->spatial_basis = *basis;
    voice->spatial_has_basis = 1;

    spatial_projection projection;
    spatial_project(voice, basis, &projection);

    const double att = distance_attenuation(voice, projection.distance);
    float lp_l;
    float lp_r;
    spatial_filter_targets(projection.pan, rate, &lp_l, &lp_r);
    float delay_l;
    float delay_r;
    spatial_delay_targets(projection.pan, rate, &delay_l, &delay_r);
    float gain_l;
    float gain_r;
    float high_gain;
    spatial_gain_targets(projection.pan, projection.elevation, &gain_l,
                         &gain_r, &high_gain);

    const float targets[ECH_SPATIAL_CONTROL_COUNT] = {
        [ECH_SPATIAL_ATT] = (float)att,
        [ECH_SPATIAL_GAIN_L] = gain_l,
        [ECH_SPATIAL_GAIN_R] = gain_r,
        [ECH_SPATIAL_LP_L] = lp_l,
        [ECH_SPATIAL_LP_R] = lp_r,
        [ECH_SPATIAL_DELAY_L] = delay_l,
        [ECH_SPATIAL_DELAY_R] = delay_r,
        [ECH_SPATIAL_HIGH_GAIN] = high_gain,
    };
    spatial_smooth_targets(voice, targets, rate);
}

static bool voice_has_finished(const ech_voice_slot *voice,
                               const ech_pcm *pcm) {
    if (voice->state == ECH_VOICE_STOPPING) return voice->stop_remaining == 0;
    return !voice->looped && voice->cursor >= (double)pcm->frame_count;
}

static void normalize_voice_cursor(ech_voice_slot *voice) {
    if (voice->looped && voice->cursor >= (double)voice->loop_end) {
        const double len = (double)(voice->loop_end - voice->loop_start);
        if (len > 0.0) {
            const double rel = voice->cursor - (double)voice->loop_start;
            if (rel > 0.0) {
                const uint64_t cycles = (uint64_t)(rel / len);
                if (cycles > 0) {
                    voice->cursor -= (double)cycles * len;
                }
            }
            if (voice->cursor >= (double)voice->loop_end) {
                voice->cursor -= len;
            }
        }
    }
    if (voice->cursor < 0.0) voice->cursor = 0.0;
}

static float voice_advance_pitch(ech_voice_slot *voice, double rate_ratio) {
    ech_ramp_advance(&voice->pitch);
    const float step =
        (float)(rate_ratio * (double)voice->pitch.current);
    return (step > 0.0f && isfinite(step)) ? step : 0.0f;
}

static void voice_interpolate(const ech_voice_slot *voice,
                              const ech_pcm *pcm, float *left, float *right) {
    const uint32_t idx = (uint32_t)voice->cursor;
    const float frac = (float)(voice->cursor - (double)idx);
    uint32_t idx2;
    if (voice->looped && idx >= voice->loop_start) {
        idx2 = idx + 1u;
        if (idx2 >= voice->loop_end) idx2 = voice->loop_start;
    } else {
        idx2 = idx + 1u;
    }

    float sl0;
    float sl1;
    float sr0;
    float sr1;
    if (pcm->channels == 1) {
        sl0 = ech_clean_f32(pcm->samples[idx]);
        sl1 = idx2 >= pcm->frame_count
                  ? 0.0f
                  : ech_clean_f32(pcm->samples[idx2]);
        sr0 = sl0;
        sr1 = sl1;
    } else {
        const size_t base = (size_t)idx * 2u;
        sl0 = ech_clean_f32(pcm->samples[base]);
        sr0 = ech_clean_f32(pcm->samples[base + 1u]);
        if (idx2 >= pcm->frame_count) {
            sl1 = 0.0f;
            sr1 = 0.0f;
        } else {
            const size_t base2 = (size_t)idx2 * 2u;
            sl1 = ech_clean_f32(pcm->samples[base2]);
            sr1 = ech_clean_f32(pcm->samples[base2 + 1u]);
        }
    }
    *left = ech_clean_f32(sl0 + (sl1 - sl0) * frac);
    *right = ech_clean_f32(sr0 + (sr1 - sr0) * frac);
}

static float voice_frame_gain(ech_voice_slot *voice) {
    ech_ramp_advance(&voice->gain);
    float fade = 1.0f;
    if (voice->state == ECH_VOICE_STOPPING) {
        if (voice->stop_total > 1u) {
            fade = (float)(voice->stop_remaining - 1u) /
                   (float)(voice->stop_total - 1u);
        } else {
            fade = 0.0f;
        }
    }
    return voice->gain.current * fade;
}

static void mix_spatial_sample(ech_voice_slot *voice, const ech_pcm *pcm,
                               float sl, float sr, float shelf_coeff, float g,
                               float *out_left, float *out_right) {
    const float att = voice->spatial_ctl[ECH_SPATIAL_ATT].current;
    const float gain_l = voice->spatial_ctl[ECH_SPATIAL_GAIN_L].current;
    const float gain_r = voice->spatial_ctl[ECH_SPATIAL_GAIN_R].current;
    if (pcm->channels != 1) {
        *out_left += sl * gain_l * att * g;
        *out_right += sr * gain_r * att * g;
        return;
    }

    const float x = sl;
    const float low =
        voice->shelf_lp_state + shelf_coeff * (x - voice->shelf_lp_state);
    voice->shelf_lp_state = ech_clean_f32(low);
    const float high = x - low;
    const float shaped =
        ech_clean_f32(low +
                      voice->spatial_ctl[ECH_SPATIAL_HIGH_GAIN].current * high);
    const uint32_t w = voice->itd_write & ECH_ITD_MASK;
    voice->itd_line[w] = shaped;
    const float left_delayed =
        read_delay_line(voice->itd_line, w,
                        voice->spatial_ctl[ECH_SPATIAL_DELAY_L].current);
    const float right_delayed =
        read_delay_line(voice->itd_line, w,
                        voice->spatial_ctl[ECH_SPATIAL_DELAY_R].current);
    voice->itd_write = (w + 1u) & ECH_ITD_MASK;

    const float lp_l = voice->spatial_ctl[ECH_SPATIAL_LP_L].current;
    const float lp_r = voice->spatial_ctl[ECH_SPATIAL_LP_R].current;
    const float left_lp = ech_clean_f32(
        voice->head_lp_l + lp_l * (left_delayed - voice->head_lp_l));
    const float right_lp = ech_clean_f32(
        voice->head_lp_r + lp_r * (right_delayed - voice->head_lp_r));
    voice->head_lp_l = left_lp;
    voice->head_lp_r = right_lp;

    *out_left += left_lp * gain_l * att * g;
    *out_right += right_lp * gain_r * att * g;
}

static void advance_spatial_controls(ech_voice_slot *voice) {
    if (!voice->spatial) return;
    for (uint32_t i = 0; i < ECH_SPATIAL_CONTROL_COUNT; ++i) {
        ech_ramp_advance(&voice->spatial_ctl[i]);
    }
}

static bool advance_voice_cursor(ech_voice_slot *voice, const ech_pcm *pcm,
                                 float step) {
    voice->cursor += step;
    bool finished = !voice->looped && voice->cursor >= (double)pcm->frame_count;
    if (voice->state == ECH_VOICE_STOPPING) {
        if (voice->stop_remaining > 0) voice->stop_remaining--;
        if (voice->stop_remaining == 0) finished = true;
    }
    return finished;
}

void ech_mix_voice(ech_default_state *state, ech_voice_slot *voice,
                   const ech_listener_basis *basis, float *out,
                   uint32_t frames, uint32_t start_frame) {
    if (!state || !voice || !out || !basis) return;
    if (start_frame >= frames) return;

    const uint32_t rate = state->sample_rate;
    const ech_pcm *pcm = &voice->pcm;

    if (voice->spatial) {
        mix_voice_spatial_setup(voice, basis, rate);
    }

    float shelf_coeff = ECH_SHELF_SIGMA;
    if (voice->spatial && pcm->channels == 1) {
        shelf_coeff = lp_coeff_for_cutoff(ECH_SHELF_CUTOFF_HZ, rate);
    }
    const double rate_ratio =
        (double)pcm->sample_rate / (double)rate;

    bool finished = voice_has_finished(voice, pcm);
    for (uint32_t frame = start_frame;
         frame < frames && !finished; ++frame) {
        normalize_voice_cursor(voice);

        const float step = voice_advance_pitch(voice, rate_ratio);
        float sl;
        float sr;
        voice_interpolate(voice, pcm, &sl, &sr);
        const float g = voice_frame_gain(voice);
        const size_t obase = (size_t)frame * 2u;
        float *out_left = &out[obase];
        float *out_right = &out[obase + 1u];

        if (!voice->spatial) {
            if (pcm->channels == 1) {
                *out_left += sl * g;
                *out_right += sl * g;
            } else {
                *out_left += sl * g;
                *out_right += sr * g;
            }
        } else {
            mix_spatial_sample(voice, pcm, sl, sr, shelf_coeff, g, out_left,
                               out_right);
            advance_spatial_controls(voice);
        }

        if (advance_voice_cursor(voice, pcm, step)) finished = true;
        if (finished) break;
    }

    if (finished) {
        voice->state = ECH_VOICE_FREE;
    }
}

void ech_master_process(float *out, uint32_t frames, float master_gain) {
    if (!out) return;
    const float gain = ech_sanitize_master_gain(master_gain);
    const size_t count = (size_t)frames * 2u;
    for (size_t i = 0; i < count; ++i) {
        float x = out[i] * gain;
        /* Unlike ech_clean_f32, infinities are clamped here rather than zeroed. */
        if (isnan(x)) {
            x = 0.0f;
        } else {
            x = ech_clampf(x, -1.0f, 1.0f);
            x = ech_flush_denormal(x);
        }
        out[i] = x;
    }
}
