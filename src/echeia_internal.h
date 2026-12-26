/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Internal contract shared by the core, platform backends, and tests.
 * Not installed; public callers use echeia.h.
 */
#ifndef ECHEIA_INTERNAL_H
#define ECHEIA_INTERNAL_H

#include "echeia.h"

#include <float.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ECH_CMD_CAPACITY 2048u
#define ECH_CMD_MASK (ECH_CMD_CAPACITY - 1u)
#define ECH_CMD_DRAIN_BUDGET 256u
#define ECH_MAX_RENDER_FRAMES (1u << 20)
#define ECH_REASON_CAPACITY 256u
#define ECH_ITD_DELAY_FRAMES 256u
#define ECH_ITD_MASK (ECH_ITD_DELAY_FRAMES - 1u)
#define ECH_MIN_SAMPLE_RATE 8000u
#define ECH_MAX_SAMPLE_RATE 192000u
#define ECH_MIN_BUFFER_FRAMES 32u
#define ECH_MAX_BUFFER_FRAMES 2048u
#define ECH_MAX_VOICES_LIMIT 256u
#define ECH_MAX_GAIN 8.0f
#define ECH_MIN_PITCH 0.0625f
#define ECH_MAX_PITCH 16.0f
#define ECH_CONTROL_SMOOTH_SECONDS 0.005
#define ECH_STOP_FADE_SECONDS 0.002
#define ECH_PW_MAX_AHEAD_NS 60000000000ull

#if defined(_MSC_VER)
#define ECH_ALIGNAS(n) __declspec(align(n))
#else
#define ECH_ALIGNAS(n) _Alignas(n)
#endif

/* Portable flush-to-zero helper: rejects non-finite values and flushes
 * subnormals below FLT_MIN to 0. */
static inline float ech_clean_f32(float value) {
    if (!isfinite(value)) return 0.0f;
    if (value > -FLT_MIN && value < FLT_MIN) return 0.0f;
    return value;
}

static inline float ech_clampf(float value, float lo, float hi) {
    if (value < lo) return lo;
    if (value > hi) return hi;
    return value;
}

/* Shared master-gain normalization: NaN -> 1, <=0 -> 0, >=8 -> 8. */
static inline float ech_sanitize_master_gain(float gain) {
    if (isnan(gain)) return 1.0f;
    if (!(gain > 0.0f)) return 0.0f;
    if (gain > ECH_MAX_GAIN) return ECH_MAX_GAIN;
    return gain;
}

/* Portable PCM float -> signed integer conversion used by WASAPI (tested on
 * every platform). Symmetric full-scale mapping with rounding and clamping. */
static inline int16_t ech_float_to_s16(float value) {
    if (isnan(value)) return 0;
    const double scaled = (double)value * 32768.0;
    if (scaled >= 32767.0) return INT16_MAX;
    if (scaled <= -32768.0) return INT16_MIN;
    return (int16_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

static inline int32_t ech_float_to_s32(float value) {
    if (isnan(value)) return 0;
    const double scaled = (double)value * 2147483648.0;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

typedef enum ech_wave_format_kind {
    ECH_WAVE_UNKNOWN = 0,
    ECH_WAVE_F32 = 1,
    ECH_WAVE_S16 = 2,
    ECH_WAVE_S32 = 3
} ech_wave_format_kind;

#define ECH_WAVE_FORMAT_PCM 0x0001u
#define ECH_WAVE_FORMAT_IEEE_FLOAT 0x0003u
#define ECH_WAVE_FORMAT_EXTENSIBLE 0xfffeu

/* Classify supported PCM/IEEE-float WAVEFORMATEX layouts from raw fields.
 * For EXTENSIBLE, extensible_subformat_tag is the GUID Data1 value. */
static inline ech_wave_format_kind ech_classify_wave_format(
    uint16_t format_tag, uint16_t bits_per_sample, uint16_t cb_size,
    uint32_t extensible_subformat_tag) {
    uint16_t base_tag = format_tag;
    if (format_tag == ECH_WAVE_FORMAT_EXTENSIBLE) {
        if (cb_size < 22u) return ECH_WAVE_UNKNOWN;
        base_tag = (uint16_t)extensible_subformat_tag;
    }
    if (base_tag == ECH_WAVE_FORMAT_IEEE_FLOAT && bits_per_sample == 32u) {
        return ECH_WAVE_F32;
    }
    if (base_tag == ECH_WAVE_FORMAT_PCM && bits_per_sample == 16u) {
        return ECH_WAVE_S16;
    }
    if (base_tag == ECH_WAVE_FORMAT_PCM && bits_per_sample == 32u) {
        return ECH_WAVE_S32;
    }
    return ECH_WAVE_UNKNOWN;
}

/* CoreAudio output copy helpers, kept portable so unit tests cover bounds,
 * layout classification, channel zero-fill, and byte reporting everywhere. */
#define ECH_CA_LAYOUT_NONE 0
#define ECH_CA_LAYOUT_INTERLEAVED 1
#define ECH_CA_LAYOUT_PLANAR 2

static inline int ech_ca_layout_kind(uint32_t buffer_count) {
    if (buffer_count == 0) return ECH_CA_LAYOUT_NONE;
    return buffer_count == 1 ? ECH_CA_LAYOUT_INTERLEAVED : ECH_CA_LAYOUT_PLANAR;
}

/* Copy up to the destination buffer's capacity; never write past it. */
static inline uint32_t ech_ca_copy_interleaved(const float *src,
                                               uint32_t frames, float *dst,
                                               uint32_t frame_offset,
                                               uint32_t capacity_frames) {
    if (!src || !dst || frame_offset >= capacity_frames) return 0;
    uint32_t n = frames;
    if (n > capacity_frames - frame_offset) {
        n = capacity_frames - frame_offset;
    }
    memcpy(dst + (size_t)frame_offset * 2u, src,
           (size_t)n * 2u * sizeof(float));
    return n;
}

static inline void ech_ca_copy_channel(const float *src, uint32_t frames,
                                       float *dst, uint32_t channel,
                                       uint32_t frame_offset,
                                       uint32_t capacity_frames) {
    if (!src || !dst || channel >= 2u ||
        frame_offset >= capacity_frames) {
        return;
    }
    uint32_t n = frames;
    if (n > capacity_frames - frame_offset) {
        n = capacity_frames - frame_offset;
    }
    float *out = dst + frame_offset;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = src[(size_t)i * 2u + channel];
    }
}

static inline void ech_ca_zero_channel(float *dst, uint32_t frames,
                                       uint32_t frame_offset,
                                       uint32_t capacity_frames) {
    if (!dst || frame_offset >= capacity_frames) return;
    uint32_t n = frames;
    if (n > capacity_frames - frame_offset) {
        n = capacity_frames - frame_offset;
    }
    memset(dst + frame_offset, 0, (size_t)n * sizeof(float));
}

static inline uint32_t ech_ca_reported_bytes(uint32_t frames,
                                             uint32_t bytes_per_frame) {
    if (bytes_per_frame == 0 ||
        frames > UINT32_MAX / bytes_per_frame) {
        return UINT32_MAX;
    }
    return frames * bytes_per_frame;
}

static inline uint64_t ech_ca_frame_offset_ns(uint32_t frame_offset,
                                              uint32_t sample_rate) {
    if (sample_rate == 0) return 0;
    const uint64_t frames = (uint64_t)frame_offset;
    const uint64_t whole = frames / (uint64_t)sample_rate;
    const uint64_t rem = frames % (uint64_t)sample_rate;
    return whole * 1000000000ull +
           (rem * 1000000000ull) / (uint64_t)sample_rate;
}

/* Convert a duration in PipeWire graph ticks (rate.num/rate.denom seconds
 * per tick) to nanoseconds, clamped to a bounded horizon. */
static inline uint64_t ech_pw_ticks_to_ns(uint64_t ticks, uint32_t rate_num,
                                          uint32_t rate_denom) {
    if (ticks == 0 || rate_num == 0 || rate_denom == 0) return 0;
    const long double estimate =
        (long double)ticks * (long double)rate_num * 1000000000.0L /
        (long double)rate_denom;
    if (!(estimate < (long double)ECH_PW_MAX_AHEAD_NS)) {
        return ECH_PW_MAX_AHEAD_NS;
    }
    const uint64_t whole = ticks / rate_denom;
    const uint64_t rem = ticks % rate_denom;
    const uint64_t whole_ns = whole * 1000000000ull * (uint64_t)rate_num;
    const uint64_t frac_ns = (uint64_t)(
        ((long double)rem * (long double)rate_num * 1000000000.0L) /
        (long double)rate_denom);
    const uint64_t total = whole_ns + frac_ns;
    return total < ECH_PW_MAX_AHEAD_NS ? total : ECH_PW_MAX_AHEAD_NS;
}

/* Compute the anchor timestamp for a freshly rendered PipeWire playback
 * buffer from a pw_time snapshot. queued/buffered are in stream sample frames;
 * delay is in graph ticks (rate.num/rate.denom seconds per tick). Elapsed time
 * between the snapshot's now and the current ns is removed from delay/queue.
 * Returns current_ns on invalid input. */
static inline uint64_t ech_pw_anchor_ns(uint64_t current_ns,
                                        int64_t time_now_ns,
                                        int64_t delay_ticks,
                                        uint32_t rate_num, uint32_t rate_denom,
                                        uint64_t queued_frames,
                                        uint64_t buffered_frames,
                                        uint32_t sample_rate, int *ok) {
    if (ok) *ok = 0;
    if (rate_num == 0 || rate_denom == 0 || sample_rate == 0) {
        return current_ns;
    }
    const uint64_t now = time_now_ns > 0 ? (uint64_t)time_now_ns : 0;
    uint64_t elapsed = current_ns >= now ? current_ns - now : 0;
    if (elapsed > ECH_PW_MAX_AHEAD_NS) elapsed = ECH_PW_MAX_AHEAD_NS;

    uint64_t delay_ns = 0;
    if (delay_ticks > 0) {
        delay_ns = ech_pw_ticks_to_ns((uint64_t)delay_ticks, rate_num,
                                      rate_denom);
    }
    const uint64_t remaining_delay =
        delay_ns > elapsed ? delay_ns - elapsed : 0;

    const uint64_t max_frames =
        ((uint64_t)sample_rate * ECH_PW_MAX_AHEAD_NS) / 1000000000ull;
    uint64_t queued = queued_frames > max_frames ? max_frames : queued_frames;
    uint64_t buffered =
        buffered_frames > max_frames ? max_frames : buffered_frames;
    const uint64_t consumed = (elapsed * (uint64_t)sample_rate) / 1000000000ull;
    if (consumed >= queued) {
        const uint64_t left = consumed - queued;
        queued = 0;
        buffered = buffered > left ? buffered - left : 0;
    } else {
        queued -= consumed;
    }
    uint64_t extra_frames = queued;
    if (extra_frames >= max_frames || buffered > max_frames - extra_frames) {
        extra_frames = max_frames;
    } else {
        extra_frames += buffered;
    }
    const uint64_t whole_sec = extra_frames / (uint64_t)sample_rate;
    const uint64_t rem_frames = extra_frames % (uint64_t)sample_rate;
    const uint64_t extra_ns =
        whole_sec * 1000000000ull +
        (rem_frames * 1000000000ull) / (uint64_t)sample_rate;
    if (ok) *ok = 1;
    return current_ns + remaining_delay + extra_ns;
}

/* ------------------------------------------------------------------------- */
/* Lock-free SPSC command ring                                               */
/* ------------------------------------------------------------------------- */

typedef enum ech_cmd_type {
    ECH_CMD_PLAY = 1,
    ECH_CMD_STOP = 2,
    ECH_CMD_STOP_ALL = 3,
    ECH_CMD_UPDATE_VOICE = 4
} ech_cmd_type;

typedef struct ech_play_payload {
    ech_pcm pcm; /* sanitized copy, including loop range */
    ech_vec3 position;
    float gain;
    float pitch;
    float min_distance;
    float max_distance;
    uint8_t spatial;
    uint8_t priority;
} ech_play_payload;

typedef struct ech_command {
    uint8_t type;
    uint64_t voice;
    uint64_t timestamp_ns; /* PLAY trigger; 0 = immediate */
    union {
        ech_play_payload play;
        ech_voice_update update;
    } as;
} ech_command;

typedef struct ech_cmd_ring {
    ECH_ALIGNAS(64) ech_command slots[ECH_CMD_CAPACITY];
    ECH_ALIGNAS(64) _Atomic uint64_t head; /* producer-owned write index */
    ECH_ALIGNAS(64) _Atomic uint64_t tail; /* consumer-owned read index */
    ECH_ALIGNAS(64) _Atomic uint64_t dropped;
} ech_cmd_ring;

void ech_cmd_ring_init(ech_cmd_ring *ring);
int ech_cmd_ring_push(ech_cmd_ring *ring, const ech_command *command);
int ech_cmd_ring_pop(ech_cmd_ring *ring, ech_command *out);
uint64_t ech_cmd_ring_dropped(const ech_cmd_ring *ring);

_Static_assert(sizeof(ech_render_play_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render play payload exceeds event payload capacity");
_Static_assert(sizeof(ech_render_voice_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render voice payload exceeds event payload capacity");
_Static_assert(sizeof(ech_render_update_event) <= ECH_RENDER_EVENT_PAYLOAD_MAX,
               "render update payload exceeds event payload capacity");

typedef struct ech_event_ring {
    ECH_ALIGNAS(64) ech_render_event slots[ECH_CMD_CAPACITY];
    ECH_ALIGNAS(64) _Atomic uint64_t head;
    ECH_ALIGNAS(64) _Atomic uint64_t tail;
    ECH_ALIGNAS(64) _Atomic uint64_t dropped;
} ech_event_ring;

void ech_event_ring_init(ech_event_ring *ring);
int ech_event_ring_push(ech_event_ring *ring, const ech_render_event *event);
int ech_event_ring_pop(ech_event_ring *ring, ech_render_event *out);
uint64_t ech_event_ring_dropped(const ech_event_ring *ring);

/* ------------------------------------------------------------------------- */
/* Listener triple buffer                                                    */
/* ------------------------------------------------------------------------- */

typedef struct ech_listener_tb {
    ECH_ALIGNAS(64) ech_listener slots[3];
    ECH_ALIGNAS(64) _Atomic uint32_t state; /* index << 1 | dirty */
    uint32_t back;  /* producer-owned */
    uint32_t front; /* consumer-owned */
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

/* ------------------------------------------------------------------------- */
/* Time helpers                                                              */
/* ------------------------------------------------------------------------- */

/* Signed wrap-safe difference timestamp - anchor in nanoseconds. */
int64_t ech_time_delta_ns(uint64_t timestamp_ns, uint64_t anchor_ns);
/* Round(delta_ns * sample_rate / 1e9) for delta_ns > 0. */
uint64_t ech_timestamp_frame_offset(int64_t delta_ns, uint32_t sample_rate);

/* ------------------------------------------------------------------------- */
/* Voice table                                                               */
/* ------------------------------------------------------------------------- */

typedef enum ech_voice_state {
    ECH_VOICE_FREE = 0,
    ECH_VOICE_PENDING = 1,
    ECH_VOICE_PLAYING = 2,
    ECH_VOICE_STOPPING = 3
} ech_voice_state;

typedef struct ech_voice_slot {
    ech_voice_state state;
    uint64_t id;
    uint32_t priority;
    uint64_t start_order;

    ech_pcm pcm;
    uint32_t loop_start;
    uint32_t loop_end;
    uint8_t looped;
    double cursor; /* source frame position, double precision */
    float pitch_current;
    float pitch_target;
    float pitch_step; /* pitch units per output sample */
    float step_src;   /* source frames per output sample */

    uint64_t pending_trigger_ns;
    uint32_t start_frame; /* sub-buffer start offset for the current period */

    float gain_current;
    float gain_target;
    float gain_step;

    uint32_t stop_remaining;
    uint32_t stop_total;

    uint32_t spatial;
    ech_vec3 position;
    float min_distance;
    float max_distance;

    int spatial_initialized;
    float ctl_att, ctl_att_step, ctl_att_target;
    float ctl_gain_l, ctl_gain_l_step, ctl_gain_l_target;
    float ctl_gain_r, ctl_gain_r_step, ctl_gain_r_target;
    float ctl_lp_l, ctl_lp_l_step, ctl_lp_l_target;
    float ctl_lp_r, ctl_lp_r_step, ctl_lp_r_target;
    float ctl_delay_l, ctl_delay_l_step, ctl_delay_l_target;
    float ctl_delay_r, ctl_delay_r_step, ctl_delay_r_target;
    float ctl_high_gain, ctl_high_gain_step, ctl_high_gain_target;

    float itd_line[ECH_ITD_DELAY_FRAMES];
    uint32_t itd_write;
    float head_lp_l;
    float head_lp_r;
    float shelf_lp_state;
} ech_voice_slot;

/* Select a free slot, or the lowest-priority victim (oldest start_order on
 * ties). If the incoming priority is lower than the victim's, return NULL so
 * the play is dropped. Equal priority may steal (ties go to the oldest). */
ech_voice_slot *ech_voice_table_acquire(ech_voice_slot *voices,
                                        uint32_t max_voices,
                                        uint32_t priority);

/* ------------------------------------------------------------------------- */
/* Engine and backend contract                                               */
/* ------------------------------------------------------------------------- */

typedef struct ech_backend_ops {
    const char *name;
    /* Prepare opens/negotiates resources but must not start callbacks or a
     * playback thread. Activate starts them; only then may transport render. */
    int (*prepare)(ech *engine, char *err, size_t err_cap);
    int (*activate)(ech *engine, char *err, size_t err_cap);
    /* Stop halts and joins all callbacks/threads. Dispose frees backend state
     * after the renderer has been shut down. */
    void (*stop)(ech *engine);
    void (*dispose)(ech *engine);
} ech_backend_ops;

struct ech {
    ech_capabilities caps;
    char reason[ECH_REASON_CAPACITY];
    char error[ECH_REASON_CAPACITY]; /* backend failure text, NUL-terminated */
    _Atomic int error_publishing;    /* serializes error writers */
    _Atomic int error_published;     /* acquire/release publication flag */
    ech_config config;

    const ech_backend_ops *ops;
    void *backend;
    ech_backend resolved_backend;

    ech_event_ring ring;
    ech_listener_tb listener_tb;
    ech_listener last_listener; /* producer-owned, always normalized/valid */
    _Atomic float master_gain;

    ech_voice_slot *voices;
    uint32_t voice_count;

    uint64_t next_voice_id; /* producer-owned */
    uint64_t event_sequence; /* producer-owned */
    uint64_t start_order;   /* consumer-owned (default renderer) */
    _Atomic uint64_t dropped_voices_internal;

    ech_renderer renderer;
    ech_renderer_info renderer_info;
    _Atomic int renderer_initialized;
    _Atomic int renderer_failed;
    _Atomic int renderer_error_publishing;
    _Atomic int renderer_error_published;
    char renderer_error[ECH_REASON_CAPACITY];
    uint64_t frame_index; /* render-thread-owned output timeline */
    ech_render_event drain_events[ECH_CMD_DRAIN_BUDGET];
};

/* Shared backend startup/failure helpers (implemented in echeia.c). */
int ech_try_start_backend(ech *engine, ech_backend backend,
                          const ech_backend_ops *ops, char *err,
                          size_t err_cap);
void ech_record_unavailable(ech *engine, const char *reason);
void ech_backend_report_error(ech *engine, const char *message);
void ech_renderer_report_error(ech *engine, const char *message);

/* Transport render entry: drains events, splits chunks to the active
 * renderer's limit, advances frame_index/anchors, and applies output guard.
 * Returns 0 on success, -1 if a renderer process failure was latched. Never
 * allocates or locks. */
int ech_transport_render(ech *engine, float *out, uint32_t frames,
                         uint64_t anchor_ns);

/* Compatibility wrapper: renders through transport/default renderer. */
void ech_core_render(ech *engine, float *out, uint32_t frames,
                     uint64_t anchor_ns);

/* Built-in default renderer callbacks (current voice mixer/spatializer). */
int ech_default_renderer_init(void *state, const ech_renderer_init *cfg,
                              ech_renderer_info *info, char *err,
                              size_t err_cap);
int ech_default_renderer_process(void *state,
                                 const ech_render_block *block);
void ech_default_renderer_shutdown(void *state);

/* Final finite/denormal/range guard (no gain stage). */
void ech_output_guard(float *out, uint32_t frames);

/* Aligned allocation helpers shared with the default renderer. */
void *ech_alloc_aligned(size_t size, size_t alignment);
void ech_free_aligned(void *ptr);

/* Voice DSP entry used by ech_core_render. Mixes frames [start_frame, frames)
 * of the current period; marks the voice FREE when finished. */
void ech_mix_voice(ech *engine, ech_voice_slot *voice,
                   const ech_listener_basis *basis, float *out,
                   uint32_t frames, uint32_t start_frame);

/* Apply master gain, hard limiter, finite check, and denormal flush. */
void ech_master_process(float *out, uint32_t frames, float master_gain);

extern const ech_backend_ops ech_offline_ops;
#ifdef ECHEIA_HAS_PIPEWIRE
extern const ech_backend_ops ech_pipewire_ops;
#endif
#ifdef ECHEIA_HAS_ALSA
extern const ech_backend_ops ech_alsa_ops;
#endif
#ifdef ECHEIA_HAS_WASAPI
extern const ech_backend_ops ech_wasapi_ops;
#endif
#ifdef ECHEIA_HAS_COREAUDIO
extern const ech_backend_ops ech_coreaudio_ops;
#endif

#endif /* ECHEIA_INTERNAL_H */
