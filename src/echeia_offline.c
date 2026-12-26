/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Deterministic offline backend: no OS thread and no device. The caller
 * supplies exact period start timestamps to ech_offline_render(), which runs
 * the same transport/renderer path as real audio callbacks.
 */
#include "echeia_internal.h"

#include <string.h>

static int offline_prepare(ech *engine, char *err, size_t err_cap) {
    (void)err;
    (void)err_cap;
    engine->backend = NULL;
    engine->caps.sample_rate = engine->config.sample_rate;
    engine->caps.buffer_frames = engine->config.buffer_frames;
    return 0;
}

static int offline_activate(ech *engine, char *err, size_t err_cap) {
    (void)engine;
    (void)err;
    (void)err_cap;
    return 0;
}

static void offline_stop(ech *engine) { (void)engine; }
static void offline_dispose(ech *engine) { (void)engine; }

const ech_backend_ops ech_offline_ops = {
    "offline",
    offline_prepare,
    offline_activate,
    offline_stop,
    offline_dispose,
};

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
