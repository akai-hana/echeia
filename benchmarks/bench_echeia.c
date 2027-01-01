/* SPDX-License-Identifier: MPL-2.0 */
/* Optional microbenchmark for the default renderer hot path. */
#include <echeia_all.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double run_case(uint32_t voices, int spatial, uint32_t blocks,
                       uint32_t frames, uint32_t listener_moves) {
    enum { PCM_FRAMES = 4096, BLOCK = 256 };
    float *samples = (float *)malloc(PCM_FRAMES * sizeof(float));
    if (!samples) return -1.0;
    for (uint32_t i = 0; i < PCM_FRAMES; ++i) {
        samples[i] = 0.2f * (float)sin(2.0 * M_PI * 220.0 * i / 48000.0);
    }
    ech_pcm pcm = {
        .samples = samples,
        .frame_count = PCM_FRAMES,
        .sample_rate = 48000,
        .channels = 1,
        .looped = 1,
        .loop_start = 0,
        .loop_end = 0,
    };
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.max_voices = voices;
    cfg.buffer_frames = BLOCK;
    ech *engine = ech_create(&cfg);
    if (!engine) {
        free(samples);
        return -1.0;
    }
    for (uint32_t i = 0; i < voices; ++i) {
        ech_play_desc desc = ech_play_desc_default();
        desc.pcm = &pcm;
        desc.spatial = spatial ? 1 : 0;
        desc.position.x = (float)(i % 7u) - 3.0f;
        desc.position.y = (float)(i % 3u) - 1.0f;
        desc.position.z = -4.0f;
        if (ech_play_now(engine, &desc) == 0) {
            ech_destroy(engine);
            free(samples);
            return -1.0;
        }
    }
    float out[BLOCK * 2];
    /* Prime queued events and ramps before timing. */
    (void)ech_render(engine, out, BLOCK, 0);
    const uint64_t start = ech_now_ns();
    for (uint32_t b = 0; b < blocks; ++b) {
        if (listener_moves != 0 && (b % listener_moves) == 0) {
            ech_listener listener;
            memset(&listener, 0, sizeof(listener));
            listener.forward.z = -1.0f;
            listener.up.y = 1.0f;
            listener.position.x = (float)(b % 11u) * 0.05f;
            ech_set_listener(engine, &listener);
        }
        if (ech_render(engine, out, frames, 0) != ECH_OK) {
            ech_destroy(engine);
            free(samples);
            return -1.0;
        }
    }
    const uint64_t end = ech_now_ns();
    ech_destroy(engine);
    free(samples);
    const double total_frames = (double)blocks * (double)frames;
    return total_frames > 0.0 ? (double)(end - start) / total_frames : 0.0;
}

static void report(const char *name, double ns_per_frame) {
    if (ns_per_frame < 0.0) {
        printf("%-28s failed\n", name);
        return;
    }
    printf("%-28s %8.2f ns/frame\n", name, ns_per_frame);
}

int main(int argc, char **argv) {
    uint32_t blocks = 4000;
    if (argc > 1) {
        unsigned long parsed = strtoul(argv[1], NULL, 10);
        if (parsed > 0 && parsed <= 1000000ul) blocks = (uint32_t)parsed;
    }
    report("nonspatial 1 voice", run_case(1, 0, blocks, 256, 0));
    report("nonspatial 16 voices", run_case(16, 0, blocks, 128, 0));
    report("nonspatial 64 voices", run_case(64, 0, blocks, 128, 0));
    report("spatial 1 voice", run_case(1, 1, blocks, 256, 0));
    report("spatial 16 voices", run_case(16, 1, blocks, 128, 0));
    report("spatial 64 voices", run_case(64, 1, blocks, 128, 0));
    report("spatial 16 + listener", run_case(16, 1, blocks, 128, 8));
    return 0;
}
