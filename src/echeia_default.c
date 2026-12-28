/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Built-in Echeia default renderer.
 *
 * Owns all default-mixer state (voice table, stealing order, dropped-voice
 * accounting, smoothing and spatialization). The transport only sees the
 * ech_renderer callbacks and never accesses this state.
 */
#include "echeia_default_internal.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static uint32_t stop_fade_frames_for(uint32_t sample_rate) {
    const double frames = ECH_STOP_FADE_SECONDS * (double)sample_rate + 0.5;
    if (frames < 1.0) return 1u;
    if (frames > 16777216.0) return 16777216u;
    return (uint32_t)frames;
}

static float smooth_frames_for(uint32_t sample_rate) {
    const double frames =
        (double)sample_rate * ECH_CONTROL_SMOOTH_SECONDS;
    if (frames < 1.0) return 1.0f;
    return (float)frames;
}

static void handle_play(ech_default_state *st,
                        const ech_render_play_event *play, uint64_t voice_id,
                        uint64_t timestamp_ns, uint32_t frames,
                        uint64_t anchor_ns) {
    ech_voice_slot *slot = ech_voice_table_acquire(
        st->voices, st->voice_count, (uint32_t)play->priority);
    if (!slot) {
        atomic_fetch_add_explicit(&st->dropped_voices, 1,
                                  memory_order_relaxed);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->id = voice_id;
    slot->priority = (uint32_t)play->priority;
    slot->start_order = ++st->start_order;
    slot->pcm = play->pcm;
    slot->looped = slot->pcm.looped ? 1u : 0u;
    slot->loop_start = slot->looped ? slot->pcm.loop_start : 0u;
    slot->loop_end = slot->looped ? slot->pcm.loop_end : 0u;
    slot->cursor = 0.0;
    slot->gain_current = play->gain;
    slot->gain_target = play->gain;
    slot->gain_step = 0.0f;
    slot->pitch_current = play->pitch;
    slot->pitch_target = play->pitch;
    slot->pitch_step = 0.0f;
    slot->step_src = (float)(((double)slot->pcm.sample_rate /
                              (double)st->sample_rate) *
                             (double)slot->pitch_current);
    slot->spatial = (uint32_t)play->spatial;
    slot->position = play->position;
    slot->min_distance = play->min_distance;
    slot->max_distance = play->max_distance;
    slot->spatial_initialized = 0;
    slot->pending_trigger_ns = 0;
    slot->start_frame = 0;

    if (timestamp_ns != 0) {
        const int64_t delta = ech_time_delta_ns(timestamp_ns, anchor_ns);
        if (delta > 0) {
            const uint64_t offset =
                ech_timestamp_frame_offset(delta, st->sample_rate);
            if (offset >= (uint64_t)frames) {
                slot->state = ECH_VOICE_PENDING;
                slot->pending_trigger_ns = timestamp_ns;
                return;
            }
            slot->start_frame = (uint32_t)offset;
        }
    }
    slot->state = ECH_VOICE_PLAYING;
}

static void stop_voice_slot(ech_default_state *st, ech_voice_slot *slot) {
    if (slot->state == ECH_VOICE_PENDING) {
        slot->state = ECH_VOICE_FREE;
        return;
    }
    if (slot->state == ECH_VOICE_PLAYING) {
        slot->state = ECH_VOICE_STOPPING;
        slot->stop_total = stop_fade_frames_for(st->sample_rate);
        slot->stop_remaining = slot->stop_total;
    }
}

static void handle_stop(ech_default_state *st, uint64_t voice_id) {
    for (uint32_t i = 0; i < st->voice_count; ++i) {
        ech_voice_slot *slot = &st->voices[i];
        if (slot->state != ECH_VOICE_FREE && slot->id == voice_id) {
            stop_voice_slot(st, slot);
            return;
        }
    }
}

static void handle_stop_all(ech_default_state *st) {
    for (uint32_t i = 0; i < st->voice_count; ++i) {
        ech_voice_slot *slot = &st->voices[i];
        if (slot->state == ECH_VOICE_FREE) continue;
        stop_voice_slot(st, slot);
    }
}

static void handle_update(ech_default_state *st, uint64_t voice_id,
                          const ech_voice_update *update) {
    const float frames = smooth_frames_for(st->sample_rate);
    for (uint32_t i = 0; i < st->voice_count; ++i) {
        ech_voice_slot *slot = &st->voices[i];
        if (slot->state == ECH_VOICE_FREE || slot->id != voice_id) continue;
        if (update->flags & ECH_UPDATE_POSITION) {
            slot->position = update->position;
        }
        if (update->flags & ECH_UPDATE_GAIN &&
            update->gain != slot->gain_target) {
            slot->gain_target = update->gain;
            slot->gain_step =
                (float)(((double)slot->gain_target -
                         (double)slot->gain_current) /
                        (double)frames);
        }
        if (update->flags & ECH_UPDATE_PITCH &&
            update->pitch != slot->pitch_target) {
            slot->pitch_target = update->pitch;
            slot->pitch_step =
                (float)(((double)slot->pitch_target -
                         (double)slot->pitch_current) /
                        (double)frames);
        }
        return;
    }
}

ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority) {
    if (!voices || max_voices == 0) return NULL;
    for (uint32_t i = 0; i < max_voices; ++i) {
        if (voices[i].state == ECH_VOICE_FREE) return &voices[i];
    }

    uint32_t best_index = 0;
    uint32_t best_priority = 0;
    uint64_t best_order = 0;
    int have_best = 0;
    for (uint32_t i = 0; i < max_voices; ++i) {
        if (voices[i].state == ECH_VOICE_FREE) continue;
        const uint32_t p = voices[i].priority;
        const uint64_t order = voices[i].start_order;
        if (!have_best || p < best_priority ||
            (p == best_priority && order < best_order)) {
            best_index = i;
            best_priority = p;
            best_order = order;
            have_best = 1;
        }
    }
    if (!have_best) return NULL;
    if (priority < best_priority) return NULL;
    return &voices[best_index];
}

static int default_renderer_init(void **state_ptr, const ech_renderer_init *cfg,
                                 ech_renderer_info *info, char *err,
                                 size_t err_cap) {
    if (!state_ptr || !cfg || !info) return -1;
    if (cfg->abi_version != ECH_RENDERER_ABI_VERSION ||
        cfg->channels != 2u ||
        cfg->format != ECH_RENDER_FORMAT_F32_INTERLEAVED ||
        cfg->sample_rate < ECH_MIN_SAMPLE_RATE ||
        cfg->sample_rate > ECH_MAX_SAMPLE_RATE ||
        cfg->max_voices == 0u ||
        cfg->max_voices > ECH_MAX_VOICES_LIMIT ||
        *state_ptr != NULL) {
        if (err && err_cap) {
            snprintf(err, err_cap, "default renderer: invalid configuration");
        }
        return -1;
    }

    const size_t state_size =
        (sizeof(ech_default_state) + 63u) & ~(size_t)63u;
    const size_t voices_size =
        sizeof(ech_voice_slot) * (size_t)cfg->max_voices;
    void *memory = ech_alloc_aligned(state_size + voices_size, 64);
    if (!memory) {
        if (err && err_cap) {
            snprintf(err, err_cap, "default renderer: out of memory");
        }
        return -1;
    }
    memset(memory, 0, state_size + voices_size);

    ech_default_state *st = (ech_default_state *)memory;
    st->sample_rate = cfg->sample_rate;
    st->max_voices = cfg->max_voices;
    st->voice_count = cfg->max_voices;
    st->start_order = 0;
    st->voices = (ech_voice_slot *)((unsigned char *)memory + state_size);
    atomic_init(&st->dropped_voices, 0);

    memset(info, 0, sizeof(*info));
    info->max_block_frames = 0;
    info->preferred_block_frames = cfg->buffer_frames;
    info->format = ECH_RENDER_FORMAT_F32_INTERLEAVED;
    info->channels = 2u;
    info->caps = ECH_RENDERER_CAP_PCM_SOURCES;
    *state_ptr = st;
    return 0;
}

static int default_renderer_process(void *state,
                                    const ech_render_block *block) {
    ech_default_state *st = (ech_default_state *)state;
    if (!st || !block) return -1;
    if (block->frames > 0 && !block->out) return -1;
    if (!st->voices && st->voice_count > 0) return -1;

    for (uint32_t i = 0; i < block->event_count; ++i) {
        const ech_render_event *event = &block->events[i];
        switch (event->type) {
        case ECH_RENDER_EVENT_PLAY: {
            if (event->payload_size < sizeof(ech_render_play_event)) break;
            ech_render_play_event play;
            memcpy(&play, event->payload.bytes, sizeof(play));
            handle_play(st, &play, play.voice, event->timestamp_ns,
                        block->frames, block->anchor_ns);
            break;
        }
        case ECH_RENDER_EVENT_STOP: {
            if (event->payload_size < sizeof(ech_render_voice_event)) break;
            ech_render_voice_event ev;
            memcpy(&ev, event->payload.bytes, sizeof(ev));
            handle_stop(st, ev.voice);
            break;
        }
        case ECH_RENDER_EVENT_STOP_ALL:
            handle_stop_all(st);
            break;
        case ECH_RENDER_EVENT_UPDATE_VOICE: {
            if (event->payload_size < sizeof(ech_render_update_event)) break;
            ech_render_update_event ev;
            memcpy(&ev, event->payload.bytes, sizeof(ev));
            handle_update(st, ev.voice, &ev.update);
            break;
        }
        default:
            break;
        }
    }

    if (block->frames == 0) return 0;

    const ech_listener_basis basis =
        ech_compute_listener_basis(&block->listener);
    memset(block->out, 0, (size_t)block->frames * 2u * sizeof(float));

    for (uint32_t i = 0; i < st->voice_count; ++i) {
        ech_voice_slot *voice = &st->voices[i];
        if (voice->state == ECH_VOICE_FREE) continue;

        uint32_t start = voice->start_frame;
        voice->start_frame = 0;

        if (voice->state == ECH_VOICE_PENDING) {
            uint32_t offset = 0;
            if (voice->pending_trigger_ns != 0) {
                const int64_t delta = ech_time_delta_ns(
                    voice->pending_trigger_ns, block->anchor_ns);
                if (delta > 0) {
                    const uint64_t frames_offset = ech_timestamp_frame_offset(
                        delta, st->sample_rate);
                    if (frames_offset >= (uint64_t)block->frames) continue;
                    offset = (uint32_t)frames_offset;
                }
            }
            voice->state = ECH_VOICE_PLAYING;
            voice->pending_trigger_ns = 0;
            start = offset;
        }

        if (start >= block->frames) continue;
        ech_mix_voice(st, voice, &basis, block->out, block->frames, start);
    }

    ech_master_process(block->out, block->frames, block->master_gain);
    return 0;
}

static void default_renderer_shutdown(void *state) {
    if (!state) return;
    ech_free_aligned(state);
}

static void default_renderer_stats(void *state, ech_renderer_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const ech_default_state *st = (const ech_default_state *)state;
    if (st) {
        out->dropped_voices =
            atomic_load_explicit(&st->dropped_voices, memory_order_relaxed);
    }
}

static const ech_renderer ech_default_renderer = {
    ECH_RENDERER_ABI_VERSION,
    "default",
    NULL,
    default_renderer_init,
    default_renderer_process,
    default_renderer_shutdown,
    default_renderer_stats,
};

const ech_renderer *ech_default_renderer_descriptor(void) {
    return &ech_default_renderer;
}
