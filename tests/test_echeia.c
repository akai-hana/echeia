/* SPDX-License-Identifier: MPL-2.0 */
/* Echeia C tests: primitives, offline render, timing, DSP, and lifecycle. */
#include "echeia_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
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

/* Optional allocation guard (GNU ld --wrap) enabled by CMake on Linux. */
#ifdef ECH_TEST_LINK_WRAP
extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t count, size_t size);
extern void *__real_realloc(void *ptr, size_t size);
extern void __real_free(void *ptr);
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

static ech *make_offline(uint32_t max_voices) {
    ech_config cfg = ech_config_default();
    cfg.backend = ECH_BACKEND_OFFLINE;
    cfg.sample_rate = 48000;
    cfg.buffer_frames = 256;
    cfg.max_voices = max_voices;
    return ech_create(&cfg);
}

static ech_play_desc plain_desc(const ech_pcm *pcm) {
    ech_play_desc desc = ech_play_desc_default();
    desc.pcm = pcm;
    desc.spatial = 0;
    desc.gain = 1.0f;
    return desc;
}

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

static void test_cmd_ring_basic(void) {
    ech_cmd_ring *ring = (ech_cmd_ring *)calloc(1, sizeof(*ring));
    CHECK(ring != NULL);
    if (!ring) return;
    ech_cmd_ring_init(ring);
    ech_command cmd;
    ech_command out;
    memset(&cmd, 0, sizeof(cmd));
    CHECK(!ech_cmd_ring_pop(ring, &out));

    for (uint32_t i = 0; i < ECH_CMD_CAPACITY; ++i) {
        cmd.type = ECH_CMD_STOP;
        cmd.voice = (uint64_t)i + 1ull;
        CHECK(ech_cmd_ring_push(ring, &cmd));
    }
    cmd.voice = 999999;
    CHECK(!ech_cmd_ring_push(ring, &cmd));
    CHECK(ech_cmd_ring_dropped(ring) == 1);
    for (uint32_t i = 0; i < ECH_CMD_CAPACITY; ++i) {
        CHECK(ech_cmd_ring_pop(ring, &out));
        CHECK(out.voice == (uint64_t)i + 1ull);
    }
    CHECK(!ech_cmd_ring_pop(ring, &out));

    /* Wrap around thousands of pushes/pops. */
    uint64_t seq = 1;
    for (uint32_t round = 0; round < 4096; ++round) {
        cmd.voice = seq++;
        CHECK(ech_cmd_ring_push(ring, &cmd));
        CHECK(ech_cmd_ring_pop(ring, &out));
        CHECK(out.voice == cmd.voice);
    }
    free(ring);
}

typedef struct ring_stress_ctx {
    ech_cmd_ring *ring;
    uint32_t count;
    _Atomic uint32_t failed;
} ring_stress_ctx;

static TEST_THREAD_RET ring_producer_thread(void *arg) {
    ring_stress_ctx *ctx = (ring_stress_ctx *)arg;
    for (uint32_t i = 0; i < ctx->count; ++i) {
        ech_command cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = ECH_CMD_STOP;
        cmd.voice = (uint64_t)i + 1ull;
        while (!ech_cmd_ring_push(ctx->ring, &cmd)) test_yield();
    }
    TEST_THREAD_RETURN;
}

static void test_cmd_ring_concurrent(void) {
    ech_cmd_ring *ring = (ech_cmd_ring *)calloc(1, sizeof(*ring));
    CHECK(ring != NULL);
    if (!ring) return;
    ech_cmd_ring_init(ring);
    const uint32_t count = 200000;
    ring_stress_ctx ctx = { .ring = ring, .count = count };
    atomic_init(&ctx.failed, 0);
    test_thread thread;
    CHECK(test_thread_start(&thread, ring_producer_thread, &ctx) == 0);
    uint32_t received = 0;
    while (received < count) {
        ech_command out;
        if (!ech_cmd_ring_pop(ring, &out)) {
            test_yield();
            continue;
        }
        if (out.voice != (uint64_t)received + 1ull) {
            atomic_fetch_add(&ctx.failed, 1);
        }
        received++;
    }
    test_thread_join(thread);
    CHECK(atomic_load(&ctx.failed) == 0);
    CHECK(received == count);
    free(ring);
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
}

/* ------------------------------------------------------------------------- */
/* Voice table stealing                                                      */
/* ------------------------------------------------------------------------- */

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
        CHECK(caps->sample_rate == 48000);
        CHECK(caps->buffer_frames == 256);
        CHECK(caps->max_voices == 64);
        CHECK(ech_master_gain(none) == 1.0f);
        const float pcm_sample = 1.0f;
        ech_pcm pcm = { &pcm_sample, 1, 48000, 1, 0, 0, 0 };
        ech_play_desc desc = plain_desc(&pcm);
        CHECK(ech_play(none, &desc, 0) == 0);
        float out[4] = { 0 };
        CHECK(ech_offline_render(none, out, 2, 0) == ECH_ERR_UNSUPPORTED);
        ech_stop(none, 1);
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
        CHECK(caps->sample_rate == 44100);
        CHECK(caps->buffer_frames == 128);
        CHECK(caps->max_voices == 8);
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
        ech_set_master_gain(e, 100.0f);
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
    CHECK(e->voices[0].state == ECH_VOICE_FREE);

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
    CHECK(e->voices[0].state == ECH_VOICE_PENDING);
    const uint64_t anchor2 = anchor + (uint64_t)(256ull * 1000000000ull / 48000ull);
    CHECK(ech_offline_render(e, out, 256, anchor2) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 256, 1e-6f) == 44);

    /* Timestamp that stays in the far future remains pending. */
    v = ech_play(e, &desc, anchor2 + 6000000000ull);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 64, anchor2) == ECH_OK);
    CHECK(first_nonzero_stereo(out, 64, 1e-6f) == 64);
    CHECK(e->voices[0].state == ECH_VOICE_PENDING);

    /* Stopping a pending voice frees it immediately. */
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 64, anchor2) == ECH_OK);
    CHECK(e->voices[0].state == ECH_VOICE_FREE);

    /* Varying frame counts with an active looping source. */
    const float two[2] = { 0.5f, 0.5f };
    ech_pcm loop_pcm = { two, 2, 48000, 1, 1, 0, 0 };
    ech_play_desc loop_desc = plain_desc(&loop_pcm);
    v = ech_play(e, &loop_desc, 0);
    CHECK(v != 0);
    for (int r = 0; r < 5; ++r) {
        CHECK(ech_offline_render(e, out, 100 + (uint32_t)r * 37, anchor2) == ECH_OK);
    }
    CHECK(e->voices[0].state == ECH_VOICE_PLAYING);
    ech_destroy(e);

    /* Invalid render arguments. */
    ech *n = make_offline(2);
    CHECK(n != NULL);
    if (n) {
        float small[2] = { 0 };
        CHECK(ech_offline_render(n, NULL, 1, 0) == ECH_ERR_INVALID);
        CHECK(ech_offline_render(n, small, 0, 0) == ECH_OK);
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
    CHECK(e->voices[0].id == v1 && e->voices[1].id == v2);

    /* Lower priority incoming is dropped audio-side. */
    desc.priority = 5;
    ech_voice v3 = ech_play(e, &desc, 0);
    CHECK(v3 != 0 && v3 != v1 && v3 != v2);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    CHECK(e->dropped_voices_internal == 1);

    /* Higher priority steals lowest priority (v1, priority 10). */
    desc.priority = 30;
    ech_voice v4 = ech_play(e, &desc, 0);
    CHECK(v4 != 0);
    CHECK(ech_offline_render(e, out, 4, 0) == ECH_OK);
    int found_v4 = 0, found_v2 = 0, found_v1 = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        if (e->voices[i].id == v4) found_v4 = 1;
        if (e->voices[i].id == v2) found_v2 = 1;
        if (e->voices[i].id == v1) found_v1 = 1;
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
    CHECK(e->voices[0].state == ECH_VOICE_PLAYING ||
          e->voices[0].state == ECH_VOICE_STOPPING);
    int v4_still = 0;
    for (uint32_t i = 0; i < 2; ++i) {
        if (e->voices[i].id == v4 && e->voices[i].state == ECH_VOICE_PLAYING) {
            v4_still = 1;
        }
    }
    CHECK(v4_still);

    /* Clear active voices before checking silence of a pending stop. */
    CHECK(ech_stop_all(e) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    for (uint32_t i = 0; i < 2; ++i) CHECK(e->voices[i].state == ECH_VOICE_FREE);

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
    for (uint32_t i = 0; i < 2; ++i) CHECK(e->voices[i].state == ECH_VOICE_FREE);
    for (uint32_t i = 0; i < 256; ++i) CHECK(isfinite(out[i]) && fabsf(out[i]) <= 1.0f);

    /* Fill ring via public API; next command is dropped and counted. */
    ech *r = make_offline(2);
    CHECK(r != NULL);
    if (r) {
        int ok = 1;
        for (uint32_t i = 0; i < ECH_CMD_CAPACITY; ++i) {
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
    CHECK(e->voices[0].state == ECH_VOICE_FREE);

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
    CHECK(e->voices[0].state == ECH_VOICE_FREE);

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
    CHECK(e->voices[0].state == ECH_VOICE_PLAYING);
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 0) == ECH_OK);
    CHECK(e->voices[0].state == ECH_VOICE_FREE);

    /* Invalid loop range disables looping and ends at frame_count. */
    ech_pcm badlp = { loopvals, 4, 48000, 1, 1, 3, 4 };
    ech_play_desc bd = plain_desc(&badlp);
    bd.gain = 0.1f;
    v = ech_play(e, &bd, 0);
    CHECK(v != 0);
    CHECK(ech_offline_render(e, out, 16, 0) == ECH_OK);
    CHECK(e->voices[0].state == ECH_VOICE_FREE);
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

    /* Gain update ramps over ~5 ms. */
    ech_voice_update upd;
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_GAIN;
    upd.gain = 0.25f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    CHECK(ech_offline_render(e, out, 64, 1000000) == ECH_OK);
    CHECK(out[0] < 1.0f);
    CHECK(out[63 * 2] > 0.25f && out[63 * 2] < 1.0f);
    CHECK_NEAR(out[63 * 2], 1.0f - 64.0f / 240.0f, 0.02);
    CHECK(ech_offline_render(e, out, 256, 2000000) == ECH_OK);
    CHECK_NEAR(out[255 * 2], 0.25f, 0.02);

    /* Invalid update fields are ignored; unknown id is ignored. */
    memset(&upd, 0, sizeof(upd));
    upd.flags = ECH_UPDATE_PITCH;
    upd.pitch = -1.0f;
    CHECK(ech_update_voice(e, v, &upd) == ECH_OK);
    CHECK(ech_update_voice(e, 987654321ull, &upd) == ECH_OK);
    CHECK(ech_update_voice(e, v, NULL) == ECH_ERR_INVALID);

    /* Pitch update: impulse at source frame 4 moves to output frame 2 at 2x. */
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
    CHECK_NEAR(out[1 * 2], 0.5f, 1e-5);
    CHECK_NEAR(out[1 * 2 + 1], 0.5f, 1e-5);

    /* Stop fade reaches silence and frees the slot. */
    CHECK(ech_stop(e, v2) == ECH_OK);
    CHECK(ech_offline_render(e, out, 128, 200000) == ECH_OK);
    CHECK(e->voices[0].state == ECH_VOICE_FREE);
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
    CHECK(ech_stop(e, v) == ECH_OK);
    CHECK(ech_offline_render(e, out, 256, 2000000) == ECH_OK);
    uint64_t calls = alloc_guard_end();
    CHECK(calls == 0);
    ech_destroy(e);
}

int main(void) {
    test_time_math();
    test_cmd_ring_basic();
    test_cmd_ring_concurrent();
    test_listener_triple_basic();
    test_listener_triple_concurrent();
    test_listener_sanitize_basis();
    test_voice_table_stealing();
    test_lifecycle_and_config();
    test_offline_timing();
    test_offline_commands_and_stealing();
    test_mixer_resampling_and_loops();
    test_gain_smoothing_updates_and_stop();
    test_distance_and_spatialization();
    test_binaural_and_listener();
    test_elevation_and_stereo();
    test_position_update_smoothing();
    test_denormal_and_limiter();
    test_offline_zero_allocation();

    if (g_failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all echeia C tests passed\n");
    return 0;
}
