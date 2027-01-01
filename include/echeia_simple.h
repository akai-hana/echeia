/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Optional single-engine convenience facade.
 *
 * Most applications only need one engine. These helpers manage a process-wide
 * engine created with ech_config_default() (AUTO backend) and are independent
 * of the handle-based core API. They never allocate on the audio thread;
 * initialization creates the engine on the calling thread. Concurrent
 * init/shutdown calls are serialized. Prefer the handle API for multiple
 * engines or custom renderers/backends.
 */
#ifndef ECHEIA_SIMPLE_H
#define ECHEIA_SIMPLE_H

#include "echeia.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the shared engine if it does not exist. Returns ECH_OK or
 * ECH_ERR_INVALID when creation fails (use ech_simple_error()). */
ECH_API int ech_init(void);
ECH_API void ech_shutdown(void);
ECH_API ech *ech_global(void);

/* Play a PCM buffer on the shared engine with default positioning/gain/pitch,
 * or stop voices without handling an engine pointer. Return conventions match
 * ech_play_now()/ech_stop(). */
ECH_API ech_voice ech_play_simple(const ech_pcm *pcm);
ECH_API int ech_stop_simple(ech_voice voice);
ECH_API int ech_stop_all_simple(void);

/* Stable diagnosis of the most recent simple-facade failure, or NULL. */
ECH_API const char *ech_simple_error(void);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_SIMPLE_H */
