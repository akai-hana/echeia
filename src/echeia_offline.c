/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Deterministic offline backend: no OS thread and no device. The caller
 * supplies exact period start timestamps to ech_offline_render(), which runs
 * the same transport/renderer path as real audio callbacks.
 */
#include "echeia_offline.h"
#include "echeia_internal.h"

#include <stdlib.h>

static int offline_prepare(const ech_backend_config *config,
                           const ech_backend_host *host,
                           ech_backend_caps *caps, void **state_out,
                           char *err, size_t err_cap) {
    (void)host;
    (void)err;
    (void)err_cap;
    if (!config || !caps || !state_out) return -1;
    void *memory = calloc(1, 1);
    if (!memory) return -1;
    caps->sample_rate = config->sample_rate;
    caps->buffer_frames = config->buffer_frames;
    *state_out = memory;
    return 0;
}

static int offline_activate(void *state, char *err, size_t err_cap) {
    (void)state;
    (void)err;
    (void)err_cap;
    return 0;
}

static void offline_stop(void *state) { (void)state; }
static void offline_destroy(void *state) { free(state); }

static const ech_backend_ops ech_offline_ops = {
    "offline",
    offline_prepare,
    offline_activate,
    offline_stop,
    offline_destroy,
};

const ech_backend_ops *ech_offline_backend_factory(void) {
    return &ech_offline_ops;
}

int ech_offline_render(ech *engine, float *out, uint32_t frames,
                       uint64_t period_start_ns) {
    if (!engine) return ECH_ERR_INVALID;
    if (engine->caps.backend != ECH_BACKEND_OFFLINE) {
        return ECH_ERR_UNSUPPORTED;
    }
    if (!out) return ECH_ERR_INVALID;
    if (frames > ECH_MAX_RENDER_FRAMES) return ECH_ERR_INVALID;
    return ech_transport_render(engine, out, frames, period_start_ns) == 0
               ? ECH_OK
               : ECH_ERR_UNSUPPORTED;
}
