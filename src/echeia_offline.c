/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Deterministic offline backend: no OS thread and no device. The caller
 * supplies exact period start timestamps to ech_offline_render(), which runs
 * the same transport/renderer path as real audio callbacks.
 */
#include "echeia_offline.h"
#include "echeia_internal.h"

#include <stdio.h>

/* Offline state has no resources; a static sentinel satisfies the backend
 * seam's non-NULL state contract without allocating. */
static char ech_offline_state_sentinel;

static int offline_prepare(const ech_backend_config *config,
                           const ech_backend_host *host,
                           ech_backend_caps *caps, void **state_out,
                           char *err, size_t err_cap) {
    (void)host;
    if (!config || !caps || !state_out) {
        if (err && err_cap) {
            snprintf(err, err_cap, "offline: invalid prepare arguments");
        }
        return -1;
    }
    caps->sample_rate = config->sample_rate;
    caps->buffer_frames = config->buffer_frames;
    *state_out = &ech_offline_state_sentinel;
    return 0;
}

static int offline_activate(void *state, char *err, size_t err_cap) {
    (void)state;
    (void)err;
    (void)err_cap;
    return 0;
}

static void offline_stop(void *state) { (void)state; }
static void offline_destroy(void *state) { (void)state; }

static const ech_backend_ops ech_offline_ops = {
    .name = "offline",
    .prepare = offline_prepare,
    .activate = offline_activate,
    .stop = offline_stop,
    .destroy = offline_destroy,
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
