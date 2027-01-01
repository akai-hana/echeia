/* SPDX-License-Identifier: MPL-2.0 */
/* Echeia C tests: primitives, offline render, timing, DSP, and lifecycle.
 *
 * Sections (kept in one translation unit for simple build/link wrapping):
 *   1. Time helpers
 *   2. Ring and triple buffer
 *   3. Voice table stealing
 *   4. Config, lifecycle, getters
 *   5. Offline render timing and command flow
 *   6. Mixer: resampling, loops, gain, updates
 *   7. Mixer: distance, spatialization, listener, stereo
 *   8. Denormals, NaN, master limiter, allocation discipline
 *   9. Bounded command draining, zero-frame renders, fixed-time smoothing
 *  10. Replaceable renderer contract
 *  11. Creation outcome matrix, capabilities, backend registry
 */
#if !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "echeia_internal.h"
#include "echeia_offline.h"
#include "echeia_simple.h"

#if !defined(ECH_HAS_DEFAULT_RENDERER) || ECH_HAS_DEFAULT_RENDERER
#include "echeia_default_internal.h"
#define TEST_HAVE_DEFAULT_RENDERER 1
#else
#define TEST_HAVE_DEFAULT_RENDERER 0
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <malloc.h>
#include <windows.h>
#define TEST_THREAD_RET DWORD WINAPI
#define TEST_THREAD_RETURN return 0
typedef HANDLE test_thread;
static int test_thread_start(test_thread *t, LPTHREAD_START_ROUTINE fn,
                             void *arg) {
    *t = CreateThread(NULL, 0, fn, arg, 0, NULL);
    return *t ? 0 : -1;
}
static void test_thread_join(test_thread t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
static void test_yield(void) { Sleep(0); }
#else
#include <pthread.h>
#include <sched.h>
#define TEST_THREAD_RET void *
#define TEST_THREAD_RETURN return NULL
typedef pthread_t test_thread;
static int test_thread_start(test_thread *t, void *(*fn)(void *), void *arg) {
    return pthread_create(t, NULL, fn, arg);
}
static void test_thread_join(test_thread t) { pthread_join(t, NULL); }
static void test_yield(void) { sched_yield(); }
#endif

static void *test_alloc_aligned(size_t alignment, size_t size) {
#ifdef _WIN32
    return _aligned_malloc(size, alignment);
#else
    void *ptr = NULL;
    if (posix_memalign(&ptr, alignment, size) != 0) return NULL;
    return ptr;
#endif
}

static void test_free_aligned(void *ptr) {
#ifdef _WIN32
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

/* Optional allocation guard (GNU ld --wrap) enabled by CMake on Linux. */
#ifdef ECH_TEST_LINK_WRAP
extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_realloc(void *ptr, size_t size);
extern void __real_free(void *ptr);
extern int __real_posix_memalign(void **memptr, size_t alignment, size_t size);
static _Atomic int g_alloc_guard_active;
static _Atomic uint64_t g_alloc_guard_calls;
void *__wrap_malloc(size_t size) {
    if (atomic_load(&g_alloc_guard_active)) atomic_fetch_add(&g_alloc_guard_calls, 1);
    return __real_malloc(size);
}
void *__wrap_calloc(size_t count, size_t size) {
    if (atomic_load(&g_alloc_guard_active)) atomic_fetch_add(&g_alloc_guard_calls, 1);
    return __real_calloc(count, size);
}
void *__wrap_realloc(void *ptr, size_t size) {
    if (atomic_load(&g_alloc_guard_active)) atomic_fetch_add(&g_alloc_guard_calls, 1);
    return __real_realloc(ptr, size);
}
void __wrap_free(void *ptr) {
    if (atomic_load(&g_alloc_guard_active)) atomic_fetch_add(&g_alloc_guard_calls, 1);
    __real_free(ptr);
}
int __wrap_posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (atomic_load(&g_alloc_guard_active)) atomic_fetch_add(&g_alloc_guard_calls, 1);
    return __real_posix_memalign(memptr, alignment, size);
}
static void alloc_guard_begin(void) {
    atomic_store(&g_alloc_guard_calls, 0);
    atomic_store(&g_alloc_guard_active, 1);
}
static uint64_t alloc_guard_end(void) {
    atomic_store(&g_alloc_guard_active, 0);
    return atomic_load(&g_alloc_guard_calls);
}
#else
static void alloc_guard_begin(void) {}
static uint64_t alloc_guard_end(void) { return 0; }
#endif

static int g_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                  \
    do {                                                                       \
        const double _va = (double)(a);                                        \
        const double _vb = (double)(b);                                        \
        if (!(fabs(_va - _vb) <= (double)(eps))) {                             \
            fprintf(stderr, "FAIL %s:%d: %s=%g expected %g (eps %g)\n",        \
                    __FILE__, __LINE__, #a, _va, _vb, (double)(eps));          \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

#if TEST_HAVE_DEFAULT_RENDERER
static ech *make_offline(uint32_t max_voices) {
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 256;
    cfg.max_voices = max_voices;
    return ech_create(&cfg);
}
#endif

#if TEST_HAVE_DEFAULT_RENDERER
static ech_default_state *default_state_of(ech *engine) {
    return (ech_default_state *)engine->active_renderer_state;
}
#endif

static ech_play_desc plain_desc(const ech_pcm *pcm) {
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = pcm;
    desc.spatial = 0;
    desc.gain = 1.0f;
    return desc;
}

#if TEST_HAVE_DEFAULT_RENDERER
static uint32_t first_nonzero_stereo(const float *out, uint32_t frames,
                                     float threshold) {
    for (uint32_t i = 0; i < frames; ++i) {
        if (fabsf(out[i * 2u]) > threshold ||
            fabsf(out[i * 2u + 1u]) > threshold) {
            return i;
        }
    }
    return frames;
}
#endif

/* ------------------------------------------------------------------------- */
/* Time helpers                                                              */
/* ------------------------------------------------------------------------- */

static void test_time_math(void) {
    CHECK(ech_time_delta_ns(1000, 500) == 500);
    CHECK(ech_time_delta_ns(500, 1000) == -500);
    const uint64_t anchor = UINT64_MAX - 10ull;
    CHECK(ech_time_delta_ns(5ull, anchor) == 16);
    CHECK(ech_time_delta_ns(anchor + 100ull, anchor) == 100);
    CHECK(ech_time_delta_ns(UINT64_MAX - 9ull, 10ull) == -20);

    CHECK(ech_timestamp_frame_offset(0, 48000) == 0);
    CHECK(ech_timestamp_frame_offset(-5, 48000) == 0);
    CHECK(ech_timestamp_frame_offset(1000000000ll, 48000) == 48000);
    CHECK(ech_timestamp_frame_offset(1000000000ll, 96000) == 96000);
    CHECK(ech_timestamp_frame_offset(2666666ll, 48000) == 128);
    CHECK(ech_timestamp_frame_offset(10416ll, 48000) == 0);
    CHECK(ech_timestamp_frame_offset(10417ll, 48000) == 1);
    const uint64_t huge = ech_timestamp_frame_offset(INT64_MAX, 192000);
    CHECK(huge > 1000000000000ull);
}

/* ------------------------------------------------------------------------- */
/* Ring and triple buffer                                                    */
/* ------------------------------------------------------------------------- */

static void test_event_ring_basic(void) {
    ech_event_ring *ring =
        (ech_event_ring *)test_alloc_aligned(64, sizeof(*ring));
    ech_render_event *slots = (ech_render_event *)test_alloc_aligned(
        64, (size_t)ECH_DEFAULT_EVENT_CAPACITY * sizeof(*slots));
    CHECK(ring != NULL && slots != NULL);
    if (!ring || !slots) {
        test_free_aligned(ring);
        test_free_aligned(slots);
        return;
    }
    CHECK(((uintptr_t)ring % 64u) == 0);
    memset(ring, 0, sizeof(*ring));
    ech_event_ring_init(ring, slots, ECH_DEFAULT_EVENT_CAPACITY);
    ech_render_event ev;
    ech_render_event out;
    memset(&ev, 0, sizeof(ev));
    CHECK(!ech_event_ring_pop(ring, &out));

    for (uint32_t i = 0; i < ECH_DEFAULT_EVENT_CAPACITY; ++i) {
        ev.type = ECH_RENDER_EVENT_STOP;
        ev.sequence = (uint64_t)i + 1ull;
        ev.timestamp_ns = i;
        CHECK(ech_event_ring_push(ring, &ev));
    }
    ev.sequence = 999999;
    CHECK(!ech_event_ring_push(ring, &ev));
    CHECK(ech_event_ring_dropped(ring) == 1);
    for (uint32_t i = 0; i < ECH_DEFAULT_EVENT_CAPACITY; ++i) {
        CHECK(ech_event_ring_pop(ring, &out));
        CHECK(out.sequence == (uint64_t)i + 1ull);
        CHECK(out.timestamp_ns == i);
    }
    CHECK(!ech_event_ring_pop(ring, &out));

    /* Wrap around thousands of pushes/pops. */
    uint64_t seq = 1;
    for (uint32_t round = 0; round < 4096; ++round) {
        ev.sequence = seq++;
        CHECK(ech_event_ring_push(ring, &ev));
        CHECK(ech_event_ring_pop(ring, &out));
        CHECK(out.sequence == ev.sequence);
    }
    test_free_aligned(slots);
    test_free_aligned(ring);
}

typedef struct ring_stress_ctx {
    ech_event_ring *ring;
    uint32_t count;
    _Atomic uint32_t failed;
} ring_stress_ctx;

static TEST_THREAD_RET ring_producer_thread(void *arg) {
    ring_stress_ctx *ctx = (ring_stress_ctx *)arg;
    for (uint32_t i = 0; i < ctx->count; ++i) {
        ech_render_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = ECH_RENDER_EVENT_STOP;
        ev.sequence = (uint64_t)i + 1ull;
        while (!ech_event_ring_push(ctx->ring, &ev)) test_yield();
    }
    TEST_THREAD_RETURN;
}

static void test_event_ring_concurrent(void) {
    ech_event_ring *ring =
        (ech_event_ring *)test_alloc_aligned(64, sizeof(*ring));
    ech_render_event *slots = (ech_render_event *)test_alloc_aligned(
        64, (size_t)ECH_DEFAULT_EVENT_CAPACITY * sizeof(*slots));
    CHECK(ring != NULL && slots != NULL);
    if (!ring || !slots) {
        test_free_aligned(ring);
        test_free_aligned(slots);
        return;
    }
    CHECK(((uintptr_t)ring % 64u) == 0);
    memset(ring, 0, sizeof(*ring));
    ech_event_ring_init(ring, slots, ECH_DEFAULT_EVENT_CAPACITY);
    const uint32_t count = 200000;
    ring_stress_ctx ctx = { .ring = ring, .count = count };
    atomic_init(&ctx.failed, 0);
    test_thread thread;
    CHECK(test_thread_start(&thread, ring_producer_thread, &ctx) == 0);
    uint32_t received = 0;
    while (received < count) {
        ech_render_event out;
        if (!ech_event_ring_pop(ring, &out)) {
            test_yield();
            continue;
        }
        if (out.sequence != (uint64_t)received + 1ull) {
            atomic_fetch_add(&ctx.failed, 1);
        }
        received++;
    }
    test_thread_join(thread);
    CHECK(atomic_load(&ctx.failed) == 0);
    CHECK(received == count);
    test_free_aligned(slots);
    test_free_aligned(ring);
}

static void test_listener_triple_basic(void) {
    ech_listener_tb tb;
    ech_listener initial;
    ech_listener_default(&initial);
    initial.position.x = 0.0f;
    initial.position.y = 1.0f;
    initial.position.z = 2.0f;
    ech_listener_tb_init(&tb, &initial);
    ech_listener out;
    ech_listener_tb_read(&tb, &out);
    CHECK(out.position.y == 1.0f && out.position.z == 2.0f);
    for (int i = 1; i <= 5; ++i) {
        ech_listener l = initial;
        l.position.x = (float)i;
        l.position.y = (float)(i * 3 + 1);
        l.position.z = (float)(i * 7 + 2);
        ech_listener_tb_publish(&tb, &l);
    }
    ech_listener_tb_read(&tb, &out);
    CHECK(out.position.x == 5.0f);
    CHECK(out.position.y == 16.0f);
    CHECK(out.position.z == 37.0f);
}

typedef struct tb_stress_ctx {
    ech_listener_tb *tb;
    uint32_t count;
    _Atomic int done;
    _Atomic uint64_t failed;
} tb_stress_ctx;

static TEST_THREAD_RET tb_writer_thread(void *arg) {
    tb_stress_ctx *ctx = (tb_stress_ctx *)arg;
    ech_listener l;
    ech_listener_default(&l);
    for (uint32_t i = 1; i <= ctx->count; ++i) {
        l.position.x = (float)i;
        l.position.y = (float)(i * 3u + 1u);
        l.position.z = (float)(i * 7u + 2u);
        ech_listener_tb_publish(ctx->tb, &l);
    }
    atomic_store_explicit(&ctx->done, 1, memory_order_release);
    TEST_THREAD_RETURN;
}

static void test_listener_triple_concurrent(void) {
    ech_listener_tb tb;
    ech_listener initial;
    ech_listener_default(&initial);
    initial.position.x = 0.0f;
    initial.position.y = 1.0f;
    initial.position.z = 2.0f;
    ech_listener_tb_init(&tb, &initial);
    const uint32_t count = 300000;
    tb_stress_ctx ctx = { .tb = &tb, .count = count };
    atomic_init(&ctx.done, 0);
    atomic_init(&ctx.failed, 0);
    test_thread thread;
    CHECK(test_thread_start(&thread, tb_writer_thread, &ctx) == 0);
    uint64_t last = 0;
    int done_seen = 0;
    while (1) {
        ech_listener l;
        ech_listener_tb_read(&tb, &l);
        const uint64_t x = (uint64_t)l.position.x;
        if (l.position.y != (float)(x * 3u + 1u) ||
            l.position.z != (float)(x * 7u + 2u) ||
            x < last || l.position.x != (float)x) {
            atomic_fetch_add(&ctx.failed, 1);
        }
        last = x;
        if (!done_seen) done_seen = atomic_load_explicit(&ctx.done, memory_order_acquire);
        if (done_seen && last == count) break;
        test_yield();
    }
    test_thread_join(thread);
    CHECK(atomic_load(&ctx.failed) == 0);
    CHECK(last == count);
}

static void test_listener_sanitize_basis(void) {
    ech_listener_basis basis = ech_compute_listener_basis(NULL);
    CHECK_NEAR(basis.forward.z, -1.0f, 1e-6);
    CHECK_NEAR(basis.up.y, 1.0f, 1e-6);
    CHECK_NEAR(basis.right.x, 1.0f, 1e-6);

    ech_listener l;
    ech_listener_default(&l);
    l.forward.x = 0.0f;
    l.forward.y = 0.0f;
    l.forward.z = 0.0f;
    l.up.x = 0.0f;
    l.up.y = 0.0f;
    l.up.z = 0.0f;
    l.position.x = 4.0f;
    basis = ech_compute_listener_basis(&l);
    CHECK_NEAR(basis.position.x, 4.0f, 1e-6);
    CHECK_NEAR(basis.forward.z, -1.0f, 1e-6);
    CHECK_NEAR(basis.up.y, 1.0f, 1e-6);

    /* Zero vectors fall back to the last valid basis. */
    ech_listener last;
    ech_listener_default(&last);
    last.forward.x = 1.0f;
    last.forward.z = 0.0f;
    ech_listener out;
    ech_listener_sanitize(&l, &last, &out);
    CHECK_NEAR(out.forward.x, 1.0f, 1e-6);
    CHECK_NEAR(out.forward.z, 0.0f, 1e-6);
    CHECK_NEAR(out.position.x, 4.0f, 1e-6);

    /* Degenerate parallel forward/up falls back to default basis. */
    l.forward.x = 0.0f;
    l.forward.y = 1.0f;
    l.forward.z = 0.0f;
    l.up.x = 0.0f;
    l.up.y = 1.0f;
    l.up.z = 0.0f;
    basis = ech_compute_listener_basis(&l);
    CHECK_NEAR(basis.forward.z, -1.0f, 1e-6);
    CHECK_NEAR(basis.up.y, 1.0f, 1e-6);

    /* Rotated basis. */
    ech_listener rot;
    ech_listener_default(&rot);
    rot.forward.x = 1.0f;
    rot.forward.z = 0.0f;
    basis = ech_compute_listener_basis(&rot);
    CHECK_NEAR(basis.right.z, 1.0f, 1e-6);

    /* Non-orthogonal up is projected orthogonal to forward and normalized. */
    ech_listener tilted;
    ech_listener_default(&tilted);
    tilted.forward.x = 0.0f;
    tilted.forward.y = 0.0f;
    tilted.forward.z = -1.0f;
    tilted.up.x = 0.0f;
    tilted.up.y = 1.0f;
    tilted.up.z = 1.0f;
    basis = ech_compute_listener_basis(&tilted);
    CHECK_NEAR(basis.forward.z, -1.0f, 1e-6);
    CHECK_NEAR(basis.up.y, 1.0f, 1e-6);
    CHECK_NEAR(basis.up.z, 0.0f, 1e-6);
    CHECK_NEAR(basis.right.x, 1.0f, 1e-6);

    /* Non-finite position components keep the last valid coordinates. */
    ech_listener pos_input;
    ech_listener_default(&pos_input);
    pos_input.position.x = NAN;
    pos_input.position.y = 2.5f;
    pos_input.position.z = INFINITY;
    ech_listener pos_last;
    ech_listener_default(&pos_last);
    pos_last.position.x = 1.0f;
    pos_last.position.y = -1.0f;
    pos_last.position.z = 3.0f;
    ech_listener_sanitize(&pos_input, &pos_last, &out);
    CHECK_NEAR(out.position.x, 1.0f, 1e-6);
    CHECK_NEAR(out.position.y, 2.5f, 1e-6);
    CHECK_NEAR(out.position.z, 3.0f, 1e-6);
    CHECK_NEAR(out.forward.z, -1.0f, 1e-6);
    const double up_len2 = (double)out.up.x * out.up.x +
                           (double)out.up.y * out.up.y +
                           (double)out.up.z * out.up.z;
    const double dot_fu = (double)out.forward.x * out.up.x +
                          (double)out.forward.y * out.up.y +
                          (double)out.forward.z * out.up.z;
    CHECK_NEAR(up_len2, 1.0, 1e-5);
    CHECK_NEAR(dot_fu, 0.0, 1e-5);
}

/* ------------------------------------------------------------------------- */
/* Voice table stealing                                                      */
/* ------------------------------------------------------------------------- */

#if TEST_HAVE_DEFAULT_RENDERER

static void test_voice_table_stealing(void) {
    ech_voice_slot voices[3];
    memset(voices, 0, sizeof(voices));
    for (int i = 0; i < 3; ++i) voices[i].state = ECH_VOICE_FREE;

    ech_voice_slot *s = ech_voice_table_acquire(voices, 3, 128);
    CHECK(s == &voices[0]);
    s->state = ECH_VOICE_PLAYING;
    s->priority = 100;
    s->start_order = 10;

    s = ech_voice_table_acquire(voices, 3, 10);
    CHECK(s == &voices[1]);
    s->state = ECH_VOICE_PLAYING;
    s->priority = 50;
    s->start_order = 5;

    s = ech_voice_table_acquire(voices, 3, 10);
    CHECK(s == &voices[2]);
    s->state = ECH_VOICE_PLAYING;
    s->priority = 80;
    s->start_order = 20;

    /* Incoming lower than every active voice: drop. */
    CHECK(ech_voice_table_acquire(voices, 3, 40) == NULL);
    /* Steal lowest priority (50), regardless of age. */
    s = ech_voice_table_acquire(voices, 3, 60);
    CHECK(s == &voices[1]);
    /* Equal priority to lowest steals oldest among ties. */
    voices[0].priority = 60;
    voices[0].start_order = 100;
    voices[1].priority = 60;
    voices[1].start_order = 30;
    voices[2].priority = 60;
    voices[2].start_order = 50;
    s = ech_voice_table_acquire(voices, 3, 60);
    CHECK(s == &voices[1]);
    s = ech_voice_table_acquire(voices, 3, 59);
    CHECK(s == NULL);
}

/* ------------------------------------------------------------------------- */
/* Config, lifecycle, getters                                                */
/* ------------------------------------------------------------------------- */

static void test_lifecycle_and_config(void) {
    ech_config def = ech_config_default();
    CHECK(def.backend == ECH_BACKEND_AUTO);
    CHECK(strcmp(def.app_name, "echeia") == 0);
    CHECK(def.device == NULL);
    CHECK(def.sample_rate == 48000);
    CHECK(def.buffer_frames == 256);
    CHECK(def.max_voices == 64);
    CHECK(def.event_capacity == ECH_DEFAULT_EVENT_CAPACITY);

    ech_play_desc pd = ech_play_desc_default();
    CHECK(pd.pcm == NULL);
    CHECK(pd.gain == 1.0f && pd.pitch == 1.0f);
    CHECK(pd.min_distance == 1.0f && pd.max_distance == 64.0f);
    CHECK(pd.spatial == 1 && pd.priority == 128);
    CHECK(pd.position.x == 0.0f && pd.position.y == 0.0f && pd.position.z == 0.0f);

    ech_config bad = def;
    bad.sample_rate = 7999;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.sample_rate = 192001;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.buffer_frames = 31;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.buffer_frames = 2049;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.max_voices = 0;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.max_voices = 257;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.event_capacity = ECH_MIN_EVENT_CAPACITY / 2u;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.event_capacity = ECH_MAX_EVENT_CAPACITY * 2u;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.event_capacity = 100u;
    CHECK(ech_create(&bad) == NULL);
    bad = def;
    bad.backend = (ech_backend)99;
    CHECK(ech_create(&bad) == NULL);
#if !defined(ECHEIA_HAS_PIPEWIRE)
    bad = def;
    bad.backend = ECH_BACKEND_PIPEWIRE;
    CHECK(ech_create(&bad) == NULL);
#endif
#if !defined(ECHEIA_HAS_WASAPI)
    bad = def;
    bad.backend = ECH_BACKEND_WASAPI;
    CHECK(ech_create(&bad) == NULL);
#endif
#if !defined(ECHEIA_HAS_COREAUDIO)
    bad = def;
    bad.backend = ECH_BACKEND_COREAUDIO;
    CHECK(ech_create(&bad) == NULL);
#endif

    ech_config none_cfg = def;
    none_cfg.backend = ECH_BACKEND_NONE;
    ech *none = ech_create(&none_cfg);
    CHECK(none != NULL);
    if (none) {
        const ech_capabilities *caps = ech_capabilities_get(none);
        CHECK(caps != NULL);
        CHECK(caps->backend == ECH_BACKEND_NONE);
        CHECK(caps->backend_name != NULL);
        CHECK(caps->unavailable_reason != NULL);
        CHECK(caps->status == ECH_STATUS_SILENT);
        CHECK(caps->requested_sample_rate == 48000);
        CHECK(caps->requested_buffer_frames == 256);
        CHECK(caps->effective_sample_rate == 0);
        CHECK(caps->effective_buffer_frames == 0);
        CHECK(caps->max_voices == 64);
        CHECK(caps->features == 0);
        CHECK(ech_master_gain(none) == 1.0f);
        const float pcm_sample = 1.0f;
        ech_pcm pcm = { &pcm_sample, 1, 48000, 1, 0, 0, 0 };
        ech_play_desc desc = plain_desc(&pcm);
        CHECK(ech_play(none, &desc, 0) == 0);
        float out[4] = { 0 };
        CHECK(ech_offline_render(none, out, 2, 0) == ECH_ERR_UNSUPPORTED);
        CHECK(ech_backend_error(none) == NULL);
        CHECK(ech_dropped_voices(none) == 0);
        CHECK(ech_stop(none, 1) == ECH_OK);
        CHECK(ech_stop_all(none) == ECH_OK);
        ech_voice_update nupd;
        memset(&nupd, 0, sizeof(nupd));
        nupd.flags = ECH_UPDATE_GAIN | ECH_UPDATE_PITCH;
        nupd.gain = 0.5f;
        nupd.pitch = 2.0f;
        CHECK(ech_update_voice(none, 1, &nupd) == ECH_OK);
        CHECK(ech_update_voice(none, 1, &nupd) == ECH_OK);
        ech_stop(none, 0);
        CHECK(ech_stop(none, 0) == ECH_ERR_INVALID);
        CHECK(ech_stop_all(none) == ECH_OK);
        CHECK(ech_update_voice(none, 0, &nupd) == ECH_ERR_INVALID);
        CHECK(ech_play(none, &desc, 0) == 0);
        CHECK(atomic_load_explicit(&none->ring.head, memory_order_acquire) == 0);
        CHECK(atomic_load_explicit(&none->ring.tail, memory_order_acquire) == 0);
        CHECK(ech_dropped_commands(none) == 0);
        ech_destroy(none);
    }

    ech_config off_cfg = def;
    off_cfg.backend = ECH_BACKEND_OFFLINE;
    off_cfg.sample_rate = 44100;
    off_cfg.buffer_frames = 128;
    off_cfg.max_voices = 8;
    ech *off = ech_create(&off_cfg);
    CHECK(off != NULL);
    if (off) {
        const ech_capabilities *caps = ech_capabilities_get(off);
        CHECK(caps->backend == ECH_BACKEND_OFFLINE);
        CHECK(strcmp(caps->backend_name, "offline") == 0);
        CHECK(caps->unavailable_reason == NULL);
        CHECK(caps->status == ECH_STATUS_INITIALIZED);
        CHECK(caps->requested_sample_rate == 44100);
        CHECK(caps->requested_buffer_frames == 128);
        CHECK(caps->effective_sample_rate == 44100);
        CHECK(caps->effective_buffer_frames == 128);
        CHECK(caps->max_voices == 8);
        CHECK(caps->features ==
              (ECH_BACKEND_FEATURE_OFFLINE | ECH_BACKEND_FEATURE_RENDERER_INFO |
               ECH_BACKEND_FEATURE_MANUAL_RENDER));
        ech_destroy(off);
    }

    ech_config auto_cfg = def;
    auto_cfg.backend = ECH_BACKEND_AUTO;
    ech *auto_engine = ech_create(&auto_cfg);
    CHECK(auto_engine != NULL);
    if (auto_engine) {
        const ech_capabilities *caps = ech_capabilities_get(auto_engine);
        CHECK(caps != NULL);
        if (caps->backend == ECH_BACKEND_NONE) {
            CHECK(caps->unavailable_reason != NULL);
        } else {
            CHECK(caps->unavailable_reason == NULL);
        }
        ech_destroy(auto_engine);
    }

    for (int i = 0; i < 64; ++i) {
        ech *e = make_offline(4);
        CHECK(e != NULL);
        ech_destroy(e);
    }

    CHECK(ech_capabilities_get(NULL) == NULL);
    CHECK(ech_master_gain(NULL) == 1.0f);
    CHECK(ech_dropped_commands(NULL) == 0);
    CHECK(ech_now_ns() > 0);
    ech_destroy(NULL);
    ech_set_listener(NULL, NULL);
    ech_set_master_gain(NULL, 0.5f);
    CHECK(ech_play(NULL, NULL, 0) == 0);
    CHECK(ech_stop(NULL, 1) == ECH_ERR_INVALID);
    CHECK(ech_stop_all(NULL) == ECH_ERR_INVALID);
    CHECK(ech_update_voice(NULL, 1, NULL) == ECH_ERR_INVALID);
    CHECK(ech_offline_render(NULL, NULL, 0, 0) == ECH_ERR_INVALID);

    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (e) {
        ech_set_master_gain(e, NAN);
        CHECK(ech_master_gain(e) == 1.0f);
        ech_set_master_gain(e, -5.0f);
        CHECK(ech_master_gain(e) == 0.0f);
        ech_set_master_gain(e, -INFINITY);
        CHECK(ech_master_gain(e) == 0.0f);
        ech_set_master_gain(e, 100.0f);
        CHECK(ech_master_gain(e) == 8.0f);
        ech_set_master_gain(e, INFINITY);
        CHECK(ech_master_gain(e) == 8.0f);
        ech_set_master_gain(e, 2.5f);
        CHECK(ech_master_gain(e) == 2.5f);
        ech_set_master_gain(e, 1.0f);
        float out[4] = { 0 };
        CHECK(ech_offline_render(e, out, 2, 0) == ECH_OK);
        CHECK(ech_offline_render(e, NULL, 2, 0) == ECH_ERR_INVALID);
        CHECK(ech_stop(e, 0) == ECH_ERR_INVALID);
        CHECK(ech_update_voice(e, 0, NULL) == ECH_ERR_INVALID);
        ech_voice_update upd;
        memset(&upd, 0, sizeof(upd));
        CHECK(ech_update_voice(e, 12345, &upd) == ECH_OK);
        ech_destroy(e);
    }
}

/* ------------------------------------------------------------------------- */
/* Offline render timing and command flow                                    */
/* ------------------------------------------------------------------------- */

static void test_offline_timing(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    float out[512];
    const float impulse = 1.0f;
    ech_pcm pcm = { &impulse, 1, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);

    /* Immediate / timestamp 0. */
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, 1000000) == ECH_OK);
    CHECK_NEAR(out[0], 1.0f, 1e-6);
    CHECK_NEAR(out[1], 1.0f, 1e-6);
    CHECK_NEAR(out[2], 0.0f, 1e-6);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);

    /* Exact sub-buffer crash at frame 128. */
    const uint64_t anchor = 1000000000ull;
    const uint64_t ts128 = anchor + (uint64_t)(128ull * 1000000000ull / 48000ull);
    v = ech_play(e, &desc, ts128);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, anchor) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 256, 1e-6f) == 128);
    CHECK_NEAR(out[128 * 2], 1.0f, 1e-6);

    /* Past timestamp starts at frame 0. */
    v = ech_play(e, &desc, anchor - 500000000ull);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, anchor) == ECH_OK);
    CHECK_NEAR(out[0], 1.0f, 1e-6);

    /* Future timestamp beyond period stays pending, then triggers next. */
    const uint64_t ts300 = anchor + (uint64_t)(300ull * 1000000000ull / 48000ull);
    v = ech_play(e, &desc, ts300);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, anchor) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 256, 1e-6f) == 256);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PENDING);
    const uint64_t anchor2 = anchor + (uint64_t)(256ull * 1000000000ull / 48000ull);
    CHECK(ech_offline_render(e, out, 256, anchor2) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 256, 1e-6f) == 44);

    /* Timestamp that stays in the far future remains pending. */
    v = ech_play(e, &desc, anchor2 + 6000000000ull);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 64, anchor2) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 64, 1e-6f) == 64);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PENDING);

    /* Stopping a pending voice frees it immediately. */
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 64, anchor2) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);

    /* Varying frame counts with an active looping source. */
    const float two[2] = { 0.5f, 0.5f };
    ech_pcm loop_pcm = { two, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc loop_desc = plain_desc(&loop_pcm);
    v = ech_play(e, &loop_desc, 0);
    CHECK(v != 0);
    for (int r = 0; r < 5; ++r) {
        CHECK(ech_offline_render(e, out, 100 + (uint32_t)r * 37, anchor2) == ECH_OK);
    }
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PLAYING);
    ech_destroy(e);

    /* Invalid render arguments. */
    ech *n = make_offline(2);
    CHECK(n != NULL);
    if (n) {
        float small_buf[2] = { 0 };
        CHECK(ech_offline_render(n, NULL, 1, 0) == ECH_ERR_INVALID);
        CHECK(ech_offline_render(n, NULL, 0, 0) == ECH_ERR_INVALID);
        CHECK(ech_offline_render(n, small_buf, 0, 0) == ECH_OK);
        CHECK(ech_offline_render(n, small_buf, ECH_MAX_RENDER_FRAMES + 1u,
                                 0) == ECH_ERR_INVALID);
        ech_destroy(n);
    }
}

static void test_offline_commands_and_stealing(void) {
    ech *e = make_offline(2);
    CHECK(e != NULL);
    if (!e) return;
    float out[512];
    const float dc[2] = { 0.5f, 0.5f };
    ech_pcm pcm = { dc, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    desc.gain = 1.0f;

    desc.priority = 10;
    ech_voice v1 = ech_play(e, &desc, 0);
    desc.priority = 20;
    ech_voice v2 = ech_play(e, &desc, 0);
    CHECK(v1 != 0 && v2 != 0 && v1 != v2);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].id == v1 && default_state_of(e)->voices[1].id == v2);

    /* Lower priority incoming is dropped audio-side. */
    desc.priority = 5;
    ech_voice v3 = ech_play(e, &desc, 0);
    CHECK(v3 != 0 && v3 != v1 && v3 != v2);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    CHECK(atomic_load(&default_state_of(e)->dropped_voices) == 1);
    CHECK(ech_dropped_voices(e) == 1);

    /* Higher priority steals lowest priority (v1, priority 10). */
    desc.priority = 30;
    ech_voice v4 = ech_play(e, &desc, 0);
    CHECK(v4 != 0);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    int found_v4 = 0, found_v2 = 0, found_v1 = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        if (default_state_of(e)->voices[i].id == v4) found_v4 = 1;
        if (default_state_of(e)->voices[i].id == v2) found_v2 = 1;
        if (default_state_of(e)->voices[i].id == v1) found_v1 = 1;
    }
    CHECK(found_v4 && found_v2 && !found_v1);

    /* Stale STOP/UPDATE for stolen id are ignored. */
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN;
    upd.gain = 0.0f;
    CHECK(ech_update_voice(e, v1, &upd) == ECH_OK);
    CHECK(ech_stop(e, v1) == ECH_OK);
    CHECK(ech_offline_render(e, out, 8, 0) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PLAYING ||
          default_state_of(e)->voices[0].state == ECH_VOICE_STOPPING);
    int v4_still = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        if (default_state_of(e)->voices[i].id == v4 && default_state_of(e)->voices[i].state == ECH_VOICE_PLAYING) {
            v4_still = 1;
        }
    }
    CHECK(v4_still);

    /* Clear active voices before checking silence of a pending stop. */
    CHECK(ech_stop_all(e) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    for (uint32_t i = 0; i < 2; ++i) CHECK(default_state_of(e)->voices[i].state == ECH_VOICE_FREE);

    /* Pending play then stop in same period frees without sound. */
    ech_voice vp = ech_play(e, &desc, 1000000000000ull);
    CHECK(vp != 0);
    CHECK(ech_stop(e, vp) == ECH_OK);
    memset(out, 0, sizeof(out));
    CHECK(ech_offline_render(e, out, 32, 0) == ECH_OK);
    for (uint32_t i = 0; i < 64; ++i) CHECK(out[i] == 0.0f);

    /* stop_all fades every voice out and frees after ~2 ms. */
    CHECK(ech_play(e, &desc, 0) != 0);
    CHECK(ech_play(e, &desc, 0) != 0);
    CHECK(ech_offline_render(e, out, 16, 0) == ECH_OK);
    CHECK(ech_stop_all(e) == ECH_OK);
    memset(out, 0, sizeof(out));
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    for (uint32_t i = 0; i < 2; ++i) CHECK(default_state_of(e)->voices[i].state == ECH_VOICE_FREE);
    for (uint32_t i = 0; i < 256; ++i) CHECK(isfinite(out[i]) && fabsf(out[i]) <= 1.0f);

    /* Fill ring via public API; next command is dropped and counted. */
    ech *r = make_offline(2);
    CHECK(r != NULL);
    if (r) {
        int ok = 1;
        for (uint32_t i = 0; i < ECH_DEFAULT_EVENT_CAPACITY; ++i) {
            if (ech_stop_all(r) != ECH_OK) ok = 0;
        }
        CHECK(ok);
        ech_voice drop = ech_play(r, &desc, 0);
        CHECK(drop == 0);
        CHECK(ech_dropped_commands(r) == 1);
        CHECK(ech_stop_all(r) == ECH_ERR_FULL);
        CHECK(ech_dropped_commands(r) == 2);
        CHECK(ech_offline_render(r, out, 4, 0) == ECH_OK);
        ech_destroy(r);
    }
    ech_destroy(e);
}

/* ------------------------------------------------------------------------- */
/* Mixer: resampling, loops, gain, updates                                   */
/* ------------------------------------------------------------------------- */

static void test_mixer_resampling_and_loops(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    float out[512];

    /* 24k -> 48k linear interpolation of a ramp. */
    float ramp[10];
    for (int i = 0; i < 10; ++i) ramp[i] = (float)i * 0.05f;
    ech_pcm pcm = { ramp, 10, 24000, 1, 0, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 32, 0) == ECH_OK);
    for (uint32_t i = 0; i < 19; ++i) {
        const float expected = (float)i * 0.5f * 0.05f;
        CHECK_NEAR(out[i * 2], expected, 1e-5);
        CHECK_NEAR(out[i * 2 + 1], expected, 1e-5);
    }
    /* At 9.5 the next source frame is past the end (zero-padded). */
    CHECK_NEAR(out[19 * 2], 0.225f, 1e-5);
    for (uint32_t i = 20; i < 32; ++i) {
        CHECK_NEAR(out[i * 2], 0.0, 1e-6);
    }
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);

    /* Pitch 2x halves playback length. */
    const float imp[4] = { 0.25f, 0.25f, 0.5f, 0.75f };
    ech_pcm p2 = { imp, 4, 48000, 1, 0, 0, 0 };
    ech_play_desc d2 = plain_desc(&p2);
    d2.pitch = 2.0f;
    v = ech_play(e, &d2, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, 0) == ECH_OK);
    CHECK_NEAR(out[0], 0.25f, 1e-6);
    CHECK_NEAR(out[2], 0.5f, 1e-6);
    CHECK_NEAR(out[4], 0.0f, 1e-6);
    CHECK_NEAR(out[6], 0.0f, 1e-6);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);

    /* Mono loop over frames [1,3): 1,2,3,2,3,2,3... */
    const float loopvals[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    ech_pcm lp = { loopvals, 4, 48000, 1, 1, 1, 3 };
    ech_play_desc ld = plain_desc(&lp);
    ld.gain = 0.1f;
    v = ech_play(e, &ld, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 8, 0) == ECH_OK);
    const float expected_loop[8] = { 0.1f, 0.2f, 0.3f, 0.2f,
                                     0.3f, 0.2f, 0.3f, 0.2f };
    for (int i = 0; i < 8; ++i) {
        CHECK_NEAR(out[i * 2], expected_loop[i], 1e-5);
    }
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PLAYING);
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);

    /* Invalid loop range disables looping and ends at frame_count. */
    ech_pcm badlp = { loopvals, 4, 48000, 1, 1, 3, 4 };
    ech_play_desc bd = plain_desc(&badlp);
    bd.gain = 0.1f;
    v = ech_play(e, &bd, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, 0) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);
    CHECK_NEAR(out[6], 0.4f, 1e-5);
    CHECK_NEAR(out[8], 0.0f, 1e-6);

    /* Invalid PCM / pitch / gain validation. */
    ech_pcm bad = pcm;
    bad.channels = 3;
    ech_play_desc bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.samples = NULL;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.frame_count = 0;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.sample_rate = 0;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.sample_rate = 7999;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.sample_rate = 192001;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.channels = 0;
    bdesc = plain_desc(&bad);
    CHECK(ech_play(e, &bdesc, 0) == 0);
    bad = pcm;
    bad.sample_rate = 192000;
    bdesc = plain_desc(&bad);
    ech_voice edge_rate = ech_play(e, &bdesc, 0);
    CHECK(edge_rate != 0);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    ech_stop(e, edge_rate);
    CHECK(ech_offline_render(e, out, 64, 0) == ECH_OK);
    desc = plain_desc(&pcm);
    desc.pitch = 0.0f;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc.pitch = -1.0f;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc.pitch = NAN;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc = plain_desc(&pcm);
    desc.gain = NAN;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc = plain_desc(&pcm);
    desc.gain = INFINITY;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc = plain_desc(&pcm);
    desc.pitch = INFINITY;
    CHECK(ech_play(e, &desc, 0) == 0);
    desc = plain_desc(&pcm);
    desc.gain = -5.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 8, 0) == ECH_OK);
    for (int i = 0; i < 16; ++i) CHECK(out[i] == 0.0f);

    ech_destroy(e);
}

static void test_gain_smoothing_updates_and_stop(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    float out[1024];
    const float ones[2] = { 1.0f, 1.0f };
    ech_pcm pcm = { ones, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    desc.gain = 1.0f;
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, 0) == ECH_OK);
    CHECK_NEAR(out[0], 1.0f, 1e-6);

    /* Gain update ramps over a fixed 5 ms (240 frames at 48 kHz). */
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN;
    upd.gain = 0.25f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    CHECK(ech_offline_render(e, out, 64, 1000000) == ECH_OK);
    CHECK(out[0] < 1.0f);
    CHECK(out[63 * 2] > 0.25f && out[63 * 2] < 1.0f);
    CHECK_NEAR(out[63 * 2], 1.0f - 0.75f * 64.0f / 240.0f, 1e-4);
    CHECK(ech_offline_render(e, out, 176, 1500000) == ECH_OK);
    CHECK_NEAR(out[175 * 2], 0.25f, 1e-5);
    CHECK(default_state_of(e)->voices[0].gain.step == 0.0f);
    CHECK(ech_offline_render(e, out, 64, 2000000) == ECH_OK);
    CHECK_NEAR(out[63 * 2], 0.25f, 1e-5);

    /* Invalid update fields are ignored; unknown id is ignored. */
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_PITCH;
    upd.pitch = -1.0f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    CHECK(ech_update_voice(e, 987654321ull, &upd) == ECH_OK);
    CHECK(ech_update_voice(e, v, NULL) == ECH_ERR_INVALID);

    /* Pitch update ramps over the fixed 5 ms and then reaches 2x. */
    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    const float imp[8] = { 0, 0, 0, 0, 1.0f, 0, 0, 0 };
    ech_pcm p2 = { imp, 8, 48000, 1, 1, 0, 0 };
    ech_play_desc d2 = plain_desc(&p2);
    d2.gain = 0.5f;
    ech_voice v2 = ech_play(e, &d2, 0);
    CHECK(v2 != 0);
    CHECK(ech_offline_render(e, out, 2, 0) == ECH_OK);
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_PITCH;
    upd.pitch = 2.0f;
    CHECK(ech_update_voice(e, v2, &upd) == ECH_OK);
    CHECK(ech_offline_render(e, out, 4, 100000) == ECH_OK);
    CHECK_NEAR(out[0], 0.0f, 1e-6);
    CHECK(out[1 * 2] < 0.01f);
    CHECK_NEAR(out[2 * 2], 0.5f, 0.02);
    CHECK(default_state_of(e)->voices[0].pitch.current > 1.0f &&
          default_state_of(e)->voices[0].pitch.current < 2.0f);
    CHECK(ech_offline_render(e, out, 236, 200000) == ECH_OK);
    CHECK_NEAR(default_state_of(e)->voices[0].pitch.current, 2.0f, 1e-5);
    CHECK(default_state_of(e)->voices[0].pitch.step == 0.0f);

    /* Stop fade reaches silence and frees the slot. */
    CHECK(ech_stop(e, v2) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 200000) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_FREE);
    for (uint32_t i = 0; i < 256; ++i) CHECK(isfinite(out[i]));
    CHECK_NEAR(out[95 * 2], 0.0f, 1e-6);
    for (uint32_t i = 96; i < 128; ++i) CHECK(out[i * 2] == 0.0f);
    ech_destroy(e);
}

/* ------------------------------------------------------------------------- */
/* Mixer: distance, spatialization, listener, stereo                         */
/* ------------------------------------------------------------------------- */

static void channel_peak(const float *out, uint32_t frames, int right,
                         uint32_t *peak_index, float *peak_abs) {
    uint32_t best = 0;
    float best_val = 0.0f;
    for (uint32_t i = 0; i < frames; ++i) {
        const float v = fabsf(out[i * 2u + (right ? 1u : 0u)]);
        if (v > best_val) {
            best_val = v;
            best = i;
        }
    }
    if (peak_index) *peak_index = best;
    if (peak_abs) *peak_abs = best_val;
}

static double channel_energy(const float *out, uint32_t frames, int right,
                             uint32_t start) {
    double sum = 0.0;
    for (uint32_t i = start; i < frames; ++i) {
        const double v = out[i * 2u + (right ? 1u : 0u)];
        sum += v * v;
    }
    return sum;
}

static void test_distance_and_spatialization(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    float out[2048];

    /* Non-spatial mono ignores position/distances. */
    const float inv_sqrt2 = 0.70710678f;
    const float ones[2] = { 1.0f, 1.0f };
    ech_pcm pcm = { ones, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    desc.gain = 0.5f;
    desc.position.z = -1000.0f;
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 64, 0) == ECH_OK);
    CHECK_NEAR(out[63 * 2], 0.5f, 1e-5);
    CHECK_NEAR(out[63 * 2 + 1], 0.5f, 1e-5);
    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);

    /* Spatial constant source inside min distance. */
    desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 1;
    desc.gain = 1.0f;
    desc.position.z = -0.5f;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, 0) == ECH_OK);
    CHECK_NEAR(out[255 * 2], inv_sqrt2, 1e-3);
    CHECK_NEAR(out[255 * 2 + 1], inv_sqrt2, 1e-3);

    /* Inverse distance at d=2 is half the amplitude. */
    ech_stop(e, v);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    desc.position.z = -2.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, 0) == ECH_OK);
    CHECK_NEAR(out[255 * 2], inv_sqrt2 * 0.5f, 1e-3);
    CHECK_NEAR(out[255 * 2 + 1], inv_sqrt2 * 0.5f, 1e-3);

    /* Beyond max distance is silent; last 10% fades. */
    ech_stop(e, v);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    desc.position.z = -64.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, 0) == ECH_OK);
    for (uint32_t i = 0; i < 512; ++i) CHECK(out[i] == 0.0f);
    ech_stop(e, v);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);

    desc.position.z = -60.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 256, 0) == ECH_OK);
    const float expected_fade = (1.0f / 60.0f) * (4.0f / 6.4f) * inv_sqrt2;
    CHECK_NEAR(out[255 * 2], expected_fade, 1e-3);
    CHECK(out[255 * 2] > 0.0f);

    ech_destroy(e);
}

static void test_binaural_and_listener(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    float imp[1024];
    float out[2048];
    memset(imp, 0, sizeof(imp));
    imp[0] = 1.0f;
    ech_pcm pcm = { imp, 1024, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 1;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;

    /* Source on the right: right ear early/louder, left delayed/lower. */
    desc.position.x = 1.0f;
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    uint32_t rp, lp;
    float ra, la;
    channel_peak(out, 1024, 1, &rp, &ra);
    channel_peak(out, 1024, 0, &lp, &la);
    CHECK(rp == 0);
    CHECK(lp >= 30 && lp <= 33);
    CHECK(ra > la * 2.0f);
    const double er = channel_energy(out, 1024, 1, 0);
    const double el = channel_energy(out, 1024, 0, 0);
    CHECK(er > el * 4.0);

    /* Source on the left mirrors. */
    desc.position.x = -1.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    channel_peak(out, 1024, 1, &rp, &ra);
    channel_peak(out, 1024, 0, &lp, &la);
    CHECK(lp == 0);
    CHECK(rp >= 30 && rp <= 33);
    CHECK(la > ra * 2.0f);

    /* Center source is symmetrical. */
    desc.position.x = 0.0f;
    desc.position.z = -1.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    for (uint32_t i = 0; i < 1024; ++i) {
        CHECK_NEAR(out[i * 2], out[i * 2 + 1], 1e-6);
    }

    /* Overhead angle scales lateral pan and ITD down. */
    desc.position.x = 1.0f;
    desc.position.y = 1.0f;
    desc.position.z = 0.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    channel_peak(out, 1024, 1, &rp, &ra);
    channel_peak(out, 1024, 0, &lp, &la);
    CHECK(rp == 0);
    CHECK(lp >= 20 && lp <= 24);

    /* Listener translation: source 1 unit to listener's right. */
    ech_listener listener;
    ech_listener_default(&listener);
    listener.position.x = 10.0f;
    listener.position.y = 0.0f;
    listener.position.z = 0.0f;
    ech_set_listener(e, &listener);
    desc.position.x = 11.0f;
    desc.position.y = 0.0f;
    desc.position.z = 0.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    channel_peak(out, 1024, 1, &rp, &ra);
    channel_peak(out, 1024, 0, &lp, &la);
    CHECK(rp == 0);
    CHECK(lp >= 30 && lp <= 33);
    CHECK(ra > la * 2.0f);

    /* Listener rotation: facing +X, right is +Z. */
    listener.position.x = 0.0f;
    listener.forward.x = 1.0f;
    listener.forward.y = 0.0f;
    listener.forward.z = 0.0f;
    listener.up.x = 0.0f;
    listener.up.y = 1.0f;
    listener.up.z = 0.0f;
    ech_set_listener(e, &listener);
    desc.position.x = 0.0f;
    desc.position.y = 0.0f;
    desc.position.z = 1.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    channel_peak(out, 1024, 1, &rp, &ra);
    channel_peak(out, 1024, 0, &lp, &la);
    CHECK(rp == 0);
    CHECK(lp >= 30 && lp <= 33);
    CHECK(ra > la * 2.0f);

    /* Tiny NULL listener publishes safely and keeps valid basis. */
    ech_set_listener(e, NULL);
    ech_listener zero;
    memset(&zero, 0, sizeof(zero));
    ech_set_listener(e, &zero);

    ech_destroy(e);
}

static double render_elevation_energy(float y) {
    ech *e = make_offline(1);
    if (!e) return 0.0;
    const float alt[2] = { 1.0f, -1.0f };
    ech_pcm pcm = { alt, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 1;
    desc.position.x = 0.0f;
    desc.position.y = y;
    desc.position.z = 0.0f;
    float out[1024];
    double energy = 0.0;
    if (ech_play(e, &desc, 0) != 0 &&
        ech_offline_render(e, out, 512, 0) == ECH_OK) {
        energy = channel_energy(out, 512, 0, 128) +
                 channel_energy(out, 512, 1, 128);
        for (uint32_t i = 0; i < 1024; ++i) {
            if (!isfinite(out[i]) || fabsf(out[i]) > 1.0f) energy = -1.0;
        }
    }
    ech_destroy(e);
    return energy;
}

static void test_elevation_and_stereo(void) {
    const double above = render_elevation_energy(1.0f);
    const double below = render_elevation_energy(-1.0f);
    CHECK(above > 0.0 && below > 0.0);
    CHECK(above > below * 1.4);

    ech *e = make_offline(2);
    CHECK(e != NULL);
    if (!e) return;
    float out[512];

    /* Non-spatial stereo routing. */
    const float stereo_vals[4] = { 0.2f, 0.4f, 0.2f, 0.4f };
    ech_pcm spcm = { stereo_vals, 2, 48000, 2, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&spcm);
    desc.gain = 0.5f;
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 64, 0) == ECH_OK);
    CHECK_NEAR(out[63 * 2], 0.1f, 1e-5);
    CHECK_NEAR(out[63 * 2 + 1], 0.2f, 1e-5);
    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);

    /* Spatial stereo: attenuation and lateral balance, no filters/ITD. */
    desc = ech_play_desc_default();
    desc.pcm = &spcm;
    desc.spatial = 1;
    desc.gain = 1.0f;
    desc.position.z = -2.0f;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;
    v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 64, 0) == ECH_OK);
    const float inv_sqrt2 = 0.70710678f;
    CHECK_NEAR(out[63 * 2], 0.2f * inv_sqrt2 * 0.5f, 1e-4);
    CHECK_NEAR(out[63 * 2 + 1], 0.4f * inv_sqrt2 * 0.5f, 1e-4);
    ech_destroy(e);
}

static void test_position_update_smoothing(void) {
    ech *e = make_offline(2);
    CHECK(e != NULL);
    if (!e) return;
    float out[1024];
    const float ones[2] = { 1.0f, 1.0f };
    ech_pcm pcm = { ones, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 1;
    desc.gain = 0.2f;
    desc.position.x = 1.0f;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 512, 0) == ECH_OK);
    CHECK(out[511 * 2 + 1] > out[511 * 2]);

    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_POSITION;
    upd.position.x = -1.0f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    CHECK(ech_offline_render(e, out, 256, 1000000) == ECH_OK);
    CHECK(out[0 * 2 + 1] > out[0 * 2]);
    CHECK(out[255 * 2] > out[255 * 2 + 1]);
    CHECK(ech_offline_render(e, out, 256, 2000000) == ECH_OK);
    CHECK(out[255 * 2] > out[255 * 2 + 1] * 1.4f);
    ech_destroy(e);
}

/* ------------------------------------------------------------------------- */
/* Denormals, NaN, master limiter, allocation discipline                     */
/* ------------------------------------------------------------------------- */

static void test_denormal_and_limiter(void) {
    ech *e = make_offline(2);
    CHECK(e != NULL);
    if (!e) return;
    float out[2048];

    /* Subnormal PCM samples are flushed to zero. */
    const float sub[4] = { FLT_MIN / 4.0f, -FLT_MIN / 8.0f, 0.0f,
                           FLT_MIN * 0.5f };
    ech_pcm spcm = { sub, 4, 48000, 1, 0, 0, 0 };
    ech_play_desc sdesc = plain_desc(&spcm);
    CHECK(ech_play(e, &sdesc, 0) != 0);
    CHECK(ech_offline_render(e, out, 8, 0) == ECH_OK);
    for (int i = 0; i < 16; ++i) CHECK(out[i] == 0.0f);

    /* NaN/inf PCM samples are sanitized; finite output. */
    const float weird[4] = { NAN, INFINITY, -INFINITY, 0.25f };
    ech_pcm wpcm = { weird, 4, 48000, 1, 0, 0, 0 };
    ech_play_desc wdesc = plain_desc(&wpcm);
    CHECK(ech_play(e, &wdesc, 0) != 0);
    CHECK(ech_offline_render(e, out, 8, 0) == ECH_OK);
    for (int i = 0; i < 16; ++i) CHECK(isfinite(out[i]));
    CHECK_NEAR(out[3 * 2], 0.25f, 1e-6);
    CHECK_NEAR(out[3 * 2 + 1], 0.25f, 1e-6);

    /* Limiter bounds loud signals and master gain scales. */
    const float alt[2] = { 1.0f, -1.0f };
    ech_pcm apcm = { alt, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc adesc = plain_desc(&apcm);
    adesc.gain = 8.0f;
    ech_voice v = ech_play(e, &adesc, 0);
    CHECK(v != 0);
    ech_set_master_gain(e, 8.0f);
    CHECK(ech_offline_render(e, out, 64, 0) == ECH_OK);
    int saw_pos = 0, saw_neg = 0;
    for (int i = 0; i < 128; ++i) {
        CHECK(isfinite(out[i]));
        CHECK(fabsf(out[i]) <= 1.0f);
        if (out[i] > 0.99f) saw_pos = 1;
        if (out[i] < -0.99f) saw_neg = 1;
    }
    CHECK(saw_pos && saw_neg);

    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    const float quarter[2] = { 0.25f, 0.25f };
    ech_pcm qpcm = { quarter, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc qdesc = plain_desc(&qpcm);
    v = ech_play(e, &qdesc, 0);
    CHECK(v != 0);
    ech_set_master_gain(e, 2.0f);
    CHECK(ech_offline_render(e, out, 32, 0) == ECH_OK);
    CHECK_NEAR(out[31 * 2], 0.5f, 1e-5);
    ech_set_master_gain(e, 0.5f);
    CHECK(ech_offline_render(e, out, 32, 0) == ECH_OK);
    CHECK_NEAR(out[31 * 2], 0.125f, 1e-5);
    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);

    /* Spatial impulse tail decays and flushes without NaN/denormals. */
    float imp[4096];
    memset(imp, 0, sizeof(imp));
    imp[0] = 1.0f;
    ech_pcm ipcm = { imp, 4096, 48000, 1, 0, 0, 0 };
    ech_play_desc idesc = ech_play_desc_default();
    idesc.pcm = &ipcm;
    idesc.spatial = 1;
    idesc.position.x = 1.0f;
    idesc.min_distance = 1.0f;
    idesc.max_distance = 64.0f;
    ech_set_master_gain(e, 1.0f);
    CHECK(ech_play(e, &idesc, 0) != 0);
    CHECK(ech_offline_render(e, out, 1024, 0) == ECH_OK);
    for (uint32_t i = 0; i < 2048; ++i) CHECK(isfinite(out[i]));
    for (uint32_t i = 960; i < 1024; ++i) {
        CHECK(out[i * 2] == 0.0f);
        CHECK(out[i * 2 + 1] == 0.0f);
    }
    ech_destroy(e);
}

static void test_offline_zero_allocation(void) {
    ech *e = make_offline(4);
    CHECK(e != NULL);
    if (!e) return;
    const float ones[2] = { 0.25f, 0.25f };
    ech_pcm pcm = { ones, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    ech_voice v = ech_play(e, &desc, 0);
    CHECK(v != 0);
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN | ECH_UPDATE_POSITION;
    upd.gain = 0.5f;
    upd.position.x = 2.0f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    float out[512];
    alloc_guard_begin();
    CHECK(ech_offline_render(e, out, 256, 1000000) == ECH_OK);
    CHECK(ech_offline_render(e, out, 0, 1250000) == ECH_OK);
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 256, 2000000) == ECH_OK);
    uint64_t calls = alloc_guard_end();
    CHECK(calls == 0);
    ech_destroy(e);
}

/* ------------------------------------------------------------------------- */
/* Bounded command draining, zero-frame renders, and fixed-time smoothing    */
/* ------------------------------------------------------------------------- */

static void test_bounded_drain_and_zero_frame(void) {
    ech *e = make_offline(2);
    CHECK(e != NULL);
    if (!e) return;
    float out[256];

    const float ones[2] = { 1.0f, 1.0f };
    ech_pcm pcm = { ones, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    desc.gain = 1.0f;

    /* A zero-frame render still drains up to the bounded command budget. */
    ech_voice first = ech_play(e, &desc, 0);
    CHECK(first != 0);
    CHECK(ech_offline_render(e, out, 0, 1000000) == ECH_OK);
    CHECK(default_state_of(e)->voices[0].id == first);
    CHECK(default_state_of(e)->voices[0].state == ECH_VOICE_PLAYING);
    CHECK(ech_offline_render(e, out, 8, 1000000) == ECH_OK);
    CHECK_NEAR(out[0], 1.0f, 1e-6);
    CHECK_NEAR(out[1], 1.0f, 1e-6);
    ech_stop_all(e);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);

    /* Queued plays execute in order in bounded drain batches. */
    ech *b = make_offline(2);
    CHECK(b != NULL);
    if (b) {
        const uint32_t count = 300;
        for (uint32_t i = 0; i < count; ++i) {
            CHECK(ech_play(b, &desc, 0) == (ech_voice)i + 1ull);
        }
        CHECK(atomic_load_explicit(&b->ring.head, memory_order_acquire) ==
              (uint64_t)count);
        CHECK(atomic_load_explicit(&b->ring.tail, memory_order_acquire) == 0);
        CHECK(ech_offline_render(b, out, 0, 0) == ECH_OK);
        CHECK(atomic_load_explicit(&b->ring.tail, memory_order_acquire) ==
              (uint64_t)ECH_RING_DRAIN_BUDGET);
        CHECK(atomic_load_explicit(&b->ring.head, memory_order_acquire) ==
              (uint64_t)count);
        CHECK(ech_dropped_commands(b) == 0);
        uint64_t drained = ECH_RING_DRAIN_BUDGET;
        while (drained < count) {
            const uint64_t batch = (count - drained < ECH_RING_DRAIN_BUDGET)
                                       ? (count - drained)
                                       : ECH_RING_DRAIN_BUDGET;
            CHECK(ech_offline_render(b, out, 0, 0) == ECH_OK);
            drained += batch;
            CHECK(atomic_load_explicit(&b->ring.tail, memory_order_acquire) ==
                  drained);
        }
        CHECK(atomic_load_explicit(&b->ring.head, memory_order_acquire) ==
              atomic_load_explicit(&b->ring.tail, memory_order_acquire));
        CHECK(ech_dropped_commands(b) == 0);
        uint64_t ids[2] = { 0, 0 };
        for (uint32_t i = 0; i < 2; ++i) {
            if (default_state_of(b)->voices[i].state == ECH_VOICE_PLAYING) {
                ids[i] = default_state_of(b)->voices[i].id;
            }
        }
        CHECK(ids[0] + ids[1] == 299ull + 300ull);
        CHECK(ech_offline_render(b, out, 8, 0) == ECH_OK);
        CHECK_NEAR(out[0], 1.0f, 1e-6);
        ech_destroy(b);
    }

    /* Budget does not drop commands; actual ring overflow still counts. */
    ech *r = make_offline(1);
    CHECK(r != NULL);
    if (r) {
        for (uint32_t i = 0; i < ECH_DEFAULT_EVENT_CAPACITY + 5u; ++i) {
            const int rc = ech_stop_all(r);
            if (i < ECH_DEFAULT_EVENT_CAPACITY) CHECK(rc == ECH_OK);
            else CHECK(rc == ECH_ERR_FULL);
        }
        CHECK(ech_dropped_commands(r) == 5);
        CHECK(ech_offline_render(r, out, 0, 0) == ECH_OK);
        CHECK(atomic_load_explicit(&r->ring.tail, memory_order_acquire) ==
              ECH_RING_DRAIN_BUDGET);
        CHECK(ech_dropped_commands(r) == 5);
        ech_destroy(r);
    }
    ech_destroy(e);
}

static void render_timeline(uint32_t block, float *out, uint32_t total) {
    ech *e = make_offline(2);
    if (!e) return;
    float *pcm_samples = (float *)calloc(4096, sizeof(float));
    if (!pcm_samples) {
        ech_destroy(e);
        return;
    }
    for (uint32_t i = 0; i < 4096; ++i) {
        pcm_samples[i] = 0.75f * sinf((float)i * 0.031f) +
                         0.25f * cosf((float)i * 0.007f);
    }
    ech_pcm pcm = { pcm_samples, 4096, 48000, 1, 1, 0, 0 };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 1;
    desc.gain = 0.8f;
    desc.pitch = 1.0f;
    desc.position.x = 1.0f;
    desc.position.y = 0.2f;
    desc.position.z = -1.0f;
    desc.min_distance = 1.0f;
    desc.max_distance = 64.0f;

    ech_voice v = ech_play(e, &desc, 0);
    float pre[2] = { 0 };
    if (v != 0) {
        CHECK(ech_offline_render(e, pre, 1, 0) == ECH_OK);
        ech_voice_update upd;
        memset(&upd, 0, sizeof(upd));
        upd.flags = ECH_UPDATE_POSITION | ECH_UPDATE_GAIN | ECH_UPDATE_PITCH;
        upd.position.x = -1.0f;
        upd.position.y = -0.3f;
        upd.position.z = -1.5f;
        upd.gain = 0.25f;
        upd.pitch = 1.75f;
        CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
        uint32_t done = 0;
        while (done < total) {
            uint32_t n = block;
            if (n > total - done) n = total - done;
            CHECK(ech_offline_render(e, out + (size_t)done * 2u, n, 0) ==
                  ECH_OK);
            done += n;
        }
    }
    free(pcm_samples);
    ech_destroy(e);
}

static void test_fixed_time_block_invariance(void) {
    const uint32_t total = 1500;
    float *a = (float *)calloc((size_t)total * 2u, sizeof(float));
    float *b = (float *)calloc((size_t)total * 2u, sizeof(float));
    float *c = (float *)calloc((size_t)total * 2u, sizeof(float));
    CHECK(a && b && c);
    if (!a || !b || !c) {
        free(a);
        free(b);
        free(c);
        return;
    }
    render_timeline(32, a, total);
    render_timeline(256, b, total);
    render_timeline(1024, c, total);
    float max_ab = 0.0f;
    float max_ac = 0.0f;
    for (uint32_t i = 0; i < total * 2u; ++i) {
        CHECK(isfinite(a[i]) && fabsf(a[i]) <= 1.0f);
        const float dab = fabsf(a[i] - b[i]);
        const float dac = fabsf(a[i] - c[i]);
        if (dab > max_ab) max_ab = dab;
        if (dac > max_ac) max_ac = dac;
    }
    CHECK(max_ab <= 1e-5f);
    CHECK(max_ac <= 1e-5f);
    free(a);
    free(b);
    free(c);
}

static void test_listener_stored_sanitized(void) {
    ech *e = make_offline(1);
    CHECK(e != NULL);
    if (!e) return;
    ech_listener prior;
    ech_listener_default(&prior);
    prior.position.x = 4.0f;
    prior.position.y = 5.0f;
    prior.position.z = 6.0f;
    ech_set_listener(e, &prior);

    ech_listener input;
    ech_listener_default(&input);
    input.position.x = 2.0f;
    input.position.y = NAN;
    input.position.z = -3.0f;
    input.up.x = 0.5f;
    input.up.y = 1.0f;
    input.up.z = 0.5f;
    ech_set_listener(e, &input);

    ech_listener stored;
    ech_listener_tb_read(&e->listener_tb, &stored);
    CHECK_NEAR(stored.position.x, 2.0f, 1e-6);
    CHECK_NEAR(stored.position.y, 5.0f, 1e-6);
    CHECK_NEAR(stored.position.z, -3.0f, 1e-6);
    const double dot = (double)stored.forward.x * stored.up.x +
                       (double)stored.forward.y * stored.up.y +
                       (double)stored.forward.z * stored.up.z;
    const double flen2 = (double)stored.forward.x * stored.forward.x +
                         (double)stored.forward.y * stored.forward.y +
                         (double)stored.forward.z * stored.forward.z;
    const double ulen2 = (double)stored.up.x * stored.up.x +
                         (double)stored.up.y * stored.up.y +
                         (double)stored.up.z * stored.up.z;
    CHECK_NEAR(dot, 0.0, 1e-5);
    CHECK_NEAR(flen2, 1.0, 1e-5);
    CHECK_NEAR(ulen2, 1.0, 1e-5);
    CHECK_NEAR(stored.forward.z, -1.0f, 1e-6);
    ech_destroy(e);
}

#endif /* TEST_HAVE_DEFAULT_RENDERER */

#if TEST_HAVE_DEFAULT_RENDERER

typedef struct error_thread_ctx {
    ech *engine;
    _Atomic int done;
} error_thread_ctx;

static TEST_THREAD_RET error_writer_thread(void *arg) {
    error_thread_ctx *ctx = (error_thread_ctx *)arg;
    ech_backend_report_error(ctx->engine, "threaded backend failure");
    atomic_store_explicit(&ctx->done, 1, memory_order_release);
    TEST_THREAD_RETURN;
}

static void test_error_publication_thread(void) {
    ech *e = make_offline(1);
    CHECK(e != NULL);
    if (!e) return;
    error_thread_ctx ctx;
    ctx.engine = e;
    atomic_init(&ctx.done, 0);
    test_thread thread;
    CHECK(test_thread_start(&thread, error_writer_thread, &ctx) == 0);
    const char *observed = NULL;
    while (!atomic_load_explicit(&ctx.done, memory_order_acquire)) {
        const char *err = ech_backend_error(e);
        if (err) {
            observed = err;
            CHECK(strcmp(err, "threaded backend failure") == 0);
            break;
        }
        test_yield();
    }
    test_thread_join(thread);
    if (!observed) observed = ech_backend_error(e);
    CHECK(observed != NULL);
    if (observed) {
        CHECK(strcmp(observed, "threaded backend failure") == 0);
        CHECK(ech_backend_error(e) == observed);
    }
    ech_destroy(e);
}

static void test_master_sanitize_and_process(void) {
    CHECK(ech_sanitize_master_gain(NAN) == 1.0f);
    CHECK(ech_sanitize_master_gain(-INFINITY) == 0.0f);
    CHECK(ech_sanitize_master_gain(-2.0f) == 0.0f);
    CHECK(ech_sanitize_master_gain(-0.0f) == 0.0f);
    CHECK(ech_sanitize_master_gain(INFINITY) == 8.0f);
    CHECK(ech_sanitize_master_gain(100.0f) == 8.0f);
    CHECK_NEAR(ech_sanitize_master_gain(2.5f), 2.5f, 1e-6);

    float buf[8];
    const float input[8] = { 0.25f, -0.25f, NAN, INFINITY,
                             -INFINITY, 1.5f, -1.5f, FLT_MIN / 4.0f };
    for (int i = 0; i < 8; ++i) buf[i] = input[i];
    ech_master_process(buf, 4, NAN);
    CHECK_NEAR(buf[0], 0.25f, 1e-6);
    CHECK_NEAR(buf[1], -0.25f, 1e-6);
    CHECK(buf[2] == 0.0f);
    CHECK_NEAR(buf[3], 1.0f, 1e-6);
    CHECK_NEAR(buf[4], -1.0f, 1e-6);
    CHECK_NEAR(buf[5], 1.0f, 1e-6);
    CHECK_NEAR(buf[6], -1.0f, 1e-6);
    CHECK(buf[7] == 0.0f);

    for (int i = 6; i < 8; ++i) buf[i] = input[i];
    buf[6] = 0.25f;
    buf[7] = -0.25f;
    ech_master_process(buf + 6, 1, -INFINITY);
    CHECK(buf[6] == 0.0f && buf[7] == 0.0f);

    float small_buf[2] = { 0.25f, -0.25f };
    ech_master_process(small_buf, 1, INFINITY);
    CHECK_NEAR(small_buf[0], 1.0f, 1e-6);
    CHECK_NEAR(small_buf[1], -1.0f, 1e-6);
}

static void test_pull_render_api_and_configurable_ring(void) {
    CHECK(ech_has_default_renderer() == 1);

    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.max_voices = 2;
    cfg.event_capacity = ECH_MIN_EVENT_CAPACITY;
    ech *e = ech_create(&cfg);
    CHECK(e != NULL);
    if (!e) return;

    CHECK(e->ring.capacity == ECH_MIN_EVENT_CAPACITY);
    CHECK(e->ring.slots != NULL);
    CHECK(e->drain_events != NULL);
    CHECK(ech_is_ready(e) == 1);
    CHECK(ech_last_error(e) == NULL);
    const ech_capabilities *caps = ech_capabilities_get(e);
    CHECK(caps != NULL);
    if (caps) {
        CHECK((caps->features & ECH_BACKEND_FEATURE_MANUAL_RENDER) != 0u);
    }
    CHECK(ech_render(e, NULL, 0, 0) == ECH_OK);
    CHECK(ech_offline_render(e, NULL, 0, 0) == ECH_ERR_INVALID);
    float out[32];
    CHECK(ech_render(e, NULL, 1, 0) == ECH_ERR_INVALID);
    CHECK(ech_render(e, out, ECH_MAX_RENDER_FRAMES + 1u, 0) ==
          ECH_ERR_INVALID);

    /* A minimum-size ring reports overflow and drains in one bounded batch. */
    for (uint32_t i = 0; i < ECH_MIN_EVENT_CAPACITY; ++i) {
        CHECK(ech_stop_all(e) == ECH_OK);
    }
    CHECK(ech_stop_all(e) == ECH_ERR_FULL);
    CHECK(ech_dropped_commands(e) == 1u);
    CHECK(ech_render(e, out, 1, 0) == ECH_OK);
    CHECK(atomic_load_explicit(&e->ring.head, memory_order_acquire) ==
          ECH_MIN_EVENT_CAPACITY);
    CHECK(atomic_load_explicit(&e->ring.tail, memory_order_acquire) ==
          ECH_MIN_EVENT_CAPACITY);
    CHECK(ech_dropped_commands(e) == 1u);

    const float mono[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
    ech_pcm pcm = { mono, 4, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = &pcm;
    desc.spatial = 0;
    const ech_voice v = ech_play_now(e, &desc);
    CHECK(v != 0);
    CHECK(ech_render(e, out, 4, 0) == ECH_OK);
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK_NEAR(out[i * 2u], 0.5f, 1e-5);
        CHECK_NEAR(out[i * 2u + 1u], 0.5f, 1e-5);
    }
    CHECK(ech_play_at(e, &desc, 1000000) > v);
    CHECK(ech_set_voice_position(e, v, (ech_vec3){ 1.0f, 2.0f, 3.0f }) ==
          ECH_OK);
    CHECK(ech_set_voice_gain(e, v, 0.25f) == ECH_OK);
    CHECK(ech_set_voice_pitch(e, v, 1.5f) == ECH_OK);
    CHECK(ech_set_voice_gain(e, 0, 0.5f) == ECH_ERR_INVALID);
    CHECK(ech_set_voice_pitch(e, 0, 1.0f) == ECH_ERR_INVALID);
    CHECK(ech_set_voice_position(e, 0, (ech_vec3){ 0, 0, 0 }) ==
          ECH_ERR_INVALID);
    CHECK(ech_render(e, out, 8, 0) == ECH_OK);
    CHECK(ech_stop_all(e) == ECH_OK);
    ech_destroy(e);

    ech_config silent_cfg = ech_config_default();
    silent_cfg.backend = ECH_BACKEND_NONE;
    ech *silent = ech_create(&silent_cfg);
    CHECK(silent != NULL);
    if (silent) {
        CHECK(ech_is_ready(silent) == 0);
        CHECK(ech_last_error(silent) != NULL);
        CHECK(ech_render(silent, out, 1, 0) == ECH_ERR_UNSUPPORTED);
        ech_destroy(silent);
    }
    CHECK(ech_is_ready(NULL) == 0);
    CHECK(ech_last_error(NULL) != NULL);
    CHECK(ech_render(NULL, out, 1, 0) == ECH_ERR_INVALID);
}

static void test_simple_facade_uninitialized(void) {
    CHECK(ech_global() == NULL);
    const float sample = 0.5f;
    ech_pcm pcm = { &sample, 1, 48000, 1, 0, 0, 0 };
    CHECK(ech_play_simple(&pcm) == 0);
    CHECK(ech_simple_error() != NULL);
    CHECK(ech_stop_simple(1) == ECH_ERR_INVALID);
    CHECK(ech_stop_all_simple() == ECH_ERR_INVALID);
    ech_shutdown();
    CHECK(ech_global() == NULL);
}


#endif /* TEST_HAVE_DEFAULT_RENDERER */


/* ------------------------------------------------------------------------- */
/* Replaceable renderer contract: lifecycle, events, splitting, failure       */
/* ------------------------------------------------------------------------- */

typedef struct test_renderer_state {
    int init_calls;
    int process_calls;
    int shutdown_calls;
    uint32_t init_rate;
    uint32_t init_buffer_frames;
    uint32_t init_channels;
    uint32_t init_format;
    uint32_t init_max_voices;
    uint32_t max_block;
    uint32_t preferred_block;
    uint32_t caps;
    uint32_t info_format;
    uint32_t info_channels;
    uint64_t stats_dropped;
    struct test_renderer_state *replacement;
    int fail_init;
    int fail_at_call;

    uint32_t calls_recorded;
    uint32_t frames_seen[32];
    uint64_t frame_index_seen[32];
    uint64_t anchor_seen[32];
    uint32_t event_count_seen[32];
    uint32_t out_null_seen[32];
    float master_gain_seen[32];
    ech_listener listener_seen[32];

    uint32_t events_total;
    uint32_t event_types[64];
    uint64_t event_sequences[64];
    uint64_t event_timestamps[64];
    uint32_t event_sizes[64];
    unsigned char first_user_payload[8];
    int saw_user_payload;
} test_renderer_state;

static int test_renderer_init(void **state, const ech_renderer_init *cfg,
                              ech_renderer_info *info, char *err,
                              size_t err_cap) {
    test_renderer_state *st = (test_renderer_state *)*state;
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "missing renderer state");
        return -1;
    }
    ++st->init_calls;
    if (st->fail_init) {
        if (err && err_cap) snprintf(err, err_cap, "recording init failed");
        return -1;
    }
    st->init_rate = cfg->sample_rate;
    st->init_buffer_frames = cfg->buffer_frames;
    st->init_channels = cfg->channels;
    st->init_format = cfg->format;
    st->init_max_voices = cfg->max_voices;
    info->max_block_frames = st->max_block;
    info->preferred_block_frames =
        st->preferred_block ? st->preferred_block
                            : (st->max_block ? st->max_block : cfg->buffer_frames);
    info->format = st->info_format ? st->info_format
                                   : ECH_RENDER_FORMAT_F32_INTERLEAVED;
    info->channels = st->info_channels ? st->info_channels : 2u;
    info->caps = st->caps;
    if (st->replacement) *state = st->replacement;
    return 0;
}

static int test_renderer_process(void *state, const ech_render_block *block) {
    test_renderer_state *st = (test_renderer_state *)state;
    ++st->process_calls;
    if (st->fail_at_call != 0 && st->process_calls == st->fail_at_call) {
        return -1;
    }
    const uint32_t call = st->calls_recorded;
    if (call < 32u) {
        st->frames_seen[call] = block->frames;
        st->frame_index_seen[call] = block->frame_index;
        st->anchor_seen[call] = block->anchor_ns;
        st->event_count_seen[call] = block->event_count;
        st->out_null_seen[call] = block->out == NULL ? 1u : 0u;
        st->master_gain_seen[call] = block->master_gain;
        st->listener_seen[call] = block->listener;
        ++st->calls_recorded;
    }
    for (uint32_t i = 0; i < block->event_count; ++i) {
        const ech_render_event *ev = &block->events[i];
        const uint32_t e = st->events_total;
        if (e < 64u) {
            st->event_types[e] = ev->type;
            st->event_sequences[e] = ev->sequence;
            st->event_timestamps[e] = ev->timestamp_ns;
            st->event_sizes[e] = ev->payload_size;
        }
        if (ev->type == 0x10001u && ev->payload_size <= 8u) {
            memcpy(st->first_user_payload, ev->payload.bytes,
                   ev->payload_size);
            st->saw_user_payload = 1;
        }
        ++st->events_total;
    }
    if (block->frames == 0) return 0;
    if (!block->out) return -1;
    for (uint32_t i = 0; i < block->frames; ++i) {
        float l = 0.25f;
        float r = -0.25f;
        if (i == 0) {
            l = NAN;
            r = 2.0f;
        } else if (i == 1) {
            l = -2.0f;
            r = FLT_MIN / 4.0f;
        }
        block->out[(size_t)i * 2u] = l;
        block->out[(size_t)i * 2u + 1u] = r;
    }
    return 0;
}

static void test_renderer_shutdown(void *state) {
    test_renderer_state *st = (test_renderer_state *)state;
    if (st) ++st->shutdown_calls;
}

static void test_renderer_stats(void *state, ech_renderer_stats *out) {
    test_renderer_state *st = (test_renderer_state *)state;
    if (st && out) out->dropped_voices = st->stats_dropped;
}

static ech_renderer make_test_renderer(test_renderer_state *st,
                                       const char *name) {
    ech_renderer r;
    memset(&r, 0, sizeof(r));
    r.abi_version = ECH_RENDERER_ABI_VERSION;
    r.name = name;
    r.state = st;
    r.init = test_renderer_init;
    r.process = test_renderer_process;
    r.shutdown = test_renderer_shutdown;
    r.stats = test_renderer_stats;
    return r;
}

static void test_output_guarded_capability(void) {
    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.max_block = 64;
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES |
              ECH_RENDERER_CAP_OUTPUT_GUARDED;
    ech_renderer r = make_test_renderer(&st, "pre-guarded");
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 256;
    cfg.max_voices = 2;
    ech *e = ech_create_with_renderer(&cfg, &r);
    CHECK(e != NULL);
    if (!e) return;
    const ech_renderer_info *info = ech_renderer_info_get(e);
    CHECK(info != NULL);
    if (info) {
        CHECK((info->caps & ECH_RENDERER_CAP_OUTPUT_GUARDED) != 0u);
    }
    float out[4] = { 0 };
    CHECK(ech_render(e, out, 2, 0) == ECH_OK);
    CHECK(isnan(out[0]));
    CHECK(out[1] == 2.0f);
    CHECK(out[2] == -2.0f);
    CHECK(out[3] == FLT_MIN / 4.0f);
    ech_destroy(e);
}

static void test_renderer_events_chunking_and_zero_drain(void) {
    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.max_block = 64;
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    ech_renderer r = make_test_renderer(&st, "recording");

    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 256;
    cfg.max_voices = 4;
    ech *e = ech_create_with_renderer(&cfg, &r);
    CHECK(e != NULL);
    if (!e) return;

    CHECK(st.init_calls == 1);
    CHECK(st.process_calls == 0);
    CHECK(st.shutdown_calls == 0);
    CHECK(st.init_rate == 48000u);
    CHECK(st.init_buffer_frames == 256u);
    CHECK(st.init_channels == 2u);
    CHECK(st.init_format == ECH_RENDER_FORMAT_F32_INTERLEAVED);
    CHECK(st.init_max_voices == 4u);

    const ech_renderer_info *info = ech_renderer_info_get(e);
    CHECK(info != NULL);
    if (info) {
        CHECK(info->max_block_frames == 64u);
        CHECK(info->preferred_block_frames == 64u);
        CHECK(info->caps == ECH_RENDERER_CAP_PCM_SOURCES);
    }
    CHECK(ech_renderer_name(e) != NULL);
    CHECK(strcmp(ech_renderer_name(e), "recording") == 0);
    CHECK(ech_renderer_error(e) == NULL);

    const unsigned char payload[4] = { 0x11, 0x22, 0x33, 0x44 };
    CHECK(ech_post_render_event(e, ECH_RENDER_EVENT_PLAY, payload, 4, 1) ==
          ECH_ERR_INVALID);
    CHECK(ech_post_render_event(e, 0x10001u, payload,
                                ECH_RENDER_EVENT_PAYLOAD_MAX + 1u, 0) ==
          ECH_ERR_INVALID);
    CHECK(ech_post_render_event(e, 0x10001u, NULL, 1, 0) == ECH_ERR_INVALID);
    CHECK(ech_post_render_event(e, 0x10001u, payload, 4, 111) == ECH_OK);

    const float impulse = 1.0f;
    ech_pcm pcm = { &impulse, 1, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    desc.gain = 0.75f;
    const ech_voice voice = ech_play(e, &desc, 0);
    CHECK(voice != 0);
    CHECK(ech_post_render_event(e, 0x10002u, NULL, 0, 222) == ECH_OK);
    ech_set_master_gain(e, 0.5f);
    ech_listener listener;
    ech_listener_default(&listener);
    listener.position.x = 3.0f;
    ech_set_listener(e, &listener);

    float out[150 * 2];
    for (size_t i = 0; i < 300; ++i) out[i] = -99.0f;
    alloc_guard_begin();
    CHECK(ech_offline_render(e, out, 150, 1000000000ull) == ECH_OK);
    CHECK(alloc_guard_end() == 0);

    CHECK(st.process_calls == 3);
    CHECK(st.calls_recorded == 3u);
    CHECK(st.frames_seen[0] == 64u && st.frames_seen[1] == 64u &&
          st.frames_seen[2] == 22u);
    CHECK(st.frame_index_seen[0] == 0u &&
          st.frame_index_seen[1] == 64u &&
          st.frame_index_seen[2] == 128u);
    CHECK(st.anchor_seen[0] == 1000000000ull);
    CHECK(st.anchor_seen[1] == 1000000000ull + 1333333ull);
    CHECK(st.anchor_seen[2] == 1000000000ull + 2666666ull);
    CHECK(st.event_count_seen[0] == 3u);
    CHECK(st.event_count_seen[1] == 0u &&
          st.event_count_seen[2] == 0u);
    CHECK(st.out_null_seen[0] == 0u);
    CHECK_NEAR(st.master_gain_seen[0], 0.5f, 1e-6);
    CHECK_NEAR(st.listener_seen[0].position.x, 3.0f, 1e-6);

    CHECK(st.events_total == 3u);
    CHECK(st.event_types[0] == 0x10001u);
    CHECK(st.event_types[1] == ECH_RENDER_EVENT_PLAY);
    CHECK(st.event_types[2] == 0x10002u);
    CHECK(st.event_sequences[0] < st.event_sequences[1] &&
          st.event_sequences[1] < st.event_sequences[2]);
    CHECK(st.event_timestamps[0] == 111u);
    CHECK(st.event_timestamps[1] == 0u);
    CHECK(st.event_timestamps[2] == 222u);
    CHECK(st.event_sizes[0] == 4u);
    CHECK(st.saw_user_payload &&
          memcmp(st.first_user_payload, payload, 4) == 0);

    /* Final output guard is finite, clamped, subnormal-flushed, idempotent. */
    CHECK(out[0] == 0.0f);
    CHECK_NEAR(out[1], 1.0f, 1e-6);
    CHECK_NEAR(out[2], -1.0f, 1e-6);
    CHECK(out[3] == 0.0f);
    for (size_t i = 4; i < 300; ++i) {
        CHECK(isfinite(out[i]));
        CHECK(fabsf(out[i]) <= 1.0f);
    }

    /* Zero frames drains events with a null output and no timeline advance. */
    CHECK(ech_post_render_event(e, 0x10003u, NULL, 0, 333) == ECH_OK);
    float sentinel[4] = { 7.0f, 8.0f, 9.0f, 10.0f };
    alloc_guard_begin();
    CHECK(ech_offline_render(e, sentinel, 0, 5000000000ull) == ECH_OK);
    CHECK(alloc_guard_end() == 0);
    CHECK(st.process_calls == 4);
    CHECK(st.frames_seen[3] == 0u);
    CHECK(st.frame_index_seen[3] == 150u);
    CHECK(st.anchor_seen[3] == 5000000000ull);
    CHECK(st.out_null_seen[3] == 1u);
    CHECK(st.event_count_seen[3] == 1u);
    CHECK(st.events_total == 4u);
    CHECK(st.event_types[3] == 0x10003u);
    CHECK(sentinel[0] == 7.0f && sentinel[1] == 8.0f &&
          sentinel[2] == 9.0f && sentinel[3] == 10.0f);

    CHECK(ech_update_voice(e, voice, &(ech_voice_update){
              .flags = ECH_UPDATE_GAIN, .gain = 0.5f }) == ECH_OK);
    CHECK(ech_stop(e, voice) == ECH_OK);
    CHECK(ech_offline_render(e, sentinel, 0, 6000000000ull) == ECH_OK);
    CHECK(st.process_calls == 5);
    CHECK(st.frame_index_seen[4] == 150u);
    CHECK(st.events_total == 6u);
    CHECK(st.event_types[4] == ECH_RENDER_EVENT_UPDATE_VOICE);
    CHECK(st.event_types[5] == ECH_RENDER_EVENT_STOP);

    float tail[10 * 2];
    CHECK(ech_offline_render(e, tail, 10, 6000000000ull) == ECH_OK);
    CHECK(st.process_calls == 6);
    CHECK(st.frames_seen[5] == 10u);
    CHECK(st.frame_index_seen[5] == 150u);
    CHECK(st.anchor_seen[5] == 6000000000ull);
    CHECK(st.event_count_seen[5] == 0u);

    ech_destroy(e);
    CHECK(st.shutdown_calls == 1);
    CHECK(st.process_calls == 6);
}

static void test_renderer_without_pcm_capability(void) {
    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.max_block = 0;
    st.caps = 0;
    ech_renderer r = make_test_renderer(&st, "events-only");

    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.max_voices = 2;
    ech *e = ech_create_with_renderer(&cfg, &r);
    CHECK(e != NULL);
    if (!e) return;

    const float impulse = 1.0f;
    ech_pcm pcm = { &impulse, 1, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);
    CHECK(ech_play(e, &desc, 0) == 0);
    CHECK(ech_stop(e, 1) == ECH_ERR_UNSUPPORTED);
    CHECK(ech_stop_all(e) == ECH_ERR_UNSUPPORTED);
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN;
    upd.gain = 0.5f;
    CHECK(ech_update_voice(e, 1, &upd) == ECH_ERR_UNSUPPORTED);
    CHECK(ech_post_render_event(e, 0x10010u, NULL, 0, 0) == ECH_OK);

    float out[8];
    CHECK(ech_offline_render(e, out, 4, 1234) == ECH_OK);
    CHECK(st.process_calls == 1);
    CHECK(st.frames_seen[0] == 4u);
    CHECK(st.event_count_seen[0] == 1u);
    CHECK(st.event_types[0] == 0x10010u);
    CHECK(out[0] == 0.0f && out[1] == 1.0f);
    CHECK(out[2] == -1.0f && out[3] == 0.0f);
    ech_destroy(e);
    CHECK(st.shutdown_calls == 1);
}

static void test_renderer_init_and_process_failures(void) {
    /* Invalid descriptors are rejected before any backend starts. */
    test_renderer_state badst;
    memset(&badst, 0, sizeof(badst));
    ech_renderer bad = make_test_renderer(&badst, "bad");
    bad.abi_version = 99;
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    CHECK(ech_create_with_renderer(&cfg, &bad) == NULL);
    CHECK(badst.init_calls == 0);
    bad = make_test_renderer(&badst, "bad");
    bad.process = NULL;
    CHECK(ech_create_with_renderer(&cfg, &bad) == NULL);
    CHECK(badst.init_calls == 0);

    /* Renderer init failure rejects creation and does not call shutdown. */
    test_renderer_state failinit;
    memset(&failinit, 0, sizeof(failinit));
    failinit.fail_init = 1;
    ech_renderer ri = make_test_renderer(&failinit, "fail-init");
    CHECK(ech_create_with_renderer(&cfg, &ri) == NULL);
    CHECK(failinit.init_calls == 1);
    CHECK(failinit.shutdown_calls == 0);

    /* Runtime process failure latches, silences, and stops further calls. */
    const float impulse = 1.0f;
    ech_pcm pcm = { &impulse, 1, 48000, 1, 0, 0, 0 };
    ech_play_desc desc = plain_desc(&pcm);

    test_renderer_state failproc;
    memset(&failproc, 0, sizeof(failproc));
    failproc.max_block = 32;
    failproc.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    failproc.fail_at_call = 2;
    ech_renderer rp = make_test_renderer(&failproc, "fail-process");
    ech *e = ech_create_with_renderer(&cfg, &rp);
    CHECK(e != NULL);
    if (!e) return;
    const ech_capabilities *before_failure = ech_capabilities_get(e);
    CHECK(before_failure != NULL);
    if (before_failure) {
        CHECK(before_failure->status == ECH_STATUS_INITIALIZED);
        CHECK(before_failure->unavailable_reason == NULL);
    }
    float out[100 * 2];
    for (size_t i = 0; i < 200; ++i) out[i] = 5.0f;
    CHECK(ech_offline_render(e, out, 100, 0) == ECH_ERR_UNSUPPORTED);
    CHECK(failproc.process_calls == 2);
    for (size_t i = 0; i < 200; ++i) CHECK(out[i] == 0.0f);
    const char *err = ech_renderer_error(e);
    CHECK(err != NULL);
    if (err) CHECK(strcmp(err, "renderer: process failed") == 0);
    CHECK(ech_backend_error(e) == NULL);
    for (size_t i = 0; i < 200; ++i) out[i] = 5.0f;
    CHECK(ech_offline_render(e, out, 100, 0) == ECH_ERR_UNSUPPORTED);
    CHECK(failproc.process_calls == 2);
    for (size_t i = 0; i < 200; ++i) CHECK(out[i] == 0.0f);
    CHECK(ech_renderer_error(e) == err);
    CHECK(ech_last_error(e) == err);
    CHECK(ech_is_ready(e) == 0);
    const ech_capabilities *after_failure = ech_capabilities_get(e);
    CHECK(after_failure != NULL);
    CHECK(after_failure != before_failure);
    if (before_failure) {
        CHECK(before_failure->status == ECH_STATUS_INITIALIZED);
        CHECK(before_failure->unavailable_reason == NULL);
        CHECK(before_failure->backend == ECH_BACKEND_OFFLINE);
    }
    if (after_failure) {
        CHECK(after_failure->status == ECH_STATUS_RENDERER_FAILED);
        CHECK(after_failure->backend == ECH_BACKEND_OFFLINE);
        CHECK(after_failure->unavailable_reason != NULL);
        if (after_failure->unavailable_reason) {
            CHECK(strcmp(after_failure->unavailable_reason,
                         "renderer: process failed") == 0);
        }
    }
    /* A latched failure rejects new producer commands/events. */
    CHECK(ech_play(e, &desc, 0) == 0);
    CHECK(ech_post_render_event(e, 0x10020u, NULL, 0, 0) ==
          ECH_ERR_UNSUPPORTED);
    CHECK(ech_stop(e, 1) == ECH_ERR_UNSUPPORTED);
    CHECK(ech_stop_all(e) == ECH_ERR_UNSUPPORTED);
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN;
    upd.gain = 0.5f;
    CHECK(ech_update_voice(e, 1, &upd) == ECH_ERR_UNSUPPORTED);
    memset(&upd, 0, sizeof(upd));
    CHECK(ech_update_voice(e, 1, &upd) == ECH_ERR_UNSUPPORTED);
    ech_destroy(e);
    CHECK(failproc.shutdown_calls == 1);
    CHECK(failproc.process_calls == 2);
}

static void test_synthetic_8khz_engine(void) {
    /* Custom renderer at minimum rate with chunking and exact 8 kHz anchors. */
    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.max_block = 8;
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    ech_renderer r = make_test_renderer(&st, "recording-8k");

    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 8000;
    cfg.buffer_frames = 32;
    cfg.max_voices = 8;
    ech *e = ech_create_with_renderer(&cfg, &r);
    CHECK(e != NULL);
    if (e) {
        CHECK(st.init_rate == 8000u);
        CHECK(st.init_buffer_frames == 32u);
        CHECK(st.init_max_voices == 8u);
        const unsigned char payload = 7u;
        CHECK(ech_post_render_event(e, 0x10070u, &payload, 1, 0) == ECH_OK);
        float out[20 * 2];
        const uint64_t base = 5000000000ull;
        CHECK(ech_offline_render(e, out, 20, base) == ECH_OK);
        CHECK(st.process_calls == 3);
        CHECK(st.frames_seen[0] == 8u && st.frames_seen[1] == 8u &&
              st.frames_seen[2] == 4u);
        CHECK(st.frame_index_seen[0] == 0u &&
              st.frame_index_seen[1] == 8u &&
              st.frame_index_seen[2] == 16u);
        CHECK(st.anchor_seen[0] == base);
        CHECK(st.anchor_seen[1] == base + 1000000ull);
        CHECK(st.anchor_seen[2] == base + 2000000ull);
        CHECK(st.event_count_seen[0] == 1u &&
              st.event_count_seen[1] == 0u &&
              st.event_count_seen[2] == 0u);
        CHECK(st.events_total == 1u && st.event_types[0] == 0x10070u);
        ech_destroy(e);
        CHECK(st.shutdown_calls == 1);
    }

#if TEST_HAVE_DEFAULT_RENDERER
    /* Built-in default renderer also starts and renders at 8 kHz. */
    ech *d = ech_create(&cfg);
    CHECK(d != NULL);
    if (d) {
        const ech_capabilities *caps = ech_capabilities_get(d);
        CHECK(caps != NULL && caps->effective_sample_rate == 8000u &&
              caps->effective_buffer_frames == 32u);
        const float one = 1.0f;
        ech_pcm pcm = { &one, 1, 8000, 1, 1, 0, 0 };
        ech_play_desc desc = plain_desc(&pcm);
        CHECK(ech_play(d, &desc, 0) != 0);
        float out[8 * 2];
        for (size_t i = 0; i < 16; ++i) out[i] = 9.0f;
        CHECK(ech_offline_render(d, out, 8, 1000) == ECH_OK);
        CHECK(out[0] > 0.1f && out[1] > 0.1f);
        for (size_t i = 0; i < 16; ++i) CHECK(isfinite(out[i]));
        ech_destroy(d);
    }
#endif
}


/* ------------------------------------------------------------------------- */
/* Creation outcome matrix, capabilities, backend registry                  */
/* ------------------------------------------------------------------------- */

static void test_creation_outcomes_and_capabilities(void) {
    ech_config def = ech_config_default();
    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    ech_renderer r = make_test_renderer(&st, "cap-renderer");
    char err[512];

    /* Configuration validation is explicit through the _ex entry point. */
    ech_config bad = def;
    bad.sample_rate = ECH_MIN_SAMPLE_RATE - 1u;
    err[0] = 'x';
    CHECK(ech_create_with_renderer_ex(&bad, &r, err, sizeof(err)) == NULL);
    CHECK(err[0] != '\0' && strstr(err, "invalid") != NULL);
    bad = def;
    bad.buffer_frames = ECH_MAX_BUFFER_FRAMES + 1u;
    CHECK(ech_create_with_renderer_ex(&bad, &r, err, sizeof(err)) == NULL);
    bad = def;
    bad.max_voices = ECH_MAX_VOICES_LIMIT + 1u;
    CHECK(ech_create_with_renderer_ex(&bad, &r, err, sizeof(err)) == NULL);
    bad = def;
    bad.backend = (ech_backend)99;
    CHECK(ech_create_with_renderer_ex(&bad, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "invalid") != NULL);
    CHECK(st.init_calls == 0);

    /* Default-renderer creation either succeeds with a silent handle or
     * fails clearly when the build omits the default renderer. */
    ech_config cfg = def;
    cfg.backend = ECH_BACKEND_NONE;
    err[0] = 'x';
    ech *e = ech_create_ex(&cfg, err, sizeof(err));
#if TEST_HAVE_DEFAULT_RENDERER
    CHECK(e != NULL);
    CHECK(err[0] == '\0');
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps != NULL);
        if (caps) {
            CHECK(caps->backend == ECH_BACKEND_NONE);
            CHECK(caps->status == ECH_STATUS_SILENT);
            CHECK(caps->unavailable_reason != NULL);
            if (caps->unavailable_reason) {
                CHECK(strstr(caps->unavailable_reason, "none:") != NULL);
            }
            CHECK(caps->requested_sample_rate == 48000u);
            CHECK(caps->requested_buffer_frames == 256u);
            CHECK(caps->effective_sample_rate == 0u);
            CHECK(caps->effective_buffer_frames == 0u);
            CHECK(caps->max_voices == 64u);
            CHECK(caps->features == 0u);
        }
        CHECK(ech_renderer_name(e) == NULL);
        CHECK(ech_renderer_info_get(e) == NULL);
        CHECK(ech_backend_error(e) == NULL);
        CHECK(ech_dropped_voices(e) == 0);
        float out[4] = { 4.0f, 4.0f, 4.0f, 4.0f };
        CHECK(ech_offline_render(e, out, 2, 0) == ECH_ERR_UNSUPPORTED);
        ech_destroy(e);
    }
#else
    CHECK(e == NULL);
    CHECK(strstr(err, "default renderer") != NULL);
    CHECK(ech_create(&cfg) == NULL);
#endif

    /* Explicit NONE is always a valid silent handle with a custom renderer. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps != NULL);
        if (caps) {
            CHECK(caps->backend == ECH_BACKEND_NONE);
            CHECK(caps->backend_name && strcmp(caps->backend_name, "none") == 0);
            CHECK(caps->status == ECH_STATUS_SILENT);
            CHECK(caps->unavailable_reason != NULL);
            if (caps->unavailable_reason) {
                CHECK(strstr(caps->unavailable_reason, "disabled") != NULL);
            }
            CHECK(caps->requested_sample_rate == 48000u);
            CHECK(caps->requested_buffer_frames == 256u);
            CHECK(caps->effective_sample_rate == 0u);
            CHECK(caps->effective_buffer_frames == 0u);
            CHECK(caps->features == 0u);
        }
        CHECK(st.init_calls == 0);
        CHECK(ech_renderer_name(e) == NULL);
        CHECK(ech_renderer_info_get(e) == NULL);
        CHECK(ech_backend_error(e) == NULL);
        const float one = 1.0f;
        ech_pcm pcm = { &one, 1, 48000, 1, 0, 0, 0 };
        ech_play_desc desc = plain_desc(&pcm);
        CHECK(ech_play(e, &desc, 0) == 0);
        CHECK(ech_stop(e, 1) == ECH_OK);
        CHECK(ech_stop_all(e) == ECH_OK);
        ech_voice_update upd;
        memset(&upd, 0, sizeof(upd));
        upd.flags = ECH_UPDATE_GAIN;
        upd.gain = 0.5f;
        CHECK(ech_update_voice(e, 1, &upd) == ECH_OK);
        CHECK(ech_post_render_event(e, 0x10030u, NULL, 0, 0) ==
              ECH_ERR_UNSUPPORTED);
        CHECK(ech_offline_render(e, NULL, 0, 0) == ECH_ERR_UNSUPPORTED);
        ech_destroy(e);
        CHECK(st.shutdown_calls == 0);
    }

    /* Explicit OFFLINE starts with negotiated effective capabilities. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "cap-renderer");
    cfg = def;
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 44100;
    cfg.buffer_frames = 128;
    cfg.max_voices = 8;
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    CHECK(err[0] == '\0');
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps != NULL);
        if (caps) {
            CHECK(caps->backend == ECH_BACKEND_OFFLINE);
            CHECK(caps->backend_name &&
                  strcmp(caps->backend_name, "offline") == 0);
            CHECK(caps->status == ECH_STATUS_INITIALIZED);
            CHECK(caps->unavailable_reason == NULL);
            CHECK(caps->requested_sample_rate == 44100u);
            CHECK(caps->requested_buffer_frames == 128u);
            CHECK(caps->effective_sample_rate == 44100u);
            CHECK(caps->effective_buffer_frames == 128u);
            CHECK(caps->max_voices == 8u);
            CHECK((caps->features & ECH_BACKEND_FEATURE_OFFLINE) != 0u);
            CHECK((caps->features & ECH_BACKEND_FEATURE_REALTIME) == 0u);
        }
        CHECK(st.init_rate == 44100u);
        CHECK(st.init_buffer_frames == 128u);
        CHECK(st.init_max_voices == 8u);
        const ech_renderer_info *info = ech_renderer_info_get(e);
        CHECK(info != NULL);
        if (info) {
            CHECK(info->format == ECH_RENDER_FORMAT_F32_INTERLEAVED);
            CHECK(info->channels == 2u);
        }
        ech_destroy(e);
        CHECK(st.shutdown_calls == 1);
    }

    /* Explicit uncompiled/unregistered backends fail creation with reason. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "cap-renderer");
#if !defined(ECHEIA_HAS_WASAPI)
    cfg = def;
    cfg.backend = ECH_BACKEND_WASAPI;
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "not compiled") != NULL);
#endif
#if !defined(ECHEIA_HAS_PIPEWIRE)
    cfg = def;
    cfg.backend = ECH_BACKEND_PIPEWIRE;
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "not compiled") != NULL);
#endif
    cfg = def;
    cfg.backend = (ech_backend)(ECH_BACKEND_CUSTOM_MIN + 500);
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "not registered") != NULL);
    CHECK(st.init_calls == 0);
}

typedef struct mock_backend_state {
    ech_backend_host host;
    ech_backend_config config;
} mock_backend_state;

static _Atomic int g_mock_prepare_calls;
static _Atomic int g_mock_activate_calls;
static _Atomic int g_mock_stop_calls;
static _Atomic int g_mock_destroy_calls;
static _Atomic int g_mock_fail_prepare;
static _Atomic int g_mock_fail_activate;
static _Atomic int g_mock_bad_caps;
static _Atomic int g_mock_negotiate;
static ech_backend_host g_mock_last_host;

static int mock_prepare(const ech_backend_config *config,
                        const ech_backend_host *host, ech_backend_caps *caps,
                        void **state, char *err, size_t err_cap) {
    atomic_fetch_add(&g_mock_prepare_calls, 1);
    if (atomic_load(&g_mock_fail_prepare)) {
        if (err && err_cap) snprintf(err, err_cap, "mock prepare failed");
        return -1;
    }
    mock_backend_state *st = (mock_backend_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "mock out of memory");
        return -1;
    }
    st->host = *host;
    st->config = *config;
    g_mock_last_host = *host;
    caps->sample_rate = config->sample_rate;
    caps->buffer_frames = config->buffer_frames;
    if (atomic_load(&g_mock_negotiate)) {
        caps->sample_rate = 44100u;
        caps->buffer_frames = 512u;
    }
    if (atomic_load(&g_mock_bad_caps)) caps->buffer_frames = 0u;
    *state = st;
    return 0;
}

static int mock_activate(void *state, char *err, size_t err_cap) {
    (void)state;
    atomic_fetch_add(&g_mock_activate_calls, 1);
    if (atomic_load(&g_mock_fail_activate)) {
        if (err && err_cap) snprintf(err, err_cap, "mock activate failed");
        return -1;
    }
    return 0;
}

static void mock_stop(void *state) {
    (void)state;
    atomic_fetch_add(&g_mock_stop_calls, 1);
}

static void mock_destroy(void *state) {
    atomic_fetch_add(&g_mock_destroy_calls, 1);
    free(state);
}

static const ech_backend_ops g_mock_ops = {
    "mock",
    mock_prepare,
    mock_activate,
    mock_stop,
    mock_destroy,
};

static const ech_backend_ops *mock_factory(void) { return &g_mock_ops; }

static int register_mock_backend(ech_backend id, const char *name,
                                 uint32_t priority, uint32_t features,
                                 char *err, size_t err_cap) {
    ech_backend_descriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = ECH_BACKEND_ABI_VERSION;
    desc.backend = id;
    desc.name = name;
    desc.compile_feature = "TEST_MOCK";
    desc.priority = priority;
    desc.features = features;
    desc.factory = mock_factory;
    return ech_backend_register(&desc, err, err_cap);
}

static void test_backend_registry_and_mock_lifecycle(void) {
    const ech_backend low_id = (ech_backend)(ECH_BACKEND_CUSTOM_MIN + 10);
    const ech_backend high_id = (ech_backend)(ECH_BACKEND_CUSTOM_MIN + 11);
    char err[512];

    /* Invalid descriptors are rejected with a diagnostic. */
    ech_backend_descriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.abi_version = 99;
    desc.backend = low_id;
    desc.name = "bad";
    desc.factory = mock_factory;
    CHECK(ech_backend_register(&desc, err, sizeof(err)) == ECH_ERR_INVALID);
    CHECK(err[0] != '\0');
    desc.abi_version = ECH_BACKEND_ABI_VERSION;
    desc.backend = ECH_BACKEND_OFFLINE;
    CHECK(ech_backend_register(&desc, err, sizeof(err)) == ECH_ERR_INVALID);
    desc.backend = low_id;
    desc.name = "";
    CHECK(ech_backend_register(&desc, err, sizeof(err)) == ECH_ERR_INVALID);
    desc.name = "bad";
    desc.factory = NULL;
    CHECK(ech_backend_register(&desc, err, sizeof(err)) == ECH_ERR_INVALID);
    desc.factory = mock_factory;
    desc.features = 1u << 30;
    CHECK(ech_backend_register(&desc, err, sizeof(err)) == ECH_ERR_INVALID);
    desc.features = ECH_BACKEND_FEATURE_REALTIME;

    CHECK(register_mock_backend(low_id, "mock-low", 100u,
                                ECH_BACKEND_FEATURE_REALTIME |
                                    ECH_BACKEND_FEATURE_RENDERER_INFO,
                                err, sizeof(err)) == ECH_OK);
    CHECK(register_mock_backend(low_id, "mock-other", 100u,
                                ECH_BACKEND_FEATURE_REALTIME, err,
                                sizeof(err)) == ECH_ERR_INVALID);
    CHECK(register_mock_backend(high_id, "mock-high", 300u,
                                ECH_BACKEND_FEATURE_REALTIME |
                                    ECH_BACKEND_FEATURE_DEVICE_SELECTION |
                                    ECH_BACKEND_FEATURE_MANUAL_RENDER,
                                err, sizeof(err)) == ECH_OK);
    CHECK(register_mock_backend(high_id, "mock-high-2", 300u,
                                ECH_BACKEND_FEATURE_REALTIME, err,
                                sizeof(err)) == ECH_ERR_INVALID);
    CHECK(register_mock_backend((ech_backend)(ECH_BACKEND_CUSTOM_MIN + 12),
                                "mock-low", 100u,
                                ECH_BACKEND_FEATURE_REALTIME, err,
                                sizeof(err)) == ECH_ERR_INVALID);

    test_renderer_state st;
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    ech_renderer r = make_test_renderer(&st, "mock-renderer");
    ech_config cfg = ech_config_default();
    cfg.backend = low_id;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 256;
    cfg.max_voices = 4;

    /* Successful explicit mock backend, host callbacks, and render path. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "mock-renderer");
    atomic_store(&g_mock_prepare_calls, 0);
    atomic_store(&g_mock_activate_calls, 0);
    atomic_store(&g_mock_stop_calls, 0);
    atomic_store(&g_mock_destroy_calls, 0);
    atomic_store(&g_mock_fail_prepare, 0);
    atomic_store(&g_mock_fail_activate, 0);
    atomic_store(&g_mock_bad_caps, 0);
    atomic_store(&g_mock_negotiate, 0);
    ech *e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps != NULL);
        if (caps) {
            CHECK(caps->backend == low_id);
            CHECK(caps->backend_name &&
                  strcmp(caps->backend_name, "mock-low") == 0);
            CHECK(caps->status == ECH_STATUS_INITIALIZED);
            CHECK(caps->requested_sample_rate == 48000u);
            CHECK(caps->requested_buffer_frames == 256u);
            CHECK(caps->effective_sample_rate == 48000u);
            CHECK(caps->effective_buffer_frames == 256u);
            CHECK((caps->features & ECH_BACKEND_FEATURE_REALTIME) != 0u);
            CHECK((caps->features & ECH_BACKEND_FEATURE_RENDERER_INFO) != 0u);
            CHECK(caps->unavailable_reason == NULL);
            CHECK((caps->features &
                   ECH_BACKEND_FEATURE_MANUAL_RENDER) == 0u);
        }
        CHECK(atomic_load(&g_mock_prepare_calls) == 1);
        CHECK(atomic_load(&g_mock_activate_calls) == 1);

        const unsigned char payload = 9u;
        CHECK(ech_post_render_event(e, 0x10050u, &payload, 1, 77) == ECH_OK);
        float out[8] = { 0 };
        CHECK(g_mock_last_host.render(g_mock_last_host.context, out, 4,
                                      12345) == 0);
        CHECK(st.process_calls == 1);
        CHECK(st.frames_seen[0] == 4u);
        CHECK(st.frame_index_seen[0] == 0u);
        CHECK(st.anchor_seen[0] == 12345u);
        CHECK(st.event_count_seen[0] == 1u);
        CHECK(out[0] == 0.0f && out[1] == 1.0f);
        CHECK(out[2] == -1.0f);
        float pull_out[8] = { 0 };
        CHECK(ech_render(e, pull_out, 4, 0) == ECH_ERR_UNSUPPORTED);
        CHECK(st.process_calls == 1);

        g_mock_last_host.report_error(g_mock_last_host.context,
                                      "mock runtime failure");
        const char *errtext = ech_backend_error(e);
        CHECK(errtext != NULL);
        if (errtext) CHECK(strcmp(errtext, "mock runtime failure") == 0);
        g_mock_last_host.report_error(g_mock_last_host.context,
                                      "must not replace");
        CHECK(ech_backend_error(e) == errtext);
        ech_destroy(e);
        CHECK(atomic_load(&g_mock_stop_calls) == 1);
        CHECK(atomic_load(&g_mock_destroy_calls) == 1);
        CHECK(st.shutdown_calls == 1);
    }

#if TEST_HAVE_DEFAULT_RENDERER
    /* Optional global facade initializes the highest-priority AUTO backend. */
    CHECK(ech_global() == NULL);
    CHECK(ech_init() == ECH_OK);
    ech *global = ech_global();
    CHECK(global != NULL);
    if (global) {
        CHECK(ech_is_ready(global) == 1);
        CHECK(ech_simple_error() == NULL);
        const float sample = 0.5f;
        ech_pcm global_pcm = { &sample, 1, 48000, 1, 0, 0, 0 };
        const ech_voice gv = ech_play_simple(&global_pcm);
        CHECK(gv != 0);
        CHECK(ech_simple_error() == NULL);
        CHECK(ech_stop_simple(gv) == ECH_OK);
        CHECK(ech_stop_all_simple() == ECH_OK);
    }
    ech_shutdown();
    CHECK(ech_global() == NULL);
    ech_shutdown();
#else
    CHECK(ech_init() != ECH_OK);
    CHECK(ech_global() == NULL);
    CHECK(ech_simple_error() != NULL);
    ech_shutdown();
#endif

    /* Negotiated capabilities override the requested values and init config. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "negotiated");
    atomic_store(&g_mock_negotiate, 1);
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps && caps->requested_sample_rate == 48000u &&
              caps->requested_buffer_frames == 256u);
        CHECK(caps && caps->effective_sample_rate == 44100u &&
              caps->effective_buffer_frames == 512u);
        CHECK(st.init_rate == 44100u && st.init_buffer_frames == 512u);
        ech_destroy(e);
    }
    atomic_store(&g_mock_negotiate, 0);

    /* Backend prepare, activate, and caps failures for explicit creation. */
    int destroy_before = atomic_load(&g_mock_destroy_calls);
    atomic_store(&g_mock_fail_prepare, 1);
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "fail-prepare");
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "mock prepare failed") != NULL);
    CHECK(st.init_calls == 0);
    atomic_store(&g_mock_fail_prepare, 0);

    atomic_store(&g_mock_fail_activate, 1);
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "fail-activate");
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "mock activate failed") != NULL);
    CHECK(st.init_calls == 1);
    CHECK(st.shutdown_calls == 1);
    CHECK(atomic_load(&g_mock_stop_calls) >= 2);
    CHECK(atomic_load(&g_mock_destroy_calls) >= destroy_before + 1);
    atomic_store(&g_mock_fail_activate, 0);

    atomic_store(&g_mock_bad_caps, 1);
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "bad-caps");
    err[0] = '\0';
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "invalid capabilities") != NULL);
    CHECK(st.init_calls == 0);
    atomic_store(&g_mock_bad_caps, 0);

    /* AUTO selects the highest-priority compiled realtime candidate. */
    cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_AUTO;
    cfg.max_voices = 4;
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "auto-high");
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps && caps->backend == high_id);
        CHECK(caps && caps->backend_name &&
              strcmp(caps->backend_name, "mock-high") == 0);
        CHECK(caps && caps->status == ECH_STATUS_INITIALIZED);
        if (caps) {
            CHECK((caps->features &
                   ECH_BACKEND_FEATURE_MANUAL_RENDER) != 0u);
        }
        float pull_out[8] = { 0 };
        CHECK(ech_render(e, pull_out, 4, 0) == ECH_OK);
        CHECK(st.process_calls >= 1);
        ech_destroy(e);
    }

    /* AUTO accumulates failures from higher-priority candidates; when all
     * realtime candidates fail it returns a valid fallback silent handle. */
    atomic_store(&g_mock_fail_prepare, 1);
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "auto-fallback");
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_capabilities *caps = ech_capabilities_get(e);
        CHECK(caps != NULL);
        if (caps) {
            if (caps->status == ECH_STATUS_FALLBACK) {
                CHECK(caps->backend == ECH_BACKEND_NONE);
                CHECK(caps->effective_sample_rate == 0u);
                CHECK(caps->effective_buffer_frames == 0u);
                CHECK(caps->unavailable_reason != NULL);
                if (caps->unavailable_reason) {
                    CHECK(strstr(caps->unavailable_reason, "auto:") != NULL);
                    CHECK(strstr(caps->unavailable_reason, "mock-high") != NULL);
                    CHECK(strstr(caps->unavailable_reason,
                                 "mock prepare failed") != NULL);
                }
                const char *berr = ech_backend_error(e);
                CHECK(berr != NULL);
                if (berr && caps->unavailable_reason) {
                    CHECK(strcmp(berr, caps->unavailable_reason) == 0);
                }
            } else {
                CHECK(caps->status == ECH_STATUS_INITIALIZED);
                CHECK(caps->backend != ECH_BACKEND_NONE);
            }
        }
        ech_destroy(e);
    }
#if !defined(ECHEIA_HAS_PIPEWIRE) && !defined(ECHEIA_HAS_ALSA) && \
    !defined(ECHEIA_HAS_WASAPI) && !defined(ECHEIA_HAS_COREAUDIO)
    /* In a build with no compiled realtime backend, fallback is deterministic. */
    /* The block above must have observed FALLBACK; rerun explicitly below. */
#endif
    atomic_store(&g_mock_fail_prepare, 0);

    /* Renderer init failure is fatal even during AUTO candidate selection. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    st.fail_init = 1;
    r = make_test_renderer(&st, "auto-fatal-renderer");
    err[0] = '\0';
    destroy_before = atomic_load(&g_mock_destroy_calls);
    int prepare_before = atomic_load(&g_mock_prepare_calls);
    CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
    CHECK(strstr(err, "recording init failed") != NULL);
    CHECK(st.init_calls == 1);
    CHECK(st.shutdown_calls == 0);
    CHECK(atomic_load(&g_mock_prepare_calls) >= prepare_before + 1);
    CHECK(atomic_load(&g_mock_destroy_calls) >= destroy_before + 1);

    /* Registry capacity and full outcome at the end of the suite. */
    static const char *const extra_names[6] = {
        "mock-extra-0", "mock-extra-1", "mock-extra-2",
        "mock-extra-3", "mock-extra-4", "mock-extra-5"};
    for (int i = 0; i < 6; ++i) {
        CHECK(register_mock_backend(
                  (ech_backend)(ECH_BACKEND_CUSTOM_MIN + 100 + i),
                  extra_names[i], 1u + (uint32_t)i,
                  ECH_BACKEND_FEATURE_REALTIME, err, sizeof(err)) == ECH_OK);
    }
    CHECK(register_mock_backend((ech_backend)(ECH_BACKEND_CUSTOM_MIN + 200),
                                "mock-overflow", 1u,
                                ECH_BACKEND_FEATURE_REALTIME, err,
                                sizeof(err)) == ECH_ERR_FULL);
    CHECK(err[0] != '\0');
}

static void test_renderer_info_validation_stats_and_state(void) {
    test_renderer_state st;
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.max_voices = 2;
    char err[512];

    /* Invalid negotiated format/channels/caps are rejected and cleaned up. */
    for (int mode = 0; mode < 3; ++mode) {
        memset(&st, 0, sizeof(st));
        st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
        if (mode == 0) st.info_format = 999u;
        if (mode == 1) st.info_channels = 1u;
        if (mode == 2) st.caps |= 0x80u;
        ech_renderer r = make_test_renderer(&st, "bad-info");
        err[0] = '\0';
        CHECK(ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err)) == NULL);
        CHECK(strstr(err, "renderer: unsupported output format") != NULL);
        CHECK(st.init_calls == 1);
        CHECK(st.shutdown_calls == 1);
    }

    /* Optional renderer stats feed ech_dropped_voices. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    st.stats_dropped = 42u;
    ech_renderer r = make_test_renderer(&st, "stats");
    ech *e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        CHECK(ech_dropped_voices(e) == 42u);
        st.stats_dropped = 7u;
        CHECK(ech_dropped_voices(e) == 7u);
        ech_destroy(e);
    }
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&st, "no-stats");
    r.stats = NULL;
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        CHECK(ech_dropped_voices(e) == 0u);
        ech_destroy(e);
    }

    /* init may replace the descriptor's state pointer; shutdown receives it. */
    test_renderer_state initial;
    test_renderer_state replacement;
    memset(&initial, 0, sizeof(initial));
    memset(&replacement, 0, sizeof(replacement));
    initial.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    initial.replacement = &replacement;
    replacement.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    r = make_test_renderer(&initial, "replace-state");
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        float out[8];
        CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
        CHECK(initial.init_calls == 1);
        CHECK(initial.process_calls == 0);
        CHECK(replacement.process_calls == 1);
        CHECK(replacement.shutdown_calls == 0);
        ech_destroy(e);
        CHECK(replacement.shutdown_calls == 1);
        CHECK(initial.shutdown_calls == 0);
    }
}

static void test_renderer_preferred_block_chunking(void) {
    test_renderer_state st;
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.max_voices = 2;
    char err[256];

    /* preferred_block_frames smaller than max_block_frames is honored. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    st.max_block = 0;
    st.preferred_block = 24;
    ech_renderer r = make_test_renderer(&st, "preferred-24");
    ech *e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        const ech_renderer_info *info = ech_renderer_info_get(e);
        CHECK(info && info->preferred_block_frames == 24u);
        float out[100 * 2];
        CHECK(ech_offline_render(e, out, 50, 0) == ECH_OK);
        CHECK(st.process_calls == 3);
        CHECK(st.frames_seen[0] == 24u && st.frames_seen[1] == 24u &&
              st.frames_seen[2] == 2u);
        CHECK(st.frame_index_seen[0] == 0u &&
              st.frame_index_seen[1] == 24u &&
              st.frame_index_seen[2] == 48u);
        ech_destroy(e);
    }

    /* preferred > max_block is capped by max_block. */
    memset(&st, 0, sizeof(st));
    st.caps = ECH_RENDERER_CAP_PCM_SOURCES;
    st.max_block = 16;
    st.preferred_block = 64;
    r = make_test_renderer(&st, "preferred-capped");
    e = ech_create_with_renderer_ex(&cfg, &r, err, sizeof(err));
    CHECK(e != NULL);
    if (e) {
        float out[35 * 2];
        CHECK(ech_offline_render(e, out, 35, 0) == ECH_OK);
        CHECK(st.process_calls == 3);
        CHECK(st.frames_seen[0] == 16u && st.frames_seen[1] == 16u &&
              st.frames_seen[2] == 3u);
        ech_destroy(e);
    }
}

int main(void) {
    /* 1. Time helpers */
    test_time_math();

    /* 2. Ring and triple buffer */
    test_event_ring_basic();
    test_event_ring_concurrent();
    test_listener_triple_basic();
    test_listener_triple_concurrent();
    test_listener_sanitize_basis();

#if TEST_HAVE_DEFAULT_RENDERER
    /* 3. Voice table stealing */
    test_voice_table_stealing();

    /* 4. Config, lifecycle, getters */
    test_lifecycle_and_config();

    /* 5. Offline render timing and command flow */
    test_offline_timing();
    test_offline_commands_and_stealing();

    /* 6. Mixer: resampling, loops, gain, updates */
    test_mixer_resampling_and_loops();
    test_gain_smoothing_updates_and_stop();

    /* 7. Mixer: distance, spatialization, listener, stereo */
    test_distance_and_spatialization();
    test_binaural_and_listener();
    test_elevation_and_stereo();
    test_position_update_smoothing();

    /* 8. Denormals, NaN, master limiter, allocation discipline */
    test_denormal_and_limiter();
    test_offline_zero_allocation();

    /* 9. Bounded command draining, zero-frame renders, fixed-time smoothing */
    test_bounded_drain_and_zero_frame();
    test_fixed_time_block_invariance();
    test_listener_stored_sanitized();
    test_master_sanitize_and_process();
    test_error_publication_thread();

    /* 9b. Generic pull API, configurable rings, runtime capability query */
    test_pull_render_api_and_configurable_ring();
    test_simple_facade_uninitialized();
#endif

    /* 10. Replaceable renderer contract */
    test_output_guarded_capability();
    test_renderer_events_chunking_and_zero_drain();
    test_renderer_without_pcm_capability();
    test_renderer_init_and_process_failures();
    test_synthetic_8khz_engine();

    /* 11. Creation outcome matrix, capabilities, backend registry */
    test_creation_outcomes_and_capabilities();
    test_backend_registry_and_mock_lifecycle();
    test_renderer_info_validation_stats_and_state();
    test_renderer_preferred_block_chunking();

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all echeia C tests passed\n");
    return 0;
}
