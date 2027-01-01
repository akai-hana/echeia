/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Optional public backend seam for Echeia.
 *
 * A backend connects Echeia's transport to a device or other audio clock. It
 * never sees struct ech: prepare receives a copied configuration and small
 * host callback table, and reports negotiated caps and error text through
 * explicit results. Backends are compiled separately from core and may be
 * registered before engine creation with a custom backend id (>=
 * ECH_BACKEND_CUSTOM_MIN).
 *
 * Lifecycle:
 *   factory()              returns a static ops table with static strings
 *   prepare(config, host, caps, &state, err, err_cap)
 *                          opens resources, negotiates caps, allocates state;
 *                          must not start callbacks or call host->render()
 *   activate(state, err, err_cap)
 *                          starts callbacks/threads (only after renderer init)
 *   stop(state)            stops and joins all callbacks/threads
 *   destroy(state)         frees state after stop and renderer shutdown
 *
 * host->render() and host->report_error() may be called from render threads.
 * host->render() returns 0 on success and nonzero if rendering failed.
 */
#ifndef ECHEIA_BACKEND_H
#define ECHEIA_BACKEND_H

#include "echeia.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ECH_BACKEND_ABI_VERSION 1u

typedef struct ech_backend_config {
    ech_backend backend;
    const char *app_name;
    const char *device;
    uint32_t sample_rate;
    uint32_t buffer_frames;
    uint32_t max_voices;
} ech_backend_config;

typedef struct ech_backend_caps {
    uint32_t sample_rate;
    uint32_t buffer_frames;
} ech_backend_caps;

typedef struct ech_backend_host {
    void *context;
    int (*render)(void *context, float *out, uint32_t frames,
                  uint64_t anchor_ns);
    void (*report_error)(void *context, const char *message);
} ech_backend_host;

typedef struct ech_backend_ops {
    const char *name;
    int (*prepare)(const ech_backend_config *config,
                   const ech_backend_host *host, ech_backend_caps *caps,
                   void **state, char *err, size_t err_cap);
    int (*activate)(void *state, char *err, size_t err_cap);
    void (*stop)(void *state);
    void (*destroy)(void *state);
} ech_backend_ops;

typedef struct ech_backend_descriptor {
    uint32_t abi_version;        /* ECH_BACKEND_ABI_VERSION */
    ech_backend backend;         /* unique id; custom ids >= CUSTOM_MIN */
    const char *name;            /* stable static name */
    const char *compile_feature; /* informational build feature string */
    uint32_t priority;           /* higher preferred for AUTO; 0 = opt-out */
    uint32_t features;           /* ECH_BACKEND_FEATURE_* mask */
    const ech_backend_ops *(*factory)(void);
} ech_backend_descriptor;

/* Register a custom backend for subsequent engine creation. The descriptor is
 * copied; name, compile_feature, and the static ops returned by factory must
 * remain valid for the process lifetime. Safe to call from any thread. Returns
 * ECH_OK, ECH_ERR_INVALID, or ECH_ERR_FULL. A custom backend that advertises
 * ECH_BACKEND_FEATURE_MANUAL_RENDER must not run callbacks unless activated,
 * and must tolerate host->render() being called by the application. */
ECH_API int ech_backend_register(const ech_backend_descriptor *descriptor,
                                 char *err, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* ECHEIA_BACKEND_H */
