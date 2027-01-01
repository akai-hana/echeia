/* SPDX-License-Identifier: MPL-2.0 */
/* Minimal offline playback: start a PCM voice and pull stereo frames. */
#include <echeia_all.h>
#include <math.h>
#include <stdio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

int main(void) {
    enum { RATE = 48000, FRAMES = 4800 };
    float samples[FRAMES];
    for (int i = 0; i < FRAMES; ++i) {
        samples[i] = 0.2f * (float)sin(2.0 * M_PI * 440.0 * i / RATE);
    }

    ech_pcm pcm = {
        .samples = samples,
        .frame_count = FRAMES,
        .sample_rate = RATE,
        .channels = 1,
        .looped = 0,
        .loop_start = 0,
        .loop_end = 0,
    };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 0;

    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    ech *engine = ech_create(&cfg);
    if (!engine) return 1;

    if (ech_play_now(engine, &desc) == 0) {
        fprintf(stderr, "play failed: %s\n", ech_last_error(engine));
        ech_destroy(engine);
        return 1;
    }

    float out[256 * 2];
    for (int done = 0; done < FRAMES; done += 256) {
        uint32_t n = (uint32_t)(FRAMES - done);
        if (n > 256u) n = 256u;
        if (ech_render(engine, out, n, 0) != ECH_OK) {
            fprintf(stderr, "render failed: %s\n", ech_last_error(engine));
            ech_destroy(engine);
            return 1;
        }
    }
    ech_destroy(engine);
    return 0;
}
