/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Internal transport plumbing shared by the core and tests. Not installed.
 * Backends never include this header; they use echeia_backend.h only.
 */
#ifndef ECHEIA_INTERNAL_H
#define ECHEIA_INTERNAL_H

#include "echeia.h"
#include "echeia_renderer.h"
#include "echeia_backend.h"

#include <float.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ECH_RING_CAPACITY 2048u
#define ECH_RING_MASK (ECH_RING_CAPACITY - 1u)
#define ECH_RING_DRAIN_BUDGET 256u
#define ECH_REASON_CAPACITY 256u
#define ECH_MAX_GAIN 8.0f
#define ECH_MIN_PITCH 0.0625f
#define ECH_MAX_PITCH 16.0f
#define ECH_BACKEND_FEATURE_ALL                                                \
    (ECH_BACKEND_FEATURE_OFFLINE | ECH_BACKEND_FEATURE_REALTIME |              \
     ECH_BACKEND_FEATURE_DEVICE_SELECTION | ECH_BACKEND_FEATURE_HOTPLUG |      \
     ECH_BACKEND_FEATURE_RENDERER_INFO)

#if defined(_MSC_VER)
#define ECH_ALIGNAS(n) __declspec(align(n))
#else
#define ECH_ALIGNAS(n) _Alignas(n)
#endif

static inline float ech_flush_denormal(float value) {
    if (value > -FLT_MIN && value < FLT_MIN) return 0.0f;
    return value;
}

static inline float ech_clean_f32(float value) {
    if (!isfinite(value)) return 0.0f;
    return ech_flush_denormal(value);
}

static inline float ech_clampf(float value, float lo, float hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

static inline float ech_sanitize_master_gain(float gain) {
    if (isnan(gain)) return 1.0f;
    if (!(gain > 0.0f)) return 0.0f;
    if (gain > ECH_MAX_GAIN) return ECH_MAX_GAIN;
    return gain;
}

_Static_assert(sizeof(ech_render_play_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render play payload exceeds event payload capacity");
_Static_assert(sizeof(ech_render_voice_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render voice payload exceeds event payload capacity");
_Static_assert(sizeof(ech_render_update_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render update payload exceeds event payload capacity");

typedef struct ech_event_ring {
    ECH_ALIGNAS(64) ech_render_event slots[ECH_RING_CAPACITY];
    ECH_ALIGNAS(64) _Atomic uint64_t head;
    ECH_ALIGNAS(64) _Atomic uint64_t tail;
    ECH_ALIGNAS(64) _Atomic uint64_t dropped;
} ech_event_ring;

void ech_event_ring_init(ech_event_ring *ring);
int ech_event_ring_push(ech_event_ring *ring, const ech_render_event *event);
int ech_event_ring_pop(ech_event_ring *ring, ech_render_event *out);
uint64_t ech_event_ring_dropped(const ech_event_ring *ring);

typedef struct ech_listener_tb {
    ECH_ALIGNAS(64) ech_listener slots[3];
    ECH_ALIGNAS(64) _Atomic uint32_t state;
    uint32_t back;
    uint32_t front;
} ech_listener_tb;

void ech_listener_tb_init(ech_listener_tb *tb, const ech_listener *initial);
void ech_listener_tb_publish(ech_listener_tb *tb,
                             const ech_listener *listener);
void ech_listener_tb_read(ech_listener_tb *tb, ech_listener *out);

typedef struct ech_listener_basis {
    ech_vec3 position;
    ech_vec3 forward;
    ech_vec3 up;
    ech_vec3 right;
} ech_listener_basis;

void ech_listener_default(ech_listener *listener);
void ech_listener_sanitize(const ech_listener *input,
                           const ech_listener *last_valid,
                           ech_listener *out);
ech_listener_basis ech_compute_listener_basis(const ech_listener *listener);

/* Signed wrap-safe timestamp - anchor in nanoseconds. */
int64_t ech_time_delta_ns(uint64_t timestamp_ns, uint64_t anchor_ns);
/* Round(delta_ns * sample_rate / 1e9) for delta_ns > 0. */
uint64_t ech_timestamp_frame_offset(int64_t delta_ns, uint32_t sample_rate);

struct ech {
    ech_capabilities caps;
    char reason[ECH_REASON_CAPACITY];
    char error[ECH_REASON_CAPACITY];
    _Atomic int error_publishing;
    _Atomic int error_published;
    ech_config config;

    const ech_backend_ops *ops;
    void *backend_state;
    ech_backend resolved_backend;

    ech_event_ring ring;
    ech_listener_tb listener_tb;
    ech_listener last_listener;
    _Atomic float master_gain;

    uint64_t next_voice_id;
    uint64_t event_sequence;

    ech_renderer renderer;       /* copied descriptor; state is initial state */
    void *active_renderer_state; /* state passed to active renderer callbacks */
    ech_renderer_info renderer_info;
    _Atomic int renderer_initialized;
    _Atomic int renderer_failed;
    _Atomic int renderer_error_publishing;
    _Atomic int renderer_error_published;
    char renderer_error[ECH_REASON_CAPACITY];
    uint64_t frame_index;
    ech_render_event drain_events[ECH_RING_DRAIN_BUDGET];
};

void ech_backend_report_error(ech *engine, const char *message);
void ech_renderer_report_error(ech *engine, const char *message);

/* Transport render: drains events, chunks to renderer limits/preferences,
 * advances timeline, applies final output guard. Returns 0 on success and -1
 * after a renderer process failure or when no renderer is active. Never
 * allocates or locks. */
int ech_transport_render(ech *engine, float *out, uint32_t frames,
                         uint64_t anchor_ns);

void ech_output_guard(float *out, uint32_t frames);
void *ech_alloc_aligned(size_t size, size_t alignment);
void ech_free_aligned(void *ptr);

#endif /* ECHEIA_INTERNAL_H */
