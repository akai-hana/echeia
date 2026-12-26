/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Built-in Echeia default renderer.
 *
 * This is the original 1.x voice mixer/spatializer behind the transport seam.
 * Its state lives in the engine's compatibility voice fields so existing
 * diagnostics and tests keep their meaning, while all render-time work is
 * invoked exclusively through ech_renderer callbacks.
 */
#include "echeia_internal.h"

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

static void handle_play(ech *engine, const ech_render_play_event *play,
                        uint64_t voice_id, uint64_t timestamp_ns,
                        uint32_t frames, uint64_t anchor_ns) {
    ech_voice_slot *slot = ech_voice_table_acquire(
        engine->voices, engine->voice_count, (uint32_t)play->priority);
    if (!slot) {
        atomic_fetch_add_explicit(&engine->dropped_voices_internal, 1,
                                  memory_order_relaxed);
        return;
    }

    memset(slot, 0, sizeof(*slot));
    slot->id = voice_id;
    slot->priority = (uint32_t)play->priority;
    slot->start_order = ++engine->start_order;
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
                              (double)engine->caps.sample_rate) *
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
                ech_timestamp_frame_offset(delta, engine->caps.sample_rate);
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

static void stop_voice_slot(ech *engine, ech_voice_slot *slot) {
    if (slot->state == ECH_VOICE_PENDING) {
        slot->state = ECH_VOICE_FREE;
        return;
    }
    if (slot->state == ECH_VOICE_PLAYING) {
        slot->state = ECH_VOICE_STOPPING;
        slot->stop_total = stop_fade_frames_for(engine->caps.sample_rate);
        slot->stop_remaining = slot->stop_total;
    }
}

static void handle_stop(ech *engine, uint64_t voice_id) {
    for (uint32_t i = 0; i < engine->voice_count; ++i) {
        ech_voice_slot *slot = &engine->voices[i];
        if (slot->state != ECH_VOICE_FREE && slot->id == voice_id) {
            stop_voice_slot(engine, slot);
            return;
        }
    }
}

static void handle_stop_all(ech *engine) {
    for (uint32_t i = 0; i < engine->voice_count; ++i) {
        ech_voice_slot *slot = &engine->voices[i];
        if (slot->state == ECH_VOICE_FREE) continue;
        stop_voice_slot(engine, slot);
    }
}

static void handle_update(ech *engine, uint64_t voice_id,
                          const ech_voice_update *update) {
    const float frames = smooth_frames_for(engine->caps.sample_rate);
    for (uint32_t i = 0; i < engine->voice_count; ++i) {
        ech_voice_slot *slot = &engine->voices[i];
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

int ech_default_renderer_init(void *state, const ech_renderer_init *cfg,
                              ech_renderer_info *info, char *err,
                              size_t err_cap) {
    ech *engine = (ech *)state;
    if (!engine || !cfg || !info) return -1;
    if (cfg->abi_version != ECH_RENDERER_ABI_VERSION ||
        cfg->channels != 2u ||
        cfg->format != ECH_RENDER_FORMAT_F32_INTERLEAVED ||
        cfg->sample_rate < ECH_MIN_SAMPLE_RATE ||
        cfg->sample_rate > ECH_MAX_SAMPLE_RATE ||
        cfg->max_voices == 0u ||
        cfg->max_voices > ECH_MAX_VOICES_LIMIT) {
        if (err && err_cap) {
            snprintf(err, err_cap, "default renderer: invalid configuration");
        }
        return -1;
    }

    ech_voice_slot *voices = (ech_voice_slot *)ech_alloc_aligned(
        sizeof(ech_voice_slot) * (size_t)cfg->max_voices, 64);
    if (!voices) {
        if (err && err_cap) {
            snprintf(err, err_cap, "default renderer: out of memory");
        }
        return -1;
    }

    memset(voices, 0, sizeof(ech_voice_slot) * (size_t)cfg->max_voices);
    engine->voices = voices;
    engine->voice_count = cfg->max_voices;
    engine->start_order = 0;
    memset(&info[0], 0, sizeof(*info));
    info->max_block_frames = 0; /* unlimited; transport handles chunking */
    info->preferred_block_frames = cfg->buffer_frames;
    info->caps = ECH_RENDERER_CAP_PCM_SOURCES;
    return 0;
}

int ech_default_renderer_process(void *state,
                                 const ech_render_block *block) {
    ech *engine = (ech *)state;
    if (!engine || !block) return -1;
    if (block->frames > 0 && !block->out) return -1;
    if (!engine->voices && engine->voice_count > 0) return -1;

    for (uint32_t i = 0; i < block->event_count; ++i) {
        const ech_render_event *event = &block->events[i];
        switch (event->type) {
        case ECH_RENDER_EVENT_PLAY: {
            if (event->payload_size < sizeof(ech_render_play_event)) break;
            ech_render_play_event play;
            memcpy(&play, event->payload.bytes, sizeof(play));
            handle_play(engine, &play, play.voice, event->timestamp_ns,
                        block->frames, block->anchor_ns);
            break;
        }
        case ECH_RENDER_EVENT_STOP: {
            if (event->payload_size < sizeof(ech_render_voice_event)) break;
            ech_render_voice_event ev;
            memcpy(&ev, event->payload.bytes, sizeof(ev));
            handle_stop(engine, ev.voice);
            break;
        }
        case ECH_RENDER_EVENT_STOP_ALL:
            handle_stop_all(engine);
            break;
        case ECH_RENDER_EVENT_UPDATE_VOICE: {
            if (event->payload_size < sizeof(ech_render_update_event)) break;
            ech_render_update_event ev;
            memcpy(&ev, event->payload.bytes, sizeof(ev));
            handle_update(engine, ev.voice, &ev.update);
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

    for (uint32_t i = 0; i < engine->voice_count; ++i) {
        ech_voice_slot *voice = &engine->voices[i];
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
                        delta, engine->caps.sample_rate);
                    if (frames_offset >= (uint64_t)block->frames) continue;
                    offset = (uint32_t)frames_offset;
                }
            }
            voice->state = ECH_VOICE_PLAYING;
            voice->pending_trigger_ns = 0;
            start = offset;
        }

        if (start >= block->frames) continue;
        ech_mix_voice(engine, voice, &basis, block->out, block->frames,
                      start);
    }

    ech_master_process(block->out, block->frames, block->master_gain);
    return 0;
}

void ech_default_renderer_shutdown(void *state) {
    ech *engine = (ech *)state;
    if (!engine) return;
    if (engine->voices) {
        ech_free_aligned(engine->voices);
        engine->voices = NULL;
    }
    engine->voice_count = 0;
}
