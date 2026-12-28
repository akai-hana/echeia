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
    const double max_cutoff = 0.45 * (double)sample_rate;
    if (cutoff_hz < 20.0) cutoff_hz = 20.0;
    if (cutoff_hz > max_cutoff) cutoff_hz = max_cutoff;
    const double a = 1.0 - exp(-2.0 * ECH_PI * cutoff_hz /
                               (double)sample_rate);
    if (a < 0.0) return 0.0f;
    if (a > 1.0) return 1.0f;
    return (float)a;
}

static float smooth_frames_for_rate(uint32_t rate) {
    const double frames = ECH_CONTROL_SMOOTH_SECONDS * (double)rate;
    if (frames < 1.0) return 1.0f;
    return (float)frames;
}

/* Retarget a linear control only when the requested target actually changes.
 * The step spans a fixed duration independent of the render block size. */
static void smooth_target(float *current, float *step, float *target,
                          float new_target, float frames) {
    if (new_target == *target) return;
    *target = new_target;
    const float delta = (float)(((double)new_target - (double)*current) /
                                (double)frames);
    if (delta == 0.0f) {
        *current = new_target;
        *step = 0.0f;
    } else {
        *step = delta;
    }
}

static void advance_control(float *current, float *step, float target) {
    if (*step == 0.0f) {
        *current = target;
        return;
    }
    const float next = *current + *step;
    if ((*step > 0.0f && next >= target) ||
        (*step < 0.0f && next <= target)) {
        *current = target;
        *step = 0.0f;
    } else {
        *current = next;
    }
}

static void mix_voice_spatial_setup(ech_voice_slot *voice,
                                    const ech_listener_basis *basis,
                                    uint32_t rate) {
    const double rx = (double)voice->position.x - (double)basis->position.x;
    const double ry = (double)voice->position.y - (double)basis->position.y;
    const double rz = (double)voice->position.z - (double)basis->position.z;
    double d = sqrt(rx * rx + ry * ry + rz * rz);
    const double denom = d > ECH_MIN_DISTANCE_EPS ? d : ECH_MIN_DISTANCE_EPS;

    const double x = rx * (double)basis->right.x +
                     ry * (double)basis->right.y +
                     rz * (double)basis->right.z;
    const double y = rx * (double)basis->up.x + ry * (double)basis->up.y +
                     rz * (double)basis->up.z;

    double pan = x / denom;
    if (pan < -1.0) pan = -1.0;
    if (pan > 1.0) pan = 1.0;
    double elev = y / denom;
    if (elev < -1.0) elev = -1.0;
    if (elev > 1.0) elev = 1.0;

    const double min_d = (double)voice->min_distance;
    const double max_d = (double)voice->max_distance;
    double att = 0.0;
    if (d < max_d) {
        const double d0 = d > min_d ? d : min_d;
        double base = min_d / d0;
        double fade = 1.0;
        const double fade_start = max_d * 0.9;
        if (d > fade_start) {
            const double fade_span = max_d - fade_start;
            fade = fade_span > 0.0 ? (max_d - d) / fade_span : 0.0;
            if (fade < 0.0) fade = 0.0;
            if (fade > 1.0) fade = 1.0;
        }
        att = base * fade;
    }

    const double shadow_l = pan > 0.0 ? pan : 0.0;
    const double shadow_r = pan < 0.0 ? -pan : 0.0;
    const double max_fc_l = 18000.0 + (1800.0 - 18000.0) * shadow_l;
    const double max_fc_r = 18000.0 + (1800.0 - 18000.0) * shadow_r;
    const float lp_l = lp_coeff_for_cutoff(max_fc_l, rate);
    const float lp_r = lp_coeff_for_cutoff(max_fc_r, rate);

    const double max_itd = ECH_ITD_SECONDS * (double)rate;
    double delay_l = shadow_l * max_itd;
    double delay_r = shadow_r * max_itd;
    const double max_delay = (double)(ECH_ITD_DELAY_FRAMES - 2u);
    if (delay_l > max_delay) delay_l = max_delay;
    if (delay_r > max_delay) delay_r = max_delay;

    const double gain_l = sqrt(0.5 * (1.0 - 0.5 * pan));
    const double gain_r = sqrt(0.5 * (1.0 + 0.5 * pan));
    const double high_gain = 1.0 + 0.35 * elev;

    if (!voice->spatial_initialized) {
        voice->ctl_att = voice->ctl_att_target = (float)att;
        voice->ctl_gain_l = voice->ctl_gain_l_target = (float)gain_l;
        voice->ctl_gain_r = voice->ctl_gain_r_target = (float)gain_r;
        voice->ctl_lp_l = voice->ctl_lp_l_target = lp_l;
        voice->ctl_lp_r = voice->ctl_lp_r_target = lp_r;
        voice->ctl_delay_l = voice->ctl_delay_l_target = (float)delay_l;
        voice->ctl_delay_r = voice->ctl_delay_r_target = (float)delay_r;
        voice->ctl_high_gain = voice->ctl_high_gain_target = (float)high_gain;
        voice->ctl_att_step = 0.0f;
        voice->ctl_gain_l_step = 0.0f;
        voice->ctl_gain_r_step = 0.0f;
        voice->ctl_lp_l_step = 0.0f;
        voice->ctl_lp_r_step = 0.0f;
        voice->ctl_delay_l_step = 0.0f;
        voice->ctl_delay_r_step = 0.0f;
        voice->ctl_high_gain_step = 0.0f;
        voice->spatial_initialized = 1;
        return;
    }

    const float frames = smooth_frames_for_rate(rate);
    smooth_target(&voice->ctl_att, &voice->ctl_att_step,
                  &voice->ctl_att_target, (float)att, frames);
    smooth_target(&voice->ctl_gain_l, &voice->ctl_gain_l_step,
                  &voice->ctl_gain_l_target, (float)gain_l, frames);
    smooth_target(&voice->ctl_gain_r, &voice->ctl_gain_r_step,
                  &voice->ctl_gain_r_target, (float)gain_r, frames);
    smooth_target(&voice->ctl_lp_l, &voice->ctl_lp_l_step,
                  &voice->ctl_lp_l_target, lp_l, frames);
    smooth_target(&voice->ctl_lp_r, &voice->ctl_lp_r_step,
                  &voice->ctl_lp_r_target, lp_r, frames);
    smooth_target(&voice->ctl_delay_l, &voice->ctl_delay_l_step,
                  &voice->ctl_delay_l_target, (float)delay_l, frames);
    smooth_target(&voice->ctl_delay_r, &voice->ctl_delay_r_step,
                  &voice->ctl_delay_r_target, (float)delay_r, frames);
    smooth_target(&voice->ctl_high_gain, &voice->ctl_high_gain_step,
                  &voice->ctl_high_gain_target, (float)high_gain, frames);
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

    float shelf_coeff = 0.6f;
    if (voice->spatial && pcm->channels == 1) {
        shelf_coeff = lp_coeff_for_cutoff(6000.0, rate);
    }

    int finished = 0;
    for (uint32_t frame = start_frame; frame < frames; ++frame) {
        if (voice->state == ECH_VOICE_STOPPING) {
            if (voice->stop_remaining == 0) {
                finished = 1;
                break;
            }
        } else if (!voice->looped &&
                   voice->cursor >= (double)pcm->frame_count) {
            finished = 1;
            break;
        }

        if (voice->looped &&
            voice->cursor >= (double)voice->loop_end) {
            const double len =
                (double)(voice->loop_end - voice->loop_start);
            if (len > 0.0) {
                const double rel =
                    voice->cursor - (double)voice->loop_start;
                if (rel > 0.0) {
                    const uint64_t cycles =
                        (uint64_t)(rel / len);
                    if (cycles > 0) {
                        voice->cursor -= (double)cycles * len;
                    }
                }
                if (voice->cursor >= (double)voice->loop_end) {
                    voice->cursor -= len;
                }
            }
        }

        if (!voice->looped &&
            voice->cursor >= (double)pcm->frame_count) {
            finished = 1;
            break;
        }
        if (voice->cursor < 0.0) voice->cursor = 0.0;

        advance_control(&voice->pitch_current, &voice->pitch_step,
                        voice->pitch_target);
        const float step = (float)(((double)pcm->sample_rate / (double)rate) *
                                   (double)voice->pitch_current);
        voice->step_src = (step > 0.0f && isfinite(step)) ? step : 0.0f;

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
            if (idx2 >= pcm->frame_count) {
                sl1 = 0.0f;
            } else {
                sl1 = ech_clean_f32(pcm->samples[idx2]);
            }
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
        const float sl =
            ech_clean_f32(sl0 + (sl1 - sl0) * frac);
        const float sr =
            ech_clean_f32(sr0 + (sr1 - sr0) * frac);

        advance_control(&voice->gain_current, &voice->gain_step,
                        voice->gain_target);

        float fade = 1.0f;
        if (voice->state == ECH_VOICE_STOPPING) {
            if (voice->stop_total > 1u) {
                fade = (float)(voice->stop_remaining - 1u) /
                       (float)(voice->stop_total - 1u);
            } else {
                fade = 0.0f;
            }
        }
        const float g = voice->gain_current * fade;
        const size_t obase = (size_t)frame * 2u;

        if (!voice->spatial) {
            if (pcm->channels == 1) {
                out[obase] += sl * g;
                out[obase + 1u] += sl * g;
            } else {
                out[obase] += sl * g;
                out[obase + 1u] += sr * g;
            }
        } else if (pcm->channels == 1) {
            const float x = sl;
            const float low = voice->shelf_lp_state +
                              shelf_coeff * (x - voice->shelf_lp_state);
            voice->shelf_lp_state = ech_clean_f32(low);
            const float high = x - low;
            const float shaped =
                ech_clean_f32(low + voice->ctl_high_gain * high);
            const uint32_t w = voice->itd_write & ECH_ITD_MASK;
            voice->itd_line[w] = shaped;
            const float left_delayed = read_delay_line(
                voice->itd_line, w, voice->ctl_delay_l);
            const float right_delayed = read_delay_line(
                voice->itd_line, w, voice->ctl_delay_r);
            voice->itd_write = (w + 1u) & ECH_ITD_MASK;

            const float left_lp = ech_clean_f32(
                voice->head_lp_l +
                voice->ctl_lp_l * (left_delayed - voice->head_lp_l));
            const float right_lp = ech_clean_f32(
                voice->head_lp_r +
                voice->ctl_lp_r * (right_delayed - voice->head_lp_r));
            voice->head_lp_l = left_lp;
            voice->head_lp_r = right_lp;

            out[obase] +=
                left_lp * voice->ctl_gain_l * voice->ctl_att * g;
            out[obase + 1u] +=
                right_lp * voice->ctl_gain_r * voice->ctl_att * g;
        } else {
            out[obase] +=
                sl * voice->ctl_gain_l * voice->ctl_att * g;
            out[obase + 1u] +=
                sr * voice->ctl_gain_r * voice->ctl_att * g;
        }

        if (voice->spatial) {
            advance_control(&voice->ctl_att, &voice->ctl_att_step,
                            voice->ctl_att_target);
            advance_control(&voice->ctl_gain_l, &voice->ctl_gain_l_step,
                            voice->ctl_gain_l_target);
            advance_control(&voice->ctl_gain_r, &voice->ctl_gain_r_step,
                            voice->ctl_gain_r_target);
            advance_control(&voice->ctl_lp_l, &voice->ctl_lp_l_step,
                            voice->ctl_lp_l_target);
            advance_control(&voice->ctl_lp_r, &voice->ctl_lp_r_step,
                            voice->ctl_lp_r_target);
            advance_control(&voice->ctl_delay_l, &voice->ctl_delay_l_step,
                            voice->ctl_delay_l_target);
            advance_control(&voice->ctl_delay_r, &voice->ctl_delay_r_step,
                            voice->ctl_delay_r_target);
            advance_control(&voice->ctl_high_gain,
                            &voice->ctl_high_gain_step,
                            voice->ctl_high_gain_target);
        }

        voice->cursor += voice->step_src;
        if (!voice->looped &&
            voice->cursor >= (double)pcm->frame_count) {
            finished = 1;
        }

        if (voice->state == ECH_VOICE_STOPPING) {
            if (voice->stop_remaining > 0) {
                voice->stop_remaining--;
            }
            if (voice->stop_remaining == 0) finished = 1;
        }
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
        if (isnan(x)) {
            x = 0.0f;
        } else if (x > 1.0f) {
            x = 1.0f;
        } else if (x < -1.0f) {
            x = -1.0f;
        } else if (x > -FLT_MIN && x < FLT_MIN) {
            x = 0.0f;
        }
        out[i] = x;
    }
}
