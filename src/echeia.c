/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Echeia core: public API, monotonic clock, lock-free SPSC command ring,
 * listener triple buffer, voice table/stealing, and render orchestration.
 */
#if !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "echeia_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
/* Lock-free SPSC command ring                                               */
/* ------------------------------------------------------------------------- */

_Static_assert((ECH_CMD_CAPACITY & (ECH_CMD_CAPACITY - 1u)) == 0,
               "command ring capacity must be a power of two");
_Static_assert(ECH_CMD_CAPACITY >= 1024u && ECH_CMD_CAPACITY <= 2048u,
               "command ring capacity out of range");
_Static_assert(ECH_ITD_DELAY_FRAMES >= 256u, "ITD delay line too short");

void ech_cmd_ring_init(ech_cmd_ring *ring) {
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    atomic_init(&ring->dropped, 0);
}

int ech_cmd_ring_push(ech_cmd_ring *ring, const ech_command *command) {
    const uint64_t head =
        atomic_load_explicit(&ring->head, memory_order_relaxed);
    const uint64_t tail =
        atomic_load_explicit(&ring->tail, memory_order_acquire);
    if (head - tail >= (uint64_t)ECH_CMD_CAPACITY) {
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
        return 0;
    }
    ring->slots[head & ECH_CMD_MASK] = *command;
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return 1;
}

int ech_cmd_ring_pop(ech_cmd_ring *ring, ech_command *out) {
    const uint64_t tail =
        atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const uint64_t head =
        atomic_load_explicit(&ring->head, memory_order_acquire);
    if (tail == head) return 0;
    *out = ring->slots[tail & ECH_CMD_MASK];
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return 1;
}

uint64_t ech_cmd_ring_dropped(const ech_cmd_ring *ring) {
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

/* ------------------------------------------------------------------------- */
/* Lock-free SPSC renderer event ring                                        */
/* ------------------------------------------------------------------------- */

void ech_event_ring_init(ech_event_ring *ring) {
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
    if (head - tail >= (uint64_t)ECH_CMD_CAPACITY) {
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
        return 0;
    }
    ring->slots[head & ECH_CMD_MASK] = *event;
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return 1;
}

int ech_event_ring_pop(ech_event_ring *ring, ech_render_event *out) {
    const uint64_t tail =
        atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const uint64_t head =
        atomic_load_explicit(&ring->head, memory_order_acquire);
    if (tail == head) return 0;
    *out = ring->slots[tail & ECH_CMD_MASK];
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return 1;
}

uint64_t ech_event_ring_dropped(const ech_event_ring *ring) {
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

/* ------------------------------------------------------------------------- */
/* Listener triple buffer                                                    */
/* ------------------------------------------------------------------------- */

void ech_listener_tb_init(ech_listener_tb *tb, const ech_listener *initial) {
    for (uint32_t i = 0; i < 3u; ++i) {
        tb->slots[i] = *initial;
    }
    tb->front = 0;
    tb->back = 1;
    atomic_init(&tb->state, 2u << 1); /* middle = 2, clean */
}

void ech_listener_tb_publish(ech_listener_tb *tb,
                             const ech_listener *listener) {
    const uint32_t back = tb->back;
    tb->slots[back] = *listener;
    const uint32_t previous = atomic_exchange_explicit(
        &tb->state, (back << 1) | 1u, memory_order_acq_rel);
    tb->back = previous >> 1;
}

void ech_listener_tb_read(ech_listener_tb *tb, ech_listener *out) {
    uint32_t state = atomic_load_explicit(&tb->state, memory_order_acquire);
    if (state & 1u) {
        const uint32_t previous = atomic_exchange_explicit(
            &tb->state, tb->front << 1, memory_order_acq_rel);
        tb->front = previous >> 1;
    }
    *out = tb->slots[tb->front];
}

/* ------------------------------------------------------------------------- */
/* Listener normalization and basis                                          */
/* ------------------------------------------------------------------------- */

void ech_listener_default(ech_listener *listener) {
    listener->position.x = 0.0f;
    listener->position.y = 0.0f;
    listener->position.z = 0.0f;
    listener->forward.x = 0.0f;
    listener->forward.y = 0.0f;
    listener->forward.z = -1.0f;
    listener->up.x = 0.0f;
    listener->up.y = 1.0f;
    listener->up.z = 0.0f;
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

    ech_vec3 right;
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
    ech_vec3 right;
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
/* Configuration and backend selection                                       */
/* ------------------------------------------------------------------------- */

ech_config ech_config_default(void) {
    ech_config config;
    config.backend = ECH_BACKEND_AUTO;
    config.app_name = "echeia";
    config.device = NULL;
    config.sample_rate = 48000;
    config.buffer_frames = 256;
    config.max_voices = 64;
    return config;
}

ech_play_desc ech_play_desc_default(void) {
    ech_play_desc desc;
    desc.pcm = NULL;
    desc.position.x = 0.0f;
    desc.position.y = 0.0f;
    desc.position.z = 0.0f;
    desc.gain = 1.0f;
    desc.pitch = 1.0f;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;
    desc.spatial = 1;
    desc.priority = 128;
    return desc;
}

static int backend_enum_valid(ech_backend backend) {
    return backend == ECH_BACKEND_NONE || backend == ECH_BACKEND_AUTO ||
           backend == ECH_BACKEND_PIPEWIRE || backend == ECH_BACKEND_ALSA ||
           backend == ECH_BACKEND_WASAPI || backend == ECH_BACKEND_COREAUDIO ||
           backend == ECH_BACKEND_OFFLINE;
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
    return 1;
}

static int backend_compiled(ech_backend backend) {
    switch (backend) {
    case ECH_BACKEND_NONE:
    case ECH_BACKEND_AUTO:
    case ECH_BACKEND_OFFLINE:
        return 1;
    case ECH_BACKEND_PIPEWIRE:
#if defined(ECHEIA_HAS_PIPEWIRE) && defined(__linux__)
        return 1;
#else
        return 0;
#endif
    case ECH_BACKEND_ALSA:
#if defined(ECHEIA_HAS_ALSA) && defined(__linux__)
        return 1;
#else
        return 0;
#endif
    case ECH_BACKEND_WASAPI:
#if defined(ECHEIA_HAS_WASAPI) && defined(_WIN32)
        return 1;
#else
        return 0;
#endif
    case ECH_BACKEND_COREAUDIO:
#if defined(ECHEIA_HAS_COREAUDIO) && defined(__APPLE__)
        return 1;
#else
        return 0;
#endif
    default:
        return 0;
    }
}

static const ech_backend_ops *backend_ops_for(ech_backend backend) {
    switch (backend) {
    case ECH_BACKEND_OFFLINE:
        return &ech_offline_ops;
    case ECH_BACKEND_PIPEWIRE:
#ifdef ECHEIA_HAS_PIPEWIRE
        return &ech_pipewire_ops;
#else
        return NULL;
#endif
    case ECH_BACKEND_ALSA:
#ifdef ECHEIA_HAS_ALSA
        return &ech_alsa_ops;
#else
        return NULL;
#endif
    case ECH_BACKEND_WASAPI:
#ifdef ECHEIA_HAS_WASAPI
        return &ech_wasapi_ops;
#else
        return NULL;
#endif
    case ECH_BACKEND_COREAUDIO:
#ifdef ECHEIA_HAS_COREAUDIO
        return &ech_coreaudio_ops;
#else
        return NULL;
#endif
    default:
        return NULL;
    }
}

typedef struct ech_auto_candidate {
    ech_backend backend;
    const ech_backend_ops *ops;
} ech_auto_candidate;

static size_t auto_candidates(ech_auto_candidate *out, size_t capacity) {
    size_t count = 0;
    (void)out;
    (void)capacity;
#if defined(__linux__)
#ifdef ECHEIA_HAS_PIPEWIRE
    if (count < capacity) {
        out[count].backend = ECH_BACKEND_PIPEWIRE;
        out[count].ops = &ech_pipewire_ops;
        ++count;
    }
#endif
#ifdef ECHEIA_HAS_ALSA
    if (count < capacity) {
        out[count].backend = ECH_BACKEND_ALSA;
        out[count].ops = &ech_alsa_ops;
        ++count;
    }
#endif
#elif defined(_WIN32)
#ifdef ECHEIA_HAS_WASAPI
    if (count < capacity) {
        out[count].backend = ECH_BACKEND_WASAPI;
        out[count].ops = &ech_wasapi_ops;
        ++count;
    }
#endif
#elif defined(__APPLE__)
#ifdef ECHEIA_HAS_COREAUDIO
    if (count < capacity) {
        out[count].backend = ECH_BACKEND_COREAUDIO;
        out[count].ops = &ech_coreaudio_ops;
        ++count;
    }
#endif
#endif
    return count;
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

static void copy_text(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    const size_t n = strlen(src);
    const size_t copy = n < cap - 1u ? n : cap - 1u;
    memcpy(dst, src, copy);
    dst[copy] = '\0';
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

void ech_record_unavailable(ech *engine, const char *reason) {
    if (!engine) return;
    engine->caps.backend = ECH_BACKEND_NONE;
    engine->caps.backend_name = "none";
    engine->caps.sample_rate = engine->config.sample_rate;
    engine->caps.buffer_frames = engine->config.buffer_frames;
    engine->caps.max_voices = engine->config.max_voices;
    engine->resolved_backend = ECH_BACKEND_NONE;
    engine->ops = NULL;
    engine->backend = NULL;
    copy_text(engine->reason, sizeof(engine->reason),
              reason ? reason : "audio backend unavailable");
    engine->caps.unavailable_reason = engine->reason;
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
    if (atomic_exchange_explicit(&engine->renderer_initialized, 0,
                                 memory_order_acq_rel) != 0 &&
        engine->renderer.shutdown) {
        engine->renderer.shutdown(engine->renderer.state);
    }
    memset(&engine->renderer_info, 0, sizeof(engine->renderer_info));
}

int ech_try_start_backend(ech *engine, ech_backend backend,
                          const ech_backend_ops *ops, char *err,
                          size_t err_cap) {
    if (!engine || !ops || !ops->prepare || !ops->activate || !ops->stop ||
        !ops->dispose || !engine->renderer.init ||
        !engine->renderer.process || !engine->renderer.shutdown) {
        return -1;
    }
    if (err && err_cap) err[0] = '\0';
    const ech_capabilities saved_caps = engine->caps;
    const ech_backend_ops *saved_ops = engine->ops;
    void *saved_backend = engine->backend;
    const ech_backend saved_resolved = engine->resolved_backend;

    engine->ops = ops;
    engine->backend = NULL;
    engine->resolved_backend = backend;
    engine->caps.backend = backend;
    engine->caps.backend_name = ops->name;
    engine->caps.unavailable_reason = NULL;

    int rc = ops->prepare(engine, err, err_cap);
    if (rc != 0) {
        engine->caps = saved_caps;
        engine->ops = saved_ops;
        engine->backend = saved_backend;
        engine->resolved_backend = saved_resolved;
        return rc;
    }

    ech_renderer_init rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.abi_version = ECH_RENDERER_ABI_VERSION;
    rcfg.sample_rate = engine->caps.sample_rate;
    rcfg.buffer_frames = engine->caps.buffer_frames;
    rcfg.channels = 2;
    rcfg.format = ECH_RENDER_FORMAT_F32_INTERLEAVED;
    rcfg.max_voices = engine->config.max_voices;
    ech_renderer_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    char rerr[ECH_REASON_CAPACITY];
    rerr[0] = '\0';
    rc = engine->renderer.init(engine->renderer.state, &rcfg, &rinfo, rerr,
                               sizeof(rerr));
    if (rc != 0) {
        if (err && err_cap) {
            copy_text(err, err_cap,
                      rerr[0] ? rerr : "renderer initialization failed");
        }
        ops->dispose(engine);
        engine->caps = saved_caps;
        engine->ops = saved_ops;
        engine->backend = saved_backend;
        engine->resolved_backend = saved_resolved;
        return -2;
    }
    engine->renderer_info = rinfo;
    engine->frame_index = 0;
    atomic_store_explicit(&engine->renderer_failed, 0, memory_order_release);
    atomic_store_explicit(&engine->renderer_initialized, 1,
                          memory_order_release);

    rc = ops->activate(engine, err, err_cap);
    if (rc != 0) {
        /* Stop/join first, then release renderer state, then backend state. */
        ops->stop(engine);
        renderer_shutdown(engine);
        ops->dispose(engine);
        engine->caps = saved_caps;
        engine->ops = saved_ops;
        engine->backend = saved_backend;
        engine->resolved_backend = saved_resolved;
        return rc;
    }

    engine->caps.backend = backend;
    engine->caps.backend_name = ops->name;
    engine->caps.unavailable_reason = NULL;
    engine->resolved_backend = backend;
    return 0;
}

static int renderer_descriptor_valid(const ech_renderer *renderer) {
    if (!renderer) return 0;
    if (renderer->abi_version != ECH_RENDERER_ABI_VERSION) return 0;
    return renderer->init && renderer->process && renderer->shutdown;
}

ech *ech_create_with_renderer(const ech_config *config,
                              const ech_renderer *renderer) {
    ech_config cfg = config ? *config : ech_config_default();
    if (!config_valid(&cfg)) return NULL;
    if (renderer && !renderer_descriptor_valid(renderer)) return NULL;
    if (cfg.backend != ECH_BACKEND_AUTO && cfg.backend != ECH_BACKEND_NONE &&
        cfg.backend != ECH_BACKEND_OFFLINE &&
        !backend_compiled(cfg.backend)) {
        return NULL;
    }

    ech *engine = (ech *)ech_alloc_aligned(sizeof(ech), 64);
    if (!engine) return NULL;
    memset(engine, 0, sizeof(*engine));
    engine->config = cfg;
    if (!engine->config.app_name) engine->config.app_name = "echeia";
    engine->voice_count = cfg.max_voices;

    engine->caps.backend = ECH_BACKEND_NONE;
    engine->caps.backend_name = "none";
    engine->caps.unavailable_reason = NULL;
    engine->caps.sample_rate = cfg.sample_rate;
    engine->caps.buffer_frames = cfg.buffer_frames;
    engine->caps.max_voices = cfg.max_voices;

    ech_event_ring_init(&engine->ring);
    ech_listener default_listener;
    ech_listener_default(&default_listener);
    engine->last_listener = default_listener;
    ech_listener_tb_init(&engine->listener_tb, &default_listener);
    atomic_init(&engine->master_gain, 1.0f);
    atomic_init(&engine->error_publishing, 0);
    atomic_init(&engine->error_published, 0);
    atomic_init(&engine->dropped_voices_internal, 0);
    atomic_init(&engine->renderer_initialized, 0);
    atomic_init(&engine->renderer_failed, 0);
    atomic_init(&engine->renderer_error_publishing, 0);
    atomic_init(&engine->renderer_error_published, 0);
    engine->next_voice_id = 0;
    engine->event_sequence = 0;
    engine->start_order = 0;
    engine->resolved_backend = ECH_BACKEND_NONE;

    if (renderer) {
        engine->renderer = *renderer;
        if (!engine->renderer.name) engine->renderer.name = "custom";
    } else {
        engine->renderer.abi_version = ECH_RENDERER_ABI_VERSION;
        engine->renderer.name = "default";
        engine->renderer.state = engine;
        engine->renderer.init = ech_default_renderer_init;
        engine->renderer.process = ech_default_renderer_process;
        engine->renderer.shutdown = ech_default_renderer_shutdown;
    }

    if (cfg.backend == ECH_BACKEND_NONE) {
        ech_record_unavailable(
            engine, "none: audio backend disabled by configuration");
        return engine;
    }

    if (cfg.backend == ECH_BACKEND_AUTO) {
        ech_auto_candidate candidates[4];
        const size_t count = auto_candidates(candidates, 4);
        if (count == 0) {
            ech_record_unavailable(engine, "auto: no audio backend available");
            ech_backend_report_error(engine, engine->reason);
            return engine;
        }
        char failures[ECH_REASON_CAPACITY];
        size_t failure_len = 0;
        failures[0] = '\0';
        int any_failure = 0;
        for (size_t i = 0; i < count; ++i) {
            char err[ECH_REASON_CAPACITY];
            err[0] = '\0';
            const int rc = ech_try_start_backend(
                engine, candidates[i].backend, candidates[i].ops, err,
                sizeof(err));
            if (rc == 0) {
                engine->reason[0] = '\0';
                engine->caps.unavailable_reason = NULL;
                return engine;
            }
            if (rc == -2) {
                /* Renderer failure is global, not a backend fallback case. */
                ech_free_aligned(engine->voices);
                ech_free_aligned(engine);
                return NULL;
            }
            const char *message = err[0] ? err : "initialization failed";
            if (failure_len > 0) {
                append_reason_text(failures, sizeof(failures), &failure_len,
                                   "; ");
            }
            append_reason_text(failures, sizeof(failures), &failure_len,
                               candidates[i].ops->name);
            append_reason_text(failures, sizeof(failures), &failure_len, ": ");
            append_reason_text(failures, sizeof(failures), &failure_len,
                               message);
            any_failure = 1;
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
        ech_record_unavailable(engine, reason);
        ech_backend_report_error(engine, engine->reason);
        return engine;
    }

    const ech_backend_ops *ops = backend_ops_for(cfg.backend);
    if (!ops) {
        /* Explicit uncompiled backend should have been rejected above. */
        ech_free_aligned(engine);
        return NULL;
    }
    char err[ECH_REASON_CAPACITY];
    err[0] = '\0';
    const int rc =
        ech_try_start_backend(engine, cfg.backend, ops, err, sizeof(err));
    if (rc == -2) {
        ech_free_aligned(engine->voices);
        ech_free_aligned(engine);
        return NULL;
    }
    if (rc != 0) {
        ech_record_unavailable(
            engine, err[0] ? err : "backend initialization failed");
        ech_backend_report_error(engine, engine->reason);
        return engine;
    }
    engine->reason[0] = '\0';
    engine->caps.unavailable_reason = NULL;
    return engine;
}

ech *ech_create(const ech_config *config) {
    return ech_create_with_renderer(config, NULL);
}

void ech_destroy(ech *engine) {
    if (!engine) return;
    if (engine->ops) {
        if (engine->ops->stop) engine->ops->stop(engine);
        renderer_shutdown(engine);
        if (engine->ops->dispose) engine->ops->dispose(engine);
    } else {
        renderer_shutdown(engine);
    }
    engine->ops = NULL;
    engine->backend = NULL;
    if (engine->voices) {
        ech_free_aligned(engine->voices);
        engine->voices = NULL;
    }
    ech_free_aligned(engine);
}

const ech_capabilities *ech_capabilities_get(const ech *engine) {
    return engine ? &engine->caps : NULL;
}

/* ------------------------------------------------------------------------- */
/* Listener / master gain / command API                                      */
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
    gain = ech_sanitize_master_gain(gain);
    atomic_store_explicit(&engine->master_gain, gain, memory_order_relaxed);
}

float ech_master_gain(const ech *engine) {
    if (!engine) return 1.0f;
    return atomic_load_explicit(&engine->master_gain, memory_order_relaxed);
}

static float sanitize_position_component(float value) {
    return isfinite(value) ? value : 0.0f;
}

static int engine_renderer_failed(const ech *engine) {
    return engine &&
           atomic_load_explicit(&engine->renderer_failed,
                                memory_order_acquire) != 0;
}

static int engine_pcm_capable(const ech *engine) {
    return engine &&
           atomic_load_explicit(&engine->renderer_initialized,
                                memory_order_acquire) != 0 &&
           !engine_renderer_failed(engine) &&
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

ech_voice ech_play(ech *engine, const ech_play_desc *desc,
                   uint64_t timestamp_ns) {
    if (!engine || !desc || !desc->pcm) return 0;
    if (atomic_load_explicit(&engine->error_published, memory_order_acquire) ||
        engine_renderer_failed(engine)) {
        return 0;
    }
    if (engine->caps.backend == ECH_BACKEND_NONE || !engine->ops) return 0;
    if (!engine_pcm_capable(engine)) return 0;

    const ech_pcm *src = desc->pcm;
    if (!src->samples || src->frame_count == 0) return 0;
    if (src->sample_rate < ECH_MIN_SAMPLE_RATE ||
        src->sample_rate > ECH_MAX_SAMPLE_RATE) {
        return 0;
    }
    if (src->channels != 1 && src->channels != 2) return 0;
    if (!isfinite(desc->gain) || !isfinite(desc->pitch) ||
        !(desc->pitch > 0.0f)) {
        return 0;
    }

    ech_render_play_event play;
    memset(&play, 0, sizeof(play));
    play.pcm = *src;
    play.pcm.looped = src->looped ? 1u : 0u;
    play.pcm.loop_start = 0;
    play.pcm.loop_end = 0;
    if (play.pcm.looped) {
        uint32_t start = src->loop_start;
        uint32_t end = src->loop_end == 0 ? src->frame_count : src->loop_end;
        if (start > src->frame_count) start = src->frame_count;
        if (end > src->frame_count) end = src->frame_count;
        if (end > start && (end - start) >= 2u) {
            play.pcm.loop_start = start;
            play.pcm.loop_end = end;
            play.pcm.looped = 1;
        } else {
            play.pcm.looped = 0;
        }
    }

    play.position.x = sanitize_position_component(desc->position.x);
    play.position.y = sanitize_position_component(desc->position.y);
    play.position.z = sanitize_position_component(desc->position.z);
    play.gain = ech_clampf(desc->gain < 0.0f ? 0.0f : desc->gain,
                           0.0f, ECH_MAX_GAIN);
    play.pitch = ech_clampf(desc->pitch, ECH_MIN_PITCH, ECH_MAX_PITCH);

    float min_d = desc->min_distance;
    if (!isfinite(min_d) || min_d <= 0.0f) min_d = 1.0f;
    float max_d = desc->max_distance;
    if (!isfinite(max_d) || max_d <= min_d) max_d = 64.0f;
    if (max_d <= min_d) max_d = min_d * 2.0f;
    if (!isfinite(max_d)) {
        min_d = 1.0f;
        max_d = 64.0f;
    }
    play.min_distance = min_d;
    play.max_distance = max_d;
    play.spatial = desc->spatial ? 1u : 0u;
    play.priority = desc->priority;

    uint64_t candidate = engine->next_voice_id + 1ull;
    if (candidate == 0) candidate = 1ull;
    play.voice = candidate;

    if (!push_core_event(engine, ECH_RENDER_EVENT_PLAY, &play,
                         (uint32_t)sizeof(play), timestamp_ns)) {
        return 0;
    }
    engine->next_voice_id = candidate;
    return candidate;
}

int ech_stop(ech *engine, ech_voice voice) {
    if (!engine || voice == 0) return ECH_ERR_INVALID;
    if (engine->caps.backend == ECH_BACKEND_NONE) return ECH_OK;
    if (!engine_pcm_capable(engine)) return ECH_ERR_UNSUPPORTED;
    ech_render_voice_event event = { .voice = voice };
    return push_core_event(engine, ECH_RENDER_EVENT_STOP, &event,
                           (uint32_t)sizeof(event), 0)
               ? ECH_OK
               : ECH_ERR_FULL;
}

int ech_stop_all(ech *engine) {
    if (!engine) return ECH_ERR_INVALID;
    if (engine->caps.backend == ECH_BACKEND_NONE) return ECH_OK;
    if (!engine_pcm_capable(engine)) return ECH_ERR_UNSUPPORTED;
    return push_core_event(engine, ECH_RENDER_EVENT_STOP_ALL, NULL, 0, 0)
               ? ECH_OK
               : ECH_ERR_FULL;
}

int ech_update_voice(ech *engine, ech_voice voice,
                     const ech_voice_update *update) {
    if (!engine || voice == 0 || !update) return ECH_ERR_INVALID;
    uint32_t flags = update->flags &
        (uint32_t)(ECH_UPDATE_POSITION | ECH_UPDATE_GAIN | ECH_UPDATE_PITCH);
    ech_voice_update sanitized;
    memset(&sanitized, 0, sizeof(sanitized));

    if (flags & ECH_UPDATE_POSITION) {
        sanitized.position.x = sanitize_position_component(update->position.x);
        sanitized.position.y = sanitize_position_component(update->position.y);
        sanitized.position.z = sanitize_position_component(update->position.z);
    }
    if (flags & ECH_UPDATE_GAIN) {
        if (isfinite(update->gain)) {
            sanitized.gain = ech_clampf(update->gain, 0.0f, ECH_MAX_GAIN);
        } else {
            flags &= ~(uint32_t)ECH_UPDATE_GAIN;
        }
    }
    if (flags & ECH_UPDATE_PITCH) {
        if (isfinite(update->pitch) && update->pitch > 0.0f) {
            sanitized.pitch = ech_clampf(update->pitch, ECH_MIN_PITCH,
                                         ECH_MAX_PITCH);
        } else {
            flags &= ~(uint32_t)ECH_UPDATE_PITCH;
        }
    }
    sanitized.flags = flags;
    if (flags == 0) return ECH_OK;
    if (engine->caps.backend == ECH_BACKEND_NONE) return ECH_OK;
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

int ech_post_render_event(ech *engine, uint32_t type, const void *payload,
                          uint32_t payload_size, uint64_t timestamp_ns) {
    if (!engine || type < ECH_RENDER_EVENT_USER_MIN ||
        payload_size > ECH_RENDER_EVENT_PAYLOAD_MAX ||
        (payload_size > 0 && !payload)) {
        return ECH_ERR_INVALID;
    }
    if (engine->caps.backend == ECH_BACKEND_NONE ||
        atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0 ||
        engine_renderer_failed(engine)) {
        return ECH_ERR_UNSUPPORTED;
    }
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
    if (!engine) return 0;
    return atomic_load_explicit(&engine->dropped_voices_internal,
                                memory_order_relaxed);
}

/* ------------------------------------------------------------------------- */
/* Voice table and command processing                                        */
/* ------------------------------------------------------------------------- */

ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority) {
    if (!voices || max_voices == 0) return NULL;
    for (uint32_t i = 0; i < max_voices; ++i) {
        if (voices[i].state == ECH_VOICE_FREE) return &voices[i];
    }

    uint32_t best_index = 0;
    uint32_t best_priority = 0;
    uint64_t best_order = 0;
    int have_best = 0;
    for (uint32_t i = 0; i < max_voices; ++i) {
        if (voices[i].state == ECH_VOICE_FREE) continue;
        const uint32_t p = voices[i].priority;
        const uint64_t order = voices[i].start_order;
        if (!have_best || p < best_priority ||
            (p == best_priority && order < best_order)) {
            best_index = i;
            best_priority = p;
            best_order = order;
            have_best = 1;
        }
    }
    if (!have_best) return NULL;
    if (priority < best_priority) return NULL;
    return &voices[best_index];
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
        } else if (v > -FLT_MIN && v < FLT_MIN) {
            v = 0.0f;
        }
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        out[i] = v;
    }
}

int ech_transport_render(ech *engine, float *out, uint32_t frames,
                         uint64_t anchor_ns) {
    if (!engine) return -1;
    if (atomic_load_explicit(&engine->renderer_initialized,
                             memory_order_acquire) == 0) {
        if (out && frames > 0) {
            memset(out, 0, (size_t)frames * 2u * sizeof(float));
        }
        return -1;
    }
    if (frames > 0 && !out) return -1;

    uint32_t event_count = 0;
    while (event_count < ECH_CMD_DRAIN_BUDGET &&
           ech_event_ring_pop(&engine->ring,
                              &engine->drain_events[event_count])) {
        ++event_count;
    }

    if (atomic_load_explicit(&engine->renderer_failed, memory_order_acquire)) {
        if (out && frames > 0) {
            memset(out, 0, (size_t)frames * 2u * sizeof(float));
        }
        return -1;
    }

    ech_listener listener;
    ech_listener_tb_read(&engine->listener_tb, &listener);
    const float master_gain = ech_sanitize_master_gain(
        atomic_load_explicit(&engine->master_gain, memory_order_relaxed));
    const uint32_t rate = engine->caps.sample_rate;

    if (frames == 0) {
        ech_render_block block;
        memset(&block, 0, sizeof(block));
        block.out = NULL;
        block.frames = 0;
        block.frame_index = engine->frame_index;
        block.anchor_ns = anchor_ns;
        block.master_gain = master_gain;
        block.events = engine->drain_events;
        block.event_count = event_count;
        block.listener = listener;
        const int rc =
            engine->renderer.process(engine->renderer.state, &block);
        if (rc != 0) {
            ech_renderer_report_error(engine, "renderer: process failed");
            atomic_store_explicit(&engine->renderer_failed, 1,
                                  memory_order_release);
            return -1;
        }
        return 0;
    }

    uint32_t offset = 0;
    uint32_t first = 1;
    const uint32_t max_block = engine->renderer_info.max_block_frames;
    while (offset < frames) {
        uint32_t chunk = frames - offset;
        if (max_block > 0 && chunk > max_block) chunk = max_block;

        ech_render_block block;
        memset(&block, 0, sizeof(block));
        block.out = out + (size_t)offset * 2u;
        block.frames = chunk;
        block.frame_index = engine->frame_index;
        block.anchor_ns =
            anchor_ns + ech_frame_offset_ns(offset, rate);
        block.master_gain = master_gain;
        block.events = first ? engine->drain_events : NULL;
        block.event_count = first ? event_count : 0;
        block.listener = listener;

        const int rc =
            engine->renderer.process(engine->renderer.state, &block);
        if (rc != 0) {
            ech_renderer_report_error(engine, "renderer: process failed");
            atomic_store_explicit(&engine->renderer_failed, 1,
                                  memory_order_release);
            memset(out, 0, (size_t)frames * 2u * sizeof(float));
            return -1;
        }
        ech_output_guard(block.out, chunk);
        engine->frame_index += chunk;
        offset += chunk;
        first = 0;
    }
    return 0;
}

void ech_core_render(ech *engine, float *out, uint32_t frames,
                     uint64_t anchor_ns) {
    if (!engine) return;
    (void)ech_transport_render(engine, out, frames, anchor_ns);
}
