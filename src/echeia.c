/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia core: public API, monotonic clock, event ring, listener snapshot,
 * backend registry, renderer lifecycle, and transport rendering.
 */
#if !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "echeia_internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if ECH_HAS_DEFAULT_RENDERER
#include "echeia_default_internal.h"
#endif

static int engine_renderer_active(const ech *engine);

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <malloc.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread.h>
#include <time.h>
#else
#include <time.h>
#endif

/* ------------------------------------------------------------------------- */
/* Monotonic clock                                                           */
/* ------------------------------------------------------------------------- */

#ifdef _WIN32
static INIT_ONCE ech_qpc_once = INIT_ONCE_STATIC_INIT;
static uint64_t ech_qpc_freq;

static BOOL CALLBACK ech_qpc_init(PINIT_ONCE once, PVOID param,
                                  PVOID *context) {
    (void)once;
    (void)param;
    (void)context;
    LARGE_INTEGER freq;
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        ech_qpc_freq = (uint64_t)freq.QuadPart;
    }
    return TRUE;
}
#elif defined(__APPLE__)
static pthread_once_t ech_mach_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t ech_mach_info;

static void ech_mach_init(void) {
    if (mach_timebase_info(&ech_mach_info) != KERN_SUCCESS) {
        ech_mach_info.numer = 0;
        ech_mach_info.denom = 0;
    }
}
#endif

uint64_t ech_now_ns(void) {
#ifdef _WIN32
    InitOnceExecuteOnce(&ech_qpc_once, ech_qpc_init, NULL, NULL);
    const uint64_t f = ech_qpc_freq;
    if (f == 0) return 0;
    LARGE_INTEGER counter_li;
    if (!QueryPerformanceCounter(&counter_li)) return 0;
    const uint64_t c = (uint64_t)counter_li.QuadPart;
    const uint64_t sec = c / f;
    const uint64_t rem = c % f;
    return sec * 1000000000ull + (rem * 1000000000ull) / f;
#elif defined(__APPLE__)
    pthread_once(&ech_mach_once, ech_mach_init);
    const uint64_t numer = (uint64_t)ech_mach_info.numer;
    const uint64_t denom = (uint64_t)ech_mach_info.denom;
    if (denom == 0) return 0;
    const uint64_t ticks = (uint64_t)mach_absolute_time();
    if (numer == denom) return ticks;
    return (ticks / denom) * numer + ((ticks % denom) * numer) / denom;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

int64_t ech_time_delta_ns(uint64_t timestamp_ns, uint64_t anchor_ns) {
    const uint64_t diff = timestamp_ns - anchor_ns;
    if (diff <= (uint64_t)INT64_MAX) {
        return (int64_t)diff;
    }
    const uint64_t magnitude = (uint64_t)0 - diff;
    if (magnitude == (uint64_t)INT64_MAX + 1ull) {
        return INT64_MIN;
    }
    return -(int64_t)magnitude;
}

uint64_t ech_timestamp_frame_offset(int64_t delta_ns, uint32_t sample_rate) {
    if (delta_ns <= 0) return 0;
    const uint64_t d = (uint64_t)delta_ns;
    const uint64_t rate = (uint64_t)sample_rate;
    const uint64_t sec = d / 1000000000ull;
    const uint64_t rem = d % 1000000000ull;
    const uint64_t whole = sec * rate;
    const uint64_t fraction = (rem * rate + 500000000ull) / 1000000000ull;
    return whole + fraction;
}

/* ------------------------------------------------------------------------- */
/* Aligned allocation                                                        */
/* ------------------------------------------------------------------------- */

void *ech_alloc_aligned(size_t size, size_t alignment) {
#if defined(_WIN32)
    return _aligned_malloc(size, alignment);
#else
    if (size == 0) size = 1;
    void *ptr = NULL;
    if (posix_memalign(&ptr, alignment, size) != 0) return NULL;
    return ptr;
#endif
}

void ech_free_aligned(void *ptr) {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

/* ------------------------------------------------------------------------- */
/* Lock-free SPSC renderer event ring                                        */
/* ------------------------------------------------------------------------- */

void ech_event_ring_init(ech_event_ring *ring, ech_render_event *slots,
                         uint32_t capacity) {
    ring->slots = slots;
    ring->capacity = capacity;
    ring->mask = capacity - 1u;
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    atomic_init(&ring->dropped, 0);
}

int ech_event_ring_push(ech_event_ring *ring,
                        const ech_render_event *event) {
    const uint64_t head =
        atomic_load_explicit(&ring->head, memory_order_relaxed);
    const uint64_t tail =
        atomic_load_explicit(&ring->tail, memory_order_acquire);
    if (head - tail >= (uint64_t)ring->capacity) {
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
        return 0;
    }
    ring->slots[(uint32_t)head & ring->mask] = *event;
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return 1;
}

int ech_event_ring_pop(ech_event_ring *ring, ech_render_event *out) {
    const uint64_t tail =
        atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const uint64_t head =
        atomic_load_explicit(&ring->head, memory_order_acquire);
    if (tail == head) return 0;
    *out = ring->slots[(uint32_t)tail & ring->mask];
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return 1;
}

uint64_t ech_event_ring_dropped(const ech_event_ring *ring) {
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

/* ------------------------------------------------------------------------- */
/* Listener triple buffer                                                    */
/* ------------------------------------------------------------------------- */

/* The shared state packs the newest published slot index in bits 1..31 and a
 * dirty flag in bit 0. The writer swaps its back slot with the previous index;
 * the reader claims the newest slot when the dirty bit is set. */
#define ECH_TB_DIRTY_BIT 1u
#define ECH_TB_INDEX_SHIFT 1u
#define ECH_TB_SLOT_COUNT 3u

static uint32_t listener_tb_state(uint32_t index, int dirty) {
    return (index << ECH_TB_INDEX_SHIFT) |
           (dirty ? ECH_TB_DIRTY_BIT : 0u);
}

void ech_listener_tb_init(ech_listener_tb *tb, const ech_listener *initial) {
    for (uint32_t i = 0; i < ECH_TB_SLOT_COUNT; ++i) {
        tb->slots[i] = *initial;
    }
    tb->front = 0;
    tb->back = 1;
    atomic_init(&tb->state, listener_tb_state(2u, 0));
}

void ech_listener_tb_publish(ech_listener_tb *tb,
                             const ech_listener *listener) {
    const uint32_t back = tb->back;
    tb->slots[back] = *listener;
    const uint32_t previous = atomic_exchange_explicit(
        &tb->state, listener_tb_state(back, 1), memory_order_acq_rel);
    tb->back = previous >> ECH_TB_INDEX_SHIFT;
}

void ech_listener_tb_read(ech_listener_tb *tb, ech_listener *out) {
    const uint32_t state =
        atomic_load_explicit(&tb->state, memory_order_acquire);
    if (state & ECH_TB_DIRTY_BIT) {
        const uint32_t previous = atomic_exchange_explicit(
            &tb->state, listener_tb_state(tb->front, 0), memory_order_acq_rel);
        tb->front = previous >> ECH_TB_INDEX_SHIFT;
    }
    *out = tb->slots[tb->front];
}

/* ------------------------------------------------------------------------- */
/* Listener normalization and basis                                          */
/* ------------------------------------------------------------------------- */

void ech_listener_default(ech_listener *listener) {
    *listener = (ech_listener){
        .position = { .x = 0.0f, .y = 0.0f, .z = 0.0f },
        .forward = { .x = 0.0f, .y = 0.0f, .z = -1.0f },
        .up = { .x = 0.0f, .y = 1.0f, .z = 0.0f },
    };
}

static int normalize_vec3(ech_vec3 in, ech_vec3 *out) {
    if (!isfinite(in.x) || !isfinite(in.y) || !isfinite(in.z)) return 0;
    const double x = (double)in.x;
    const double y = (double)in.y;
    const double z = (double)in.z;
    const double len2 = x * x + y * y + z * z;
    if (!(len2 > 1e-12) || !isfinite(len2)) return 0;
    const double inv = 1.0 / sqrt(len2);
    out->x = (float)(x * inv);
    out->y = (float)(y * inv);
    out->z = (float)(z * inv);
    return 1;
}

static int cross_normalized(ech_vec3 a, ech_vec3 b, ech_vec3 *out) {
    const double x = (double)a.y * (double)b.z - (double)a.z * (double)b.y;
    const double y = (double)a.z * (double)b.x - (double)a.x * (double)b.z;
    const double z = (double)a.x * (double)b.y - (double)a.y * (double)b.x;
    const double len2 = x * x + y * y + z * z;
    if (!(len2 > 1e-12) || !isfinite(len2)) return 0;
    const double inv = 1.0 / sqrt(len2);
    out->x = (float)(x * inv);
    out->y = (float)(y * inv);
    out->z = (float)(z * inv);
    return 1;
}

static int orthogonalize_unit(ech_vec3 forward, ech_vec3 candidate,
                              ech_vec3 *out) {
    const double dot = (double)forward.x * (double)candidate.x +
                       (double)forward.y * (double)candidate.y +
                       (double)forward.z * (double)candidate.z;
    ech_vec3 projected;
    projected.x = (float)((double)candidate.x - dot * (double)forward.x);
    projected.y = (float)((double)candidate.y - dot * (double)forward.y);
    projected.z = (float)((double)candidate.z - dot * (double)forward.z);
    return normalize_vec3(projected, out);
}

void ech_listener_sanitize(const ech_listener *input,
                           const ech_listener *last_valid,
                           ech_listener *out) {
    if (!out) return;
    ech_listener def;
    ech_listener_default(&def);
    const ech_listener *last = last_valid ? last_valid : &def;
    ech_listener res = *last;

    if (!input) {
        *out = res;
        return;
    }

    if (isfinite(input->position.x)) res.position.x = input->position.x;
    if (isfinite(input->position.y)) res.position.y = input->position.y;
    if (isfinite(input->position.z)) res.position.z = input->position.z;

    ech_vec3 forward;
    if (normalize_vec3(input->forward, &forward)) {
        res.forward = forward;
    } else if (!normalize_vec3(last->forward, &res.forward)) {
        res.forward = def.forward;
    }

    ech_vec3 up_input;
    if (!normalize_vec3(input->up, &up_input)) {
        if (!normalize_vec3(last->up, &up_input)) {
            up_input = def.up;
        }
    }
    ech_vec3 up;
    if (!orthogonalize_unit(res.forward, up_input, &up)) {
        if (!normalize_vec3(last->up, &up_input) ||
            !orthogonalize_unit(res.forward, up_input, &up)) {
            res.forward = def.forward;
            res.up = def.up;
            *out = res;
            return;
        }
    }
    res.up = up;

    ech_vec3 right = {0.0f, 0.0f, 0.0f};
    if (!cross_normalized(res.forward, res.up, &right)) {
        res.forward = def.forward;
        res.up = def.up;
    }
    *out = res;
}

ech_listener_basis ech_compute_listener_basis(const ech_listener *listener) {
    ech_listener def;
    ech_listener_default(&def);
    ech_listener sanitized;
    ech_listener_sanitize(listener, &def, &sanitized);
    ech_vec3 right = {0.0f, 0.0f, 0.0f};
    if (!cross_normalized(sanitized.forward, sanitized.up, &right)) {
        sanitized.forward = def.forward;
        sanitized.up = def.up;
        (void)cross_normalized(sanitized.forward, sanitized.up, &right);
    }
    ech_listener_basis basis;
    basis.position = sanitized.position;
    basis.forward = sanitized.forward;
    basis.up = sanitized.up;
    basis.right = right;
    return basis;
}

static int listener_equal(const ech_listener *a, const ech_listener *b) {
    return a->position.x == b->position.x &&
           a->position.y == b->position.y &&
           a->position.z == b->position.z &&
           a->forward.x == b->forward.x &&
           a->forward.y == b->forward.y &&
           a->forward.z == b->forward.z &&
           a->up.x == b->up.x &&
           a->up.y == b->up.y &&
           a->up.z == b->up.z;
}

/* ------------------------------------------------------------------------- */
/* Configuration defaults and backend registry                               */
/* ------------------------------------------------------------------------- */

ech_config ech_config_default(void) {
    return (ech_config){
        .backend = ECH_BACKEND_AUTO,
        .app_name = "echeia",
        .device = NULL,
        .sample_rate = 48000,
        .buffer_frames = 256,
        .max_voices = 64,
        .event_capacity = ECH_DEFAULT_EVENT_CAPACITY,
    };
}

int ech_has_default_renderer(void) { return ECH_HAS_DEFAULT_RENDERER ? 1 : 0; }

ech_play_desc ech_play_desc_default(void) {
    return (ech_play_desc){
        .pcm = NULL,
        .position = { .x = 0.0f, .y = 0.0f, .z = 0.0f },
        .gain = 1.0f,
        .pitch = 1.0f,
        .min_distance = 1.0f,
        .max_distance = 64.0f,
        .spatial = 1,
        .priority = 128,
    };
}

const ech_backend_ops *ech_offline_backend_factory(void);
#if defined(ECHEIA_HAS_PIPEWIRE)
const ech_backend_ops *ech_pipewire_backend_factory(void);
#endif
#if defined(ECHEIA_HAS_ALSA)
const ech_backend_ops *ech_alsa_backend_factory(void);
#endif
#if defined(ECHEIA_HAS_WASAPI)
const ech_backend_ops *ech_wasapi_backend_factory(void);
#endif
#if defined(ECHEIA_HAS_COREAUDIO)
const ech_backend_ops *ech_coreaudio_backend_factory(void);
#endif

#define ECH_REALTIME_BACKEND_FEATURES                                         \
    (ECH_BACKEND_FEATURE_REALTIME | ECH_BACKEND_FEATURE_DEVICE_SELECTION |     \
     ECH_BACKEND_FEATURE_RENDERER_INFO)

static const ech_backend_descriptor ech_builtin_backends[] = {
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_NONE,
        .name = "none",
        .compile_feature = "built-in",
        .priority = 0u,
        .features = 0u,
        .factory = NULL,
    },
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_OFFLINE,
        .name = "offline",
        .compile_feature = "built-in",
        .priority = 0u,
        .features = ECH_BACKEND_FEATURE_OFFLINE |
                    ECH_BACKEND_FEATURE_RENDERER_INFO |
                    ECH_BACKEND_FEATURE_MANUAL_RENDER,
        .factory = ech_offline_backend_factory,
    },
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_PIPEWIRE,
        .name = "pipewire",
        .compile_feature = "ECHEIA_HAS_PIPEWIRE",
        .priority = 30u,
        .features = ECH_REALTIME_BACKEND_FEATURES,
#if defined(ECHEIA_HAS_PIPEWIRE)
        .factory = ech_pipewire_backend_factory,
#else
        .factory = NULL,
#endif
    },
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_ALSA,
        .name = "alsa",
        .compile_feature = "ECHEIA_HAS_ALSA",
        .priority = 20u,
        .features = ECH_REALTIME_BACKEND_FEATURES,
#if defined(ECHEIA_HAS_ALSA)
        .factory = ech_alsa_backend_factory,
#else
        .factory = NULL,
#endif
    },
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_WASAPI,
        .name = "wasapi",
        .compile_feature = "ECHEIA_HAS_WASAPI",
        .priority = 30u,
        .features = ECH_REALTIME_BACKEND_FEATURES,
#if defined(ECHEIA_HAS_WASAPI)
        .factory = ech_wasapi_backend_factory,
#else
        .factory = NULL,
#endif
    },
    {
        .abi_version = ECH_BACKEND_ABI_VERSION,
        .backend = ECH_BACKEND_COREAUDIO,
        .name = "coreaudio",
        .compile_feature = "ECHEIA_HAS_COREAUDIO",
        .priority = 30u,
        .features = ECH_REALTIME_BACKEND_FEATURES,
#if defined(ECHEIA_HAS_COREAUDIO)
        .factory = ech_coreaudio_backend_factory,
#else
        .factory = NULL,
#endif
    },
};

#define ECH_MAX_CUSTOM_BACKENDS 8u
#define ECH_MAX_BACKEND_CANDIDATES 16u
static ech_backend_descriptor ech_custom_backends[ECH_MAX_CUSTOM_BACKENDS];
static size_t ech_custom_backend_count;
static atomic_flag ech_registry_lock_flag = ATOMIC_FLAG_INIT;

static void registry_lock(void) {
    while (atomic_flag_test_and_set_explicit(&ech_registry_lock_flag,
                                             memory_order_acquire)) {
    }
}

static void registry_unlock(void) {
    atomic_flag_clear_explicit(&ech_registry_lock_flag, memory_order_release);
}

static int backend_enum_valid(ech_backend backend) {
    return backend == ECH_BACKEND_NONE || backend == ECH_BACKEND_AUTO ||
           backend == ECH_BACKEND_PIPEWIRE || backend == ECH_BACKEND_ALSA ||
           backend == ECH_BACKEND_WASAPI || backend == ECH_BACKEND_COREAUDIO ||
           backend == ECH_BACKEND_OFFLINE || ech_backend_is_custom(backend);
}

static int config_valid(const ech_config *config) {
    if (!backend_enum_valid(config->backend)) return 0;
    if (config->sample_rate < ECH_MIN_SAMPLE_RATE ||
        config->sample_rate > ECH_MAX_SAMPLE_RATE) {
        return 0;
    }
    if (config->buffer_frames < ECH_MIN_BUFFER_FRAMES ||
        config->buffer_frames > ECH_MAX_BUFFER_FRAMES) {
        return 0;
    }
    if (config->max_voices < 1u ||
        config->max_voices > ECH_MAX_VOICES_LIMIT) {
        return 0;
    }
    if (config->event_capacity < ECH_MIN_EVENT_CAPACITY ||
        config->event_capacity > ECH_MAX_EVENT_CAPACITY ||
        (config->event_capacity & (config->event_capacity - 1u)) != 0u) {
        return 0;
    }
    return 1;
}

static int registry_lookup_locked(ech_backend backend,
                                  ech_backend_descriptor *out) {
    for (size_t i = 0;
         i < sizeof(ech_builtin_backends) / sizeof(ech_builtin_backends[0]);
         ++i) {
        if (ech_builtin_backends[i].backend == backend) {
            *out = ech_builtin_backends[i];
            return 1;
        }
    }
    for (size_t i = 0; i < ech_custom_backend_count; ++i) {
        if (ech_custom_backends[i].backend == backend) {
            *out = ech_custom_backends[i];
            return 1;
        }
    }
    return 0;
}

static int registry_lookup(ech_backend backend,
                           ech_backend_descriptor *out) {
    registry_lock();
    const int found = registry_lookup_locked(backend, out);
    registry_unlock();
    return found;
}

int ech_backend_register(const ech_backend_descriptor *descriptor, char *err,
                         size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!descriptor || descriptor->abi_version != ECH_BACKEND_ABI_VERSION ||
        !ech_backend_is_custom(descriptor->backend) ||
        !descriptor->name || !descriptor->name[0] ||
        !descriptor->factory ||
        (descriptor->features & ~ECH_BACKEND_FEATURE_ALL) != 0u) {
        if (err && err_cap) {
            snprintf(err, err_cap, "invalid backend descriptor");
        }
        return ECH_ERR_INVALID;
    }
    registry_lock();
    ech_backend_descriptor existing;
    int duplicate =
        registry_lookup_locked(descriptor->backend, &existing) != 0;
    if (!duplicate) {
        for (size_t i = 0;
             i < sizeof(ech_builtin_backends) /
                     sizeof(ech_builtin_backends[0]);
             ++i) {
            if (strcmp(ech_builtin_backends[i].name, descriptor->name) == 0) {
                duplicate = 1;
                break;
            }
        }
    }
    if (!duplicate) {
        for (size_t i = 0; i < ech_custom_backend_count; ++i) {
            if (strcmp(ech_custom_backends[i].name, descriptor->name) == 0) {
                duplicate = 1;
                break;
            }
        }
    }
    if (duplicate) {
        registry_unlock();
        if (err && err_cap) {
            snprintf(err, err_cap, "backend id or name already registered");
        }
        return ECH_ERR_INVALID;
    }
    if (ech_custom_backend_count >= ECH_MAX_CUSTOM_BACKENDS) {
        registry_unlock();
        if (err && err_cap) {
            snprintf(err, err_cap, "backend registry is full");
        }
        return ECH_ERR_FULL;
    }
    ech_custom_backends[ech_custom_backend_count++] = *descriptor;
    registry_unlock();
    return ECH_OK;
}

static size_t registry_auto_candidates(ech_backend_descriptor *out,
                                       size_t capacity) {
    registry_lock();
    size_t count = 0;
    for (size_t i = 0;
         i < sizeof(ech_builtin_backends) / sizeof(ech_builtin_backends[0]);
         ++i) {
        if (count < capacity) out[count++] = ech_builtin_backends[i];
    }
    for (size_t i = 0; i < ech_custom_backend_count; ++i) {
        if (count < capacity) out[count++] = ech_custom_backends[i];
    }
    registry_unlock();

    /* Keep realtime candidates with a priority, highest priority first.
     * Stable insertion sort preserves table order for equal priorities. */
    size_t selected = 0;
    for (size_t i = 0; i < count; ++i) {
        if (out[i].priority == 0u ||
            (out[i].features & ECH_BACKEND_FEATURE_REALTIME) == 0u) {
            continue;
        }
        const ech_backend_descriptor item = out[i];
        size_t pos = selected;
        while (pos > 0 && out[pos - 1].priority < item.priority) {
            out[pos] = out[pos - 1];
            --pos;
        }
        out[pos] = item;
        ++selected;
    }
    return selected;
}

static void copy_text(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    const size_t n = strlen(src);
    const size_t copy = n < cap - 1u ? n : cap - 1u;
    memcpy(dst, src, copy);
    dst[copy] = '\0';
}

static void set_error_text(char *err, size_t cap, const char *msg) {
    if (err && cap) copy_text(err, cap, msg ? msg : "");
}

static void append_reason_text(char *buf, size_t cap, size_t *len,
                               const char *text) {
    if (!buf || cap == 0 || !text) return;
    if (*len >= cap - 1u) return;
    size_t avail = cap - 1u - *len;
    size_t n = strlen(text);
    if (n > avail) n = avail;
    memcpy(buf + *len, text, n);
    *len += n;
    buf[*len] = '\0';
}

void ech_backend_report_error(ech *engine, const char *message) {
    if (!engine) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &engine->error_publishing, &expected, 1, memory_order_acq_rel,
            memory_order_acquire)) {
        return;
    }
    copy_text(engine->error, sizeof(engine->error),
              message && message[0] ? message : "audio backend failure");
    atomic_store_explicit(&engine->error_published, 1, memory_order_release);
}

const char *ech_backend_error(const ech *engine) {
    if (!engine) return NULL;
    if (atomic_load_explicit(&engine->error_published, memory_order_acquire) ==
        0) {
        return NULL;
    }
    return engine->error;
}

void ech_renderer_report_error(ech *engine, const char *message) {
    if (!engine) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &engine->renderer_error_publishing, &expected, 1,
            memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    copy_text(engine->renderer_error, sizeof(engine->renderer_error),
              message && message[0] ? message : "audio renderer failure");
    atomic_store_explicit(&engine->renderer_error_published, 1,
                          memory_order_release);
}

static void renderer_shutdown(ech *engine) {
    if (!engine) return;
    void *state = engine->active_renderer_state;
    if (atomic_exchange_explicit(&engine->renderer_initialized, 0,
                                 memory_order_acq_rel) != 0 &&
        engine->renderer.shutdown) {
        engine->renderer.shutdown(state);
    }
    engine->active_renderer_state = NULL;
    memset(&engine->renderer_info, 0, sizeof(engine->renderer_info));
    engine->frame_index = 0;
}

static void set_unavailable(ech *engine, const char *reason,
                            ech_engine_status status, int expose_reason) {
    ech_capabilities *caps = ech_engine_caps_setup(engine);
    caps->backend = ECH_BACKEND_NONE;
    caps->backend_name = "none";
    caps->status = status;
    caps->effective_sample_rate = 0;
    caps->effective_buffer_frames = 0;
    caps->features = 0;
    engine->resolved_backend = ECH_BACKEND_NONE;
    engine->ops = NULL;
    engine->backend_state = NULL;
    copy_text(engine->reason, sizeof(engine->reason),
              reason ? reason : "audio backend unavailable");
    caps->unavailable_reason = expose_reason ? engine->reason : NULL;
    atomic_store_explicit(&engine->caps_active, 0u, memory_order_release);
}

static void record_unavailable(ech *engine, const char *reason,
                               ech_engine_status status) {
    set_unavailable(engine, reason, status, 1);
}

static int backend_host_render(void *context, float *out, uint32_t frames,
                               uint64_t anchor_ns) {
    return ech_transport_render((ech *)context, out, frames, anchor_ns);
}

static void backend_host_report_error(void *context, const char *message) {
    ech_backend_report_error((ech *)context, message);
}

static int ops_valid(const ech_backend_ops *ops) {
    return ops && ops->name && ops->prepare && ops->activate && ops->stop &&
           ops->destroy;
}

static void reset_start_state(ech *engine) {
    atomic_store_explicit(&engine->renderer_initialized, 0,
                          memory_order_release);
    atomic_store_explicit(&engine->renderer_failed, 0, memory_order_release);
    atomic_store_explicit(&engine->renderer_error_publishing, 0,
                          memory_order_release);
    atomic_store_explicit(&engine->renderer_error_published, 0,
                          memory_order_release);
    engine->renderer_error[0] = '\0';
    atomic_store_explicit(&engine->error_publishing, 0, memory_order_release);
    atomic_store_explicit(&engine->error_published, 0, memory_order_release);
    engine->error[0] = '\0';
}

static void clear_backend_binding(ech *engine) {
    engine->ops = NULL;
    engine->backend_state = NULL;
    engine->resolved_backend = ECH_BACKEND_NONE;
    engine->active_renderer_state = NULL;
}

static int prepare_backend(ech *engine, const ech_backend_descriptor *desc,
                           const ech_backend_ops *ops, char *err,
                           size_t err_cap, void **state_out,
                           ech_backend_caps *caps_out) {
    const ech_backend_config bcfg = {
        .backend = desc->backend,
        .app_name = engine->config.app_name,
        .device = engine->config.device,
        .sample_rate = engine->config.sample_rate,
        .buffer_frames = engine->config.buffer_frames,
        .max_voices = engine->config.max_voices,
    };
    const ech_backend_host host = {
        .context = engine,
        .render = backend_host_render,
        .report_error = backend_host_report_error,
    };
    ech_backend_caps bcaps;
    memset(&bcaps, 0, sizeof(bcaps));
    void *bstate = NULL;
    int rc = ops->prepare(&bcfg, &host, &bcaps, &bstate, err, err_cap);
    if (rc != 0) {
        if (bstate) ops->destroy(bstate);
        if (err && err_cap && err[0] == '\0') {
            set_error_text(err, err_cap, "backend prepare failed");
        }
        return 0;
    }
    if (!bstate || bcaps.sample_rate < ECH_MIN_SAMPLE_RATE ||
        bcaps.sample_rate > ECH_MAX_SAMPLE_RATE ||
        bcaps.buffer_frames == 0 ||
        bcaps.buffer_frames > ECH_MAX_RENDER_FRAMES) {
        if (bstate) ops->destroy(bstate);
        set_error_text(err, err_cap, "backend reported invalid capabilities");
        return 0;
    }
    *state_out = bstate;
    *caps_out = bcaps;
    return 1;
}

static int initialize_renderer(ech *engine, const ech_backend_caps *bcaps,
                               const ech_backend_ops *ops, void *bstate,
                               char *err, size_t err_cap, void **state_out,
                               ech_renderer_info *info_out) {
    const ech_renderer_init rcfg = {
        .abi_version = ECH_RENDERER_ABI_VERSION,
        .sample_rate = bcaps->sample_rate,
        .buffer_frames = bcaps->buffer_frames,
        .channels = 2u,
        .format = ECH_RENDER_FORMAT_F32_INTERLEAVED,
        .max_voices = engine->config.max_voices,
    };
    ech_renderer_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    void *rstate = engine->renderer.state;
    char rerr[ECH_REASON_CAPACITY];
    rerr[0] = '\0';
    int rc = engine->renderer.init(&rstate, &rcfg, &rinfo, rerr, sizeof(rerr));
    if (rc != 0) {
        ops->destroy(bstate);
        set_error_text(err, err_cap,
                       rerr[0] ? rerr : "renderer initialization failed");
        return 0;
    }
    const uint32_t valid_caps =
        ECH_RENDERER_CAP_PCM_SOURCES | ECH_RENDERER_CAP_OUTPUT_GUARDED;
    if (rinfo.format != ECH_RENDER_FORMAT_F32_INTERLEAVED ||
        rinfo.channels != 2u || (rinfo.caps & ~valid_caps) != 0u) {
        if (engine->renderer.shutdown) engine->renderer.shutdown(rstate);
        ops->destroy(bstate);
        set_error_text(err, err_cap,
                       "renderer: unsupported output format or invalid info");
        return 0;
    }
    *state_out = rstate;
    *info_out = rinfo;
    return 1;
}

/* Start one backend/renderer pair. Returns 0 on success, -1 for a backend
 * startup failure (fallback candidate), and -2 for a renderer failure (fatal
 * to engine creation). */
static int start_backend(ech *engine, const ech_backend_descriptor *desc,
                         const ech_backend_ops *ops, char *err,
                         size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (!ops_valid(ops)) {
        set_error_text(err, err_cap, "backend ops table is invalid");
        return -1;
    }

    reset_start_state(engine);

    void *bstate = NULL;
    ech_backend_caps bcaps;
    if (!prepare_backend(engine, desc, ops, err, err_cap, &bstate, &bcaps)) {
        return -1;
    }
    void *rstate = NULL;
    ech_renderer_info rinfo;
    if (!initialize_renderer(engine, &bcaps, ops, bstate, err, err_cap,
                             &rstate, &rinfo)) {
        return -2;
    }

    engine->ops = ops;
    engine->backend_state = bstate;
    engine->resolved_backend = desc->backend;
    engine->active_renderer_state = rstate;
    engine->renderer_info = rinfo;
    engine->frame_index = 0;
    ech_capabilities *caps = ech_engine_caps_setup(engine);
    caps->backend = desc->backend;
    caps->backend_name = desc->name;
    caps->status = ECH_STATUS_INITIALIZED;
    caps->unavailable_reason = NULL;
    caps->effective_sample_rate = bcaps.sample_rate;
    caps->effective_buffer_frames = bcaps.buffer_frames;
    caps->features = desc->features;
    atomic_store_explicit(&engine->caps_active, 0u, memory_order_release);
    atomic_store_explicit(&engine->renderer_initialized, 1,
                          memory_order_release);
    engine->reason[0] = '\0';

    int rc = ops->activate(bstate, err, err_cap);
    if (rc != 0) {
        if (err && err_cap && err[0] == '\0') {
            set_error_text(err, err_cap, "backend activation failed");
        }
        ops->stop(bstate);
        renderer_shutdown(engine);
        ops->destroy(bstate);
        clear_backend_binding(engine);
        set_unavailable(engine, "", ECH_STATUS_SILENT, 0);
        return -1;
    }
    return 0;
}

static int renderer_descriptor_valid(const ech_renderer *renderer) {
    if (!renderer) return 0;
    if (renderer->abi_version != ECH_RENDERER_ABI_VERSION) return 0;
    return renderer->init && renderer->process && renderer->shutdown;
}

static int validate_engine_request(const ech_config *config,
                                   const ech_renderer *renderer,
                                   ech_config *cfg_out, char *err,
                                   size_t err_cap) {
    *cfg_out = config ? *config : ech_config_default();
    if (!config_valid(cfg_out)) {
        set_error_text(err, err_cap, "invalid engine configuration");
        return 0;
    }
    if (renderer && !renderer_descriptor_valid(renderer)) {
        set_error_text(err, err_cap, "invalid renderer descriptor or ABI");
        return 0;
    }
    if (!renderer) {
#if !ECH_HAS_DEFAULT_RENDERER
        set_error_text(err, err_cap,
                       "default renderer not compiled into this build");
        return 0;
#endif
    }
    return 1;
}

static void free_engine_storage(ech *engine) {
    if (!engine) return;
    ech_free_aligned(engine->ring.slots);
    ech_free_aligned(engine->drain_events);
    engine->ring.slots = NULL;
    engine->drain_events = NULL;
}

static ech *allocate_engine(const ech_config *cfg,
                            const ech_renderer *renderer) {
    ech *engine = (ech *)ech_alloc_aligned(sizeof(ech), 64);
    if (!engine) return NULL;
    memset(engine, 0, sizeof(*engine));
    engine->config = *cfg;
    if (!engine->config.app_name) engine->config.app_name = "echeia";

    const size_t ring_bytes =
        (size_t)cfg->event_capacity * sizeof(ech_render_event);
    ech_render_event *ring_slots =
        (ech_render_event *)ech_alloc_aligned(ring_bytes, 64);
    ech_render_event *drain_events = (ech_render_event *)ech_alloc_aligned(
        (size_t)ECH_RING_DRAIN_BUDGET * sizeof(ech_render_event), 64);
    if (!ring_slots || !drain_events) {
        ech_free_aligned(ring_slots);
        ech_free_aligned(drain_events);
        ech_free_aligned(engine);
        return NULL;
    }
    engine->drain_events = drain_events;

    engine->caps_slots[0] = (ech_capabilities){
        .backend = ECH_BACKEND_NONE,
        .backend_name = "none",
        .unavailable_reason = NULL,
        .status = ECH_STATUS_SILENT,
        .requested_sample_rate = cfg->sample_rate,
        .requested_buffer_frames = cfg->buffer_frames,
        .effective_sample_rate = 0,
        .effective_buffer_frames = 0,
        .max_voices = cfg->max_voices,
        .features = 0,
    };
    memset(&engine->caps_slots[1], 0, sizeof(engine->caps_slots[1]));
    atomic_init(&engine->caps_active, 0u);

    ech_event_ring_init(&engine->ring, ring_slots, cfg->event_capacity);
    ech_listener default_listener;
    ech_listener_default(&default_listener);
    engine->last_listener = default_listener;
    ech_listener_tb_init(&engine->listener_tb, &default_listener);
    atomic_init(&engine->master_gain_bits, 0u);
    ech_master_gain_store(engine, 1.0f);
    atomic_init(&engine->error_publishing, 0);
    atomic_init(&engine->error_published, 0);
    atomic_init(&engine->renderer_initialized, 0);
    atomic_init(&engine->renderer_failed, 0);
    atomic_init(&engine->renderer_error_publishing, 0);
    atomic_init(&engine->renderer_error_published, 0);
    engine->next_voice_id = 0;
    engine->event_sequence = 0;
    engine->resolved_backend = ECH_BACKEND_NONE;

    if (renderer) {
        engine->renderer = *renderer;
        if (!engine->renderer.name) engine->renderer.name = "custom";
    } else {
#if ECH_HAS_DEFAULT_RENDERER
        engine->renderer = *ech_default_renderer_descriptor();
#else
        engine->renderer.name = "default";
#endif
    }
    engine->active_renderer_state = engine->renderer.state;
    return engine;
}

static void discard_engine(ech *engine) {
    if (!engine) return;
    if (engine->ops && engine->backend_state) {
        engine->ops->destroy(engine->backend_state);
    }
    free_engine_storage(engine);
    ech_free_aligned(engine);
}

static void append_candidate_failure(char *buf, size_t cap, size_t *len,
                                     int *any_failure, const char *name,
                                     const char *message) {
    if (*len > 0) append_reason_text(buf, cap, len, "; ");
    append_reason_text(buf, cap, len, name);
    append_reason_text(buf, cap, len, ": ");
    append_reason_text(buf, cap, len, message);
    *any_failure = 1;
}

/* Returns 1 when a backend started, 0 for a recorded fallback engine, and -1
 * for a fatal renderer failure. */
static int start_auto_backend(ech *engine, char *err, size_t err_cap) {
    ech_backend_descriptor candidates[ECH_MAX_BACKEND_CANDIDATES];
    const size_t count =
        registry_auto_candidates(candidates, ECH_MAX_BACKEND_CANDIDATES);
    char failures[ECH_REASON_CAPACITY];
    size_t failure_len = 0;
    failures[0] = '\0';
    int any_failure = 0;
    for (size_t i = 0; i < count; ++i) {
        const ech_backend_ops *ops =
            candidates[i].factory ? candidates[i].factory() : NULL;
        if (!ops) continue;
        char berr[ECH_REASON_CAPACITY];
        const int rc =
            start_backend(engine, &candidates[i], ops, berr, sizeof(berr));
        if (rc == 0) {
            engine->reason[0] = '\0';
            ech_engine_caps_setup(engine)->unavailable_reason = NULL;
            return 1;
        }
        if (rc == -2) {
            set_error_text(err, err_cap, berr);
            return -1;
        }
        append_candidate_failure(failures, sizeof(failures), &failure_len,
                                 &any_failure, candidates[i].name,
                                 berr[0] ? berr : "initialization failed");
    }

    char reason[ECH_REASON_CAPACITY];
    size_t reason_len = 0;
    reason[0] = '\0';
    append_reason_text(reason, sizeof(reason), &reason_len,
                       "auto: no audio backend available");
    if (any_failure) {
        append_reason_text(reason, sizeof(reason), &reason_len, " (");
        append_reason_text(reason, sizeof(reason), &reason_len, failures);
        append_reason_text(reason, sizeof(reason), &reason_len, ")");
    }
    record_unavailable(engine, reason, ECH_STATUS_FALLBACK);
    ech_backend_report_error(engine, engine->reason);
    return 0;
}

static int start_explicit_backend(ech *engine, ech_backend backend, char *err,
                                  size_t err_cap) {
    ech_backend_descriptor desc;
    if (!registry_lookup(backend, &desc)) {
        if (err && err_cap) {
            snprintf(err, err_cap, "backend %d: not registered", (int)backend);
        }
        return 0;
    }
    const ech_backend_ops *ops = desc.factory ? desc.factory() : NULL;
    if (!ops) {
        if (err && err_cap) {
            snprintf(err, err_cap, "%s: backend not compiled for this platform",
                     desc.name ? desc.name : "backend");
        }
        return 0;
    }
    char berr[ECH_REASON_CAPACITY];
    const int rc = start_backend(engine, &desc, ops, berr, sizeof(berr));
    if (rc != 0) {
        set_error_text(err, err_cap,
                       berr[0] ? berr : "backend initialization failed");
        return 0;
    }
    engine->reason[0] = '\0';
    ech_engine_caps_setup(engine)->unavailable_reason = NULL;
    return 1;
}

static ech *create_engine(const ech_config *config,
                          const ech_renderer *renderer, char *err,
                          size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    ech_config cfg;
    if (!validate_engine_request(config, renderer, &cfg, err, err_cap)) {
        return NULL;
    }

    ech *engine = allocate_engine(&cfg, renderer);
    if (!engine) {
        set_error_text(err, err_cap, "out of memory");
        return NULL;
    }

    if (cfg.backend == ECH_BACKEND_NONE) {
        record_unavailable(engine,
                           "none: audio backend disabled by configuration",
                           ECH_STATUS_SILENT);
        return engine;
    }
    if (cfg.backend == ECH_BACKEND_AUTO) {
        if (start_auto_backend(engine, err, err_cap) < 0) {
            discard_engine(engine);
            return NULL;
        }
        return engine;
    }
    if (!start_explicit_backend(engine, cfg.backend, err, err_cap)) {
        discard_engine(engine);
        return NULL;
    }
    return engine;
}

ech *ech_create_with_renderer_ex(const ech_config *config,
                                 const ech_renderer *renderer, char *err,
                                 size_t err_cap) {
    return create_engine(config, renderer, err, err_cap);
}

ech *ech_create_with_renderer(const ech_config *config,
                              const ech_renderer *renderer) {
    return create_engine(config, renderer, NULL, 0);
}

ech *ech_create_ex(const ech_config *config, char *err, size_t err_cap) {
    return create_engine(config, NULL, err, err_cap);
}

ech *ech_create(const ech_config *config) {
    return create_engine(config, NULL, NULL, 0);
}

void ech_destroy(ech *engine) {
    if (!engine) return;
    if (engine->ops && engine->backend_state) {
        if (engine->ops->stop) engine->ops->stop(engine->backend_state);
    }
    renderer_shutdown(engine);
    if (engine->ops && engine->backend_state && engine->ops->destroy) {
        engine->ops->destroy(engine->backend_state);
    }
    engine->ops = NULL;
    engine->backend_state = NULL;
    free_engine_storage(engine);
    ech_free_aligned(engine);
}

const ech_capabilities *ech_capabilities_get(const ech *engine) {
    return engine ? ech_engine_caps(engine) : NULL;
}

int ech_is_ready(const ech *engine) {
    if (!engine) return 0;
    const ech_capabilities *caps = ech_engine_caps(engine);
    return caps->status == ECH_STATUS_INITIALIZED &&
           engine_renderer_active(engine);
}

const char *ech_last_error(const ech *engine) {
    if (!engine) return "invalid engine";
    const char *renderer_error = ech_renderer_error(engine);
    if (renderer_error) return renderer_error;
    const char *backend_error = ech_backend_error(engine);
    if (backend_error) return backend_error;
    const ech_capabilities *caps = ech_engine_caps(engine);
    return caps->unavailable_reason;
}

/* ------------------------------------------------------------------------- */
/* Listener / master gain / voice command API                                */
/* ------------------------------------------------------------------------- */

void ech_set_listener(ech *engine, const ech_listener *listener) {
    if (!engine) return;
    ech_listener sanitized;
    ech_listener_sanitize(listener, &engine->last_listener, &sanitized);
    if (listener_equal(&sanitized, &engine->last_listener)) return;
    engine->last_listener = sanitized;
    ech_listener_tb_publish(&engine->listener_tb, &sanitized);
}

void ech_set_master_gain(ech *engine, float gain) {
    if (!engine) return;
    ech_master_gain_store(engine, ech_sanitize_master_gain(gain));
}

float ech_master_gain(const ech *engine) {
    if (!engine) return 1.0f;
    return ech_master_gain_load(engine);
}

static float sanitize_position_component(float value) {
    return isfinite(value) ? value : 0.0f;
}

static ech_vec3 sanitize_position(ech_vec3 position) {
    return (ech_vec3){
        .x = sanitize_position_component(position.x),
        .y = sanitize_position_component(position.y),
        .z = sanitize_position_component(position.z),
    };
}

static int engine_renderer_failed(const ech *engine) {
    return engine &&
           atomic_load_explicit(&engine->renderer_failed,
                                memory_order_acquire) != 0;
}

static int engine_renderer_active(const ech *engine) {
    return engine &&
           atomic_load_explicit(&engine->renderer_initialized,
                                memory_order_acquire) != 0 &&
           !engine_renderer_failed(engine);
}

static int engine_pcm_capable(const ech *engine) {
    return engine_renderer_active(engine) && engine->ops &&
           (engine->renderer_info.caps & ECH_RENDERER_CAP_PCM_SOURCES) != 0;
}

static int push_core_event(ech *engine, uint32_t type, const void *payload,
                           uint32_t payload_size, uint64_t timestamp_ns) {
    if (!engine || payload_size > ECH_RENDER_EVENT_PAYLOAD_MAX) return 0;
    ech_render_event event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.payload_size = payload_size;
    event.timestamp_ns = timestamp_ns;
    uint64_t sequence = engine->event_sequence + 1ull;
    if (sequence == 0) sequence = 1ull;
    event.sequence = sequence;
    if (payload_size > 0 && payload) {
        memcpy(event.payload.bytes, payload, payload_size);
    }
    if (!ech_event_ring_push(&engine->ring, &event)) return 0;
    engine->event_sequence = sequence;
    return 1;
}

static int play_desc_valid(const ech_play_desc *desc) {
    const ech_pcm *src = desc->pcm;
    if (!src->samples || src->frame_count == 0) return 0;
    if (src->sample_rate < ECH_MIN_SAMPLE_RATE ||
        src->sample_rate > ECH_MAX_SAMPLE_RATE) {
        return 0;
    }
    if (src->channels != 1 && src->channels != 2) return 0;
    return isfinite(desc->gain) && isfinite(desc->pitch) &&
           desc->pitch > 0.0f;
}

static void sanitize_play_loop(ech_pcm *pcm, const ech_pcm *src) {
    pcm->looped = src->looped ? 1u : 0u;
    pcm->loop_start = 0;
    pcm->loop_end = 0;
    if (!pcm->looped) return;
    uint32_t start = src->loop_start;
    uint32_t end = src->loop_end == 0 ? src->frame_count : src->loop_end;
    if (start > src->frame_count) start = src->frame_count;
    if (end > src->frame_count) end = src->frame_count;
    if (end > start && (end - start) >= 2u) {
        pcm->loop_start = start;
        pcm->loop_end = end;
        pcm->looped = 1u;
    } else {
        pcm->looped = 0u;
    }
}

static void sanitize_play_distances(const ech_play_desc *desc, float *min_out,
                                    float *max_out) {
    float min_d = desc->min_distance;
    if (!isfinite(min_d) || min_d <= 0.0f) min_d = 1.0f;
    float max_d = desc->max_distance;
    if (!isfinite(max_d) || max_d <= min_d) max_d = 64.0f;
    if (max_d <= min_d) max_d = min_d * 2.0f;
    if (!isfinite(max_d)) {
        min_d = 1.0f;
        max_d = 64.0f;
    }
    *min_out = min_d;
    *max_out = max_d;
}

static void fill_play_event(const ech_play_desc *desc, uint64_t voice_id,
                            ech_render_play_event *play) {
    const ech_pcm *src = desc->pcm;
    memset(play, 0, sizeof(*play));
    play->pcm = *src;
    sanitize_play_loop(&play->pcm, src);
    play->position = sanitize_position(desc->position);
    play->gain =
        ech_clampf(desc->gain < 0.0f ? 0.0f : desc->gain, 0.0f, ECH_MAX_GAIN);
    play->pitch = ech_clampf(desc->pitch, ECH_MIN_PITCH, ECH_MAX_PITCH);
    sanitize_play_distances(desc, &play->min_distance, &play->max_distance);
    play->spatial = desc->spatial ? 1u : 0u;
    play->priority = desc->priority;
    play->voice = voice_id;
}

ech_voice ech_play_at(ech *engine, const ech_play_desc *desc,
                      uint64_t timestamp_ns) {
    if (!engine || !desc || !desc->pcm) return 0;
    if (atomic_load_explicit(&engine->error_published, memory_order_acquire) ||
        engine_renderer_failed(engine)) {
        return 0;
    }
    if (!engine_pcm_capable(engine)) return 0;
    if (!play_desc_valid(desc)) return 0;

    uint64_t candidate = engine->next_voice_id + 1ull;
    if (candidate == 0) candidate = 1ull;
    ech_render_play_event play;
    fill_play_event(desc, candidate, &play);

    if (!push_core_event(engine, ECH_RENDER_EVENT_PLAY, &play,
                         (uint32_t)sizeof(play), timestamp_ns)) {
        return 0;
    }
    engine->next_voice_id = candidate;
    return candidate;
}

ech_voice ech_play(ech *engine, const ech_play_desc *desc,
                   uint64_t timestamp_ns) {
    return ech_play_at(engine, desc, timestamp_ns);
}

ech_voice ech_play_now(ech *engine, const ech_play_desc *desc) {
    return ech_play_at(engine, desc, 0);
}

int ech_stop(ech *engine, ech_voice voice) {
    if (!engine || voice == 0) return ECH_ERR_INVALID;
    if (!engine->ops) return ECH_OK;
    if (!engine_pcm_capable(engine)) return ECH_ERR_UNSUPPORTED;
    ech_render_voice_event event = { .voice = voice };
    return push_core_event(engine, ECH_RENDER_EVENT_STOP, &event,
                           (uint32_t)sizeof(event), 0)
               ? ECH_OK
               : ECH_ERR_FULL;
}

int ech_stop_all(ech *engine) {
    if (!engine) return ECH_ERR_INVALID;
    if (!engine->ops) return ECH_OK;
    if (!engine_pcm_capable(engine)) return ECH_ERR_UNSUPPORTED;
    return push_core_event(engine, ECH_RENDER_EVENT_STOP_ALL, NULL, 0, 0)
               ? ECH_OK
               : ECH_ERR_FULL;
}

static uint32_t sanitize_voice_update(const ech_voice_update *update,
                                      ech_voice_update *out) {
    uint32_t flags = update->flags &
        (uint32_t)(ECH_UPDATE_POSITION | ECH_UPDATE_GAIN | ECH_UPDATE_PITCH);
    memset(out, 0, sizeof(*out));
    if (flags & ECH_UPDATE_POSITION) {
        out->position = sanitize_position(update->position);
    }
    if (flags & ECH_UPDATE_GAIN) {
        if (isfinite(update->gain)) {
            out->gain = ech_clampf(update->gain, 0.0f, ECH_MAX_GAIN);
        } else {
            flags &= ~(uint32_t)ECH_UPDATE_GAIN;
        }
    }
    if (flags & ECH_UPDATE_PITCH) {
        if (isfinite(update->pitch) && update->pitch > 0.0f) {
            out->pitch =
                ech_clampf(update->pitch, ECH_MIN_PITCH, ECH_MAX_PITCH);
        } else {
            flags &= ~(uint32_t)ECH_UPDATE_PITCH;
        }
    }
    out->flags = flags;
    return flags;
}

int ech_update_voice(ech *engine, ech_voice voice,
                     const ech_voice_update *update) {
    if (!engine || voice == 0 || !update) return ECH_ERR_INVALID;
    ech_voice_update sanitized;
    const uint32_t flags = sanitize_voice_update(update, &sanitized);
    if (engine_renderer_failed(engine)) return ECH_ERR_UNSUPPORTED;
    if (flags == 0) return ECH_OK;
    if (!engine->ops) return ECH_OK;
    if (!engine_pcm_capable(engine)) return ECH_ERR_UNSUPPORTED;

    ech_render_update_event event;
    memset(&event, 0, sizeof(event));
    event.voice = voice;
    event.update = sanitized;
    return push_core_event(engine, ECH_RENDER_EVENT_UPDATE_VOICE, &event,
                           (uint32_t)sizeof(event), 0)
               ? ECH_OK
               : ECH_ERR_FULL;
}

int ech_set_voice_position(ech *engine, ech_voice voice, ech_vec3 position) {
    const ech_voice_update update = {
        .flags = ECH_UPDATE_POSITION,
        .position = position,
    };
    return ech_update_voice(engine, voice, &update);
}

int ech_set_voice_gain(ech *engine, ech_voice voice, float gain) {
    const ech_voice_update update = {
        .flags = ECH_UPDATE_GAIN,
        .gain = gain,
    };
    return ech_update_voice(engine, voice, &update);
}

int ech_set_voice_pitch(ech *engine, ech_voice voice, float pitch) {
    const ech_voice_update update = {
        .flags = ECH_UPDATE_PITCH,
        .pitch = pitch,
    };
    return ech_update_voice(engine, voice, &update);
}

int ech_post_render_event(ech *engine, uint32_t type, const void *payload,
                          uint32_t payload_size, uint64_t timestamp_ns) {
    if (!engine || type < ECH_RENDER_EVENT_USER_MIN ||
        payload_size > ECH_RENDER_EVENT_PAYLOAD_MAX ||
        (payload_size > 0 && !payload)) {
        return ECH_ERR_INVALID;
    }
    if (!engine_renderer_active(engine)) return ECH_ERR_UNSUPPORTED;
    return push_core_event(engine, type, payload, payload_size, timestamp_ns)
               ? ECH_OK
               : ECH_ERR_FULL;
}

uint64_t ech_dropped_commands(const ech *engine) {
    return engine ? ech_event_ring_dropped(&engine->ring) : 0;
}

const ech_renderer_info *ech_renderer_info_get(const ech *engine) {
    if (!engine ||
        atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0) {
        return NULL;
    }
    return &engine->renderer_info;
}

const char *ech_renderer_name(const ech *engine) {
    if (!engine ||
        atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0) {
        return NULL;
    }
    return engine->renderer.name;
}

const char *ech_renderer_error(const ech *engine) {
    if (!engine ||
        atomic_load_explicit(&engine->renderer_error_published,
                             memory_order_acquire) == 0) {
        return NULL;
    }
    return engine->renderer_error;
}

uint64_t ech_dropped_voices(const ech *engine) {
    if (!engine ||
        atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0 ||
        !engine->renderer.stats) {
        return 0;
    }
    ech_renderer_stats stats;
    memset(&stats, 0, sizeof(stats));
    engine->renderer.stats(engine->active_renderer_state, &stats);
    return stats.dropped_voices;
}

/* ------------------------------------------------------------------------- */
/* Transport render, block splitting, and final output guard                 */
/* ------------------------------------------------------------------------- */

static uint64_t ech_frame_offset_ns(uint32_t frames, uint32_t rate) {
    if (rate == 0) return 0;
    const uint64_t whole = (uint64_t)(frames / rate);
    const uint64_t rem = (uint64_t)(frames % rate);
    return whole * 1000000000ull + (rem * 1000000000ull) / (uint64_t)rate;
}

void ech_output_guard(float *out, uint32_t frames) {
    if (!out) return;
    for (size_t i = 0; i < (size_t)frames * 2u; ++i) {
        float v = out[i];
        if (!isfinite(v)) {
            v = 0.0f;
        } else {
            v = ech_flush_denormal(v);
        }
        out[i] = ech_clampf(v, -1.0f, 1.0f);
    }
}

static void zero_output(float *out, uint32_t frames) {
    if (out && frames > 0) {
        memset(out, 0, (size_t)frames * 2u * sizeof(float));
    }
}

static void latch_renderer_failure(ech *engine) {
    ech_renderer_report_error(engine, "renderer: process failed");
    copy_text(engine->reason, sizeof(engine->reason), "renderer: process failed");
    const uint32_t current = atomic_load_explicit(&engine->caps_active,
                                                  memory_order_acquire);
    const uint32_t next = (current & 1u) ^ 1u;
    engine->caps_slots[next] = engine->caps_slots[current & 1u];
    engine->caps_slots[next].status = ECH_STATUS_RENDERER_FAILED;
    engine->caps_slots[next].unavailable_reason = engine->reason;
    atomic_store_explicit(&engine->caps_active, next, memory_order_release);
    atomic_store_explicit(&engine->renderer_failed, 1, memory_order_release);
}

static void fill_render_block(ech_render_block *block, float *out,
                              uint32_t frames, uint64_t frame_index,
                              uint64_t anchor_ns, float master_gain,
                              const ech_render_event *events,
                              uint32_t event_count,
                              const ech_listener *listener) {
    memset(block, 0, sizeof(*block));
    block->out = out;
    block->frames = frames;
    block->frame_index = frame_index;
    block->anchor_ns = anchor_ns;
    block->master_gain = master_gain;
    block->events = events;
    block->event_count = event_count;
    block->listener = *listener;
}

static uint32_t render_block_limit(const ech *engine) {
    uint32_t limit = engine->renderer_info.max_block_frames;
    const uint32_t preferred = engine->renderer_info.preferred_block_frames;
    if (preferred > 0u && (limit == 0u || preferred < limit)) {
        limit = preferred;
    }
    return limit;
}

int ech_transport_render(ech *engine, float *out, uint32_t frames,
                         uint64_t anchor_ns) {
    if (!engine) return -1;
    if (atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0) {
        zero_output(out, frames);
        return -1;
    }
    if (frames > 0 && !out) return -1;

    uint32_t event_count = 0;
    while (event_count < ECH_RING_DRAIN_BUDGET &&
           ech_event_ring_pop(&engine->ring,
                              &engine->drain_events[event_count])) {
        ++event_count;
    }

    if (atomic_load_explicit(&engine->renderer_failed, memory_order_acquire)) {
        zero_output(out, frames);
        return -1;
    }

    ech_listener listener;
    ech_listener_tb_read(&engine->listener_tb, &listener);
    const float master_gain =
        ech_sanitize_master_gain(ech_master_gain_load(engine));
    const ech_capabilities *caps = ech_engine_caps(engine);
    const uint32_t rate = caps->effective_sample_rate;
    const int output_guarded =
        (engine->renderer_info.caps & ECH_RENDERER_CAP_OUTPUT_GUARDED) != 0u;
    void *renderer_state = engine->active_renderer_state;

    if (frames == 0) {
        ech_render_block block;
        fill_render_block(&block, NULL, 0, engine->frame_index, anchor_ns,
                          master_gain, engine->drain_events, event_count,
                          &listener);
        if (engine->renderer.process(renderer_state, &block) != 0) {
            latch_renderer_failure(engine);
            return -1;
        }
        return 0;
    }

    uint32_t offset = 0;
    bool first = true;
    const uint32_t limit = render_block_limit(engine);
    while (offset < frames) {
        uint32_t chunk = frames - offset;
        if (limit > 0u && chunk > limit) chunk = limit;

        ech_render_block block;
        fill_render_block(&block, out + (size_t)offset * 2u, chunk,
                          engine->frame_index,
                          anchor_ns + ech_frame_offset_ns(offset, rate),
                          master_gain,
                          first ? engine->drain_events : NULL,
                          first ? event_count : 0u, &listener);
        if (engine->renderer.process(renderer_state, &block) != 0) {
            latch_renderer_failure(engine);
            zero_output(out, frames);
            return -1;
        }
        if (!output_guarded) {
            ech_output_guard(block.out, chunk);
        }
        engine->frame_index += chunk;
        offset += chunk;
        first = false;
    }
    return 0;
}

int ech_render(ech *engine, float *out, uint32_t frames,
               uint64_t anchor_ns) {
    if (!engine) return ECH_ERR_INVALID;
    if (frames > ECH_MAX_RENDER_FRAMES) return ECH_ERR_INVALID;
    if (frames > 0 && !out) return ECH_ERR_INVALID;
    if (engine_renderer_failed(engine)) {
        zero_output(out, frames);
        return ECH_ERR_UNSUPPORTED;
    }
    if (!engine_renderer_active(engine)) return ECH_ERR_UNSUPPORTED;
    const ech_capabilities *caps = ech_engine_caps(engine);
    if ((caps->features & ECH_BACKEND_FEATURE_MANUAL_RENDER) == 0u) {
        return ECH_ERR_UNSUPPORTED;
    }
    return ech_transport_render(engine, out, frames, anchor_ns) == 0
               ? ECH_OK
               : ECH_ERR_UNSUPPORTED;
}
