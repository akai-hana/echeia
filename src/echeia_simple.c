/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Optional single-engine convenience facade. Applications that only need one
 * default audio engine can use these helpers while explicit-handle APIs
 * remain available for multi-engine and embedded use.
 */
#include "echeia_simple.h"
#include "echeia_internal.h"

#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

static _Atomic(ech *) simple_engine;
static atomic_flag simple_lock_flag = ATOMIC_FLAG_INIT;
static char simple_error_text[ECH_REASON_CAPACITY];

static void simple_lock(void) {
    while (atomic_flag_test_and_set_explicit(&simple_lock_flag,
                                             memory_order_acquire)) {
    }
}

static void simple_unlock(void) {
    atomic_flag_clear_explicit(&simple_lock_flag, memory_order_release);
}

static void simple_set_error_locked(const char *message) {
    if (!message) message = "";
    const size_t n = strlen(message);
    const size_t copy =
        n < sizeof(simple_error_text) - 1u ? n : sizeof(simple_error_text) - 1u;
    memcpy(simple_error_text, message, copy);
    simple_error_text[copy] = '\0';
}

static void simple_set_error(const char *message) {
    simple_lock();
    simple_set_error_locked(message);
    simple_unlock();
}

int ech_init(void) {
    simple_lock();
    ech *existing = atomic_load_explicit(&simple_engine, memory_order_acquire);
    if (existing) {
        simple_unlock();
        return ECH_OK;
    }
    ech_config cfg = ech_config_default();
    char err[ECH_REASON_CAPACITY];
    err[0] = '\0';
    ech *engine = ech_create_ex(&cfg, err, sizeof(err));
    if (!engine) {
        atomic_store_explicit(&simple_engine, NULL, memory_order_release);
        simple_set_error_locked(err[0] ? err : "failed to initialize audio engine");
        simple_unlock();
        return ECH_ERR_INVALID;
    }
    if (!ech_is_ready(engine)) {
        const char *why = ech_last_error(engine);
        simple_set_error_locked(why ? why : "audio backend unavailable");
    } else {
        simple_set_error_locked("");
    }
    atomic_store_explicit(&simple_engine, engine, memory_order_release);
    simple_unlock();
    return ECH_OK;
}

void ech_shutdown(void) {
    simple_lock();
    ech *engine = atomic_exchange_explicit(&simple_engine, NULL,
                                           memory_order_acq_rel);
    simple_unlock();
    if (engine) ech_destroy(engine);
}

ech *ech_global(void) {
    return atomic_load_explicit(&simple_engine, memory_order_acquire);
}

ech_voice ech_play_simple(const ech_pcm *pcm) {
    ech *engine = ech_global();
    if (!engine) {
        simple_set_error("audio engine is not initialized");
        return 0;
    }
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = pcm;
    const ech_voice voice = ech_play_now(engine, &desc);
    if (voice == 0) {
        const char *why = ech_last_error(engine);
        simple_set_error(why ? why : "failed to start playback");
    } else {
        simple_set_error("");
    }
    return voice;
}

int ech_stop_simple(ech_voice voice) {
    ech *engine = ech_global();
    if (!engine) return ECH_ERR_INVALID;
    return ech_stop(engine, voice);
}

int ech_stop_all_simple(void) {
    ech *engine = ech_global();
    if (!engine) return ECH_ERR_INVALID;
    return ech_stop_all(engine);
}

const char *ech_simple_error(void) {
    return simple_error_text[0] ? simple_error_text : NULL;
}
