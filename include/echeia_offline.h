/* SPDX-License-Identifier: MPL-2.0 */
/* Echeia deterministic offline rendering entry point. */
#ifndef ECHEIA_OFFLINE_H
#define ECHEIA_OFFLINE_H

#include "echeia.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Valid only for an engine using ECH_BACKEND_OFFLINE with status INITIALIZED.
 * out is interleaved stereo float32 (frames * 2) and non-NULL even when
 * frames == 0. period_start_ns is the monotonic time of output frame 0.
 * frames must be <= ECH_MAX_RENDER_FRAMES. A frames == 0 call drains up to the
 * bounded event budget. Returns ECH_OK, ECH_ERR_INVALID, or
 * ECH_ERR_UNSUPPORTED on wrong backend/renderer failure. Never allocates and
 * must not run concurrently with destroy(). */
int ech_offline_render(ech *engine, float *out, uint32_t frames,
                       uint64_t period_start_ns);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_OFFLINE_H */
