/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Minimal custom-renderer embedding example.
 *
 * Build with CMake (enabled by default for a top-level build):
 *   cmake -S . -B build && cmake --build build
 *
 * The renderer writes a quiet square wave and counts events. It advertises
 * ECH_RENDERER_CAP_PCM_SOURCES so the built-in voice API commands are also
 * delivered as renderer events (this example only counts them).
 */
#include <echeia_all.h>

#include <stdio.h>
#include <string.h>

typedef struct example_renderer {
    uint32_t process_calls;
    uint32_t events_seen;
    uint32_t frames_seen;
    float phase;
    float phase_step;
} example_renderer;

static int example_init(void **state, const ech_renderer_init *cfg,
                        ech_renderer_info *info, char *err, size_t err_cap) {
    example_renderer *r = (example_renderer *)*state;
    if (!r) {
        if (err && err_cap) snprintf(err, err_cap, "missing renderer state");
        return -1;
    }
    if (cfg->abi_version != ECH_RENDERER_ABI_VERSION ||
        cfg->channels != 2u ||
        cfg->format != ECH_RENDER_FORMAT_F32_INTERLEAVED ||
        cfg->sample_rate < 8000u || cfg->sample_rate > 192000u) {
        if (err && err_cap) snprintf(err, err_cap, "unsupported format");
        return -1;
    }
    r->phase = 0.0f;
    r->phase_step = 440.0f / (float)cfg->sample_rate;
    info->format = ECH_RENDER_FORMAT_F32_INTERLEAVED;
    info->channels = 2u;
    info->max_block_frames = 64u; /* transport splits larger periods */
    info->preferred_block_frames = cfg->buffer_frames;
    info->caps = ECH_RENDERER_CAP_PCM_SOURCES;
    return 0;
}

static int example_process(void *state, const ech_render_block *block) {
    example_renderer *r = (example_renderer *)state;
    ++r->process_calls;
    r->events_seen += block->event_count;
    for (uint32_t i = 0; i < block->event_count; ++i) {
        const ech_render_event *event = &block->events[i];
        if (event->type == ECH_RENDER_EVENT_PLAY) {
            /* A custom renderer would start its own source/voice here. */
        }
    }
    if (block->frames == 0) return 0; /* event-drain call: no timeline move */
    if (!block->out) return -1;

    r->frames_seen += block->frames;
    for (uint32_t i = 0; i < block->frames; ++i) {
        const float sample = r->phase < 0.5f ? 0.05f : -0.05f;
        block->out[(size_t)i * 2u] = sample;
        block->out[(size_t)i * 2u + 1u] = sample;
        r->phase += r->phase_step;
        if (r->phase >= 1.0f) r->phase -= 1.0f;
    }
    return 0;
}

static void example_shutdown(void *state) {
    (void)state;
}

int main(void) {
    example_renderer state;
    memset(&state, 0, sizeof(state));

    ech_renderer renderer;
    memset(&renderer, 0, sizeof(renderer));
    renderer.abi_version = ECH_RENDERER_ABI_VERSION;
    renderer.name = "example-square";
    renderer.state = &state;
    renderer.init = example_init;
    renderer.process = example_process;
    renderer.shutdown = example_shutdown;

    ech_config config = ech_config_default();
    config.backend = ECH_BACKEND_OFFLINE;
    config.buffer_frames = 128;

    char error[256];
    ech *engine =
        ech_create_with_renderer_ex(&config, &renderer, error, sizeof(error));
    if (!engine) {
        fprintf(stderr, "engine or renderer creation failed: %s\n", error);
        return 1;
    }

    if (ech_post_render_event(engine, ECH_RENDER_EVENT_USER_MIN,
                              NULL, 0, 0) != ECH_OK) {
        fprintf(stderr, "event post failed\n");
        ech_destroy(engine);
        return 1;
    }

    float out[128 * 2];
    int status = ech_offline_render(engine, out, 128, ech_now_ns());
    printf("renderer=%s status=%d calls=%u events=%u frames=%u sample=%.2f\n",
           ech_renderer_name(engine), status, state.process_calls,
           state.events_seen, state.frames_seen, (double)out[0]);

    ech_destroy(engine);
    return status == ECH_OK ? 0 : 1;
}
