/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Linux PipeWire backend.
 *
 * The stream uses PW_STREAM_FLAG_RT_PROCESS so the process callback runs on
 * PipeWire's real-time data thread. The process callback is strictly RT-safe:
 * it only uses PipeWire's explicitly RT-safe stream functions, renders through
 * the host callback into the mapped interleaved stereo buffer, and queues it.
 * All object setup/teardown and allocation happen in prepare/stop.
 */
#if !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "echeia_backend.h"

#if !defined(__linux__) || !defined(ECHEIA_HAS_PIPEWIRE)
typedef int ech_pipewire_unused_translation_unit;
const ech_backend_ops *ech_pipewire_backend_factory(void) { return NULL; }
#else

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ECH_PW_ERROR_CAP 256u
#define ECH_PW_MAX_AHEAD_NS 60000000000ull
/* Each timed wait is at most one second; two attempts bound startup to a
 * short, predictable delay before AUTO can try the next backend. */
#define ECH_PW_START_ATTEMPTS 2

static uint64_t pw_ticks_to_ns(uint64_t ticks, uint32_t rate_num,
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

static uint64_t pw_anchor_ns(uint64_t current_ns, int64_t time_now_ns,
                             int64_t delay_ticks, uint32_t rate_num,
                             uint32_t rate_denom, uint64_t queued_frames,
                             uint64_t buffered_frames, uint32_t sample_rate,
                             int *ok) {
    if (ok) *ok = 0;
    if (rate_num == 0 || rate_denom == 0 || sample_rate == 0) {
        return current_ns;
    }
    const uint64_t now = time_now_ns > 0 ? (uint64_t)time_now_ns : 0;
    uint64_t elapsed = current_ns >= now ? current_ns - now : 0;
    if (elapsed > ECH_PW_MAX_AHEAD_NS) elapsed = ECH_PW_MAX_AHEAD_NS;

    uint64_t delay_ns = 0;
    if (delay_ticks > 0) {
        delay_ns = pw_ticks_to_ns((uint64_t)delay_ticks, rate_num, rate_denom);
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

/* libpipewire's global init/deinit is reference-counted process-wide so
 * multiple engines can start/stop without racing pw_init/pw_deinit. */
static pthread_mutex_t ech_pw_global_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned ech_pw_global_refs;

static void ech_pw_global_acquire(void) {
    pthread_mutex_lock(&ech_pw_global_mutex);
    if (ech_pw_global_refs == 0) pw_init(NULL, NULL);
    ++ech_pw_global_refs;
    pthread_mutex_unlock(&ech_pw_global_mutex);
}

static void ech_pw_global_release(void) {
    pthread_mutex_lock(&ech_pw_global_mutex);
    if (ech_pw_global_refs > 0 && --ech_pw_global_refs == 0) {
        pw_deinit();
    }
    pthread_mutex_unlock(&ech_pw_global_mutex);
}

typedef struct ech_pipewire_state {
    ech_backend_host host;
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;

    _Atomic int stopping;
    _Atomic int failed;
    _Atomic int active;
    _Atomic int ready;
    _Atomic int error_publishing;
    int loop_stopped;
    char error[ECH_PW_ERROR_CAP];

    uint32_t frames;
    uint32_t rate;
} ech_pipewire_state;

static void pw_sanitize_node_name(const char *app, char *out, size_t cap) {
    if (!cap) return;
    size_t n = 0;
    if (app) {
        for (const unsigned char *p = (const unsigned char *)app;
             *p && n + 1 < cap; ++p) {
            unsigned char c = *p;
            int safe = (c >= 'a' && c <= 'z') ||
                       (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') ||
                       c == '-' || c == '_' || c == '.';
            if (!safe) c = '_';
            if (n == 0 && c == '.') c = '_';
            out[n++] = (char)c;
        }
    }
    if (n == 0) {
        const char fallback[] = "echeia";
        size_t i = 0;
        while (i + 1 < cap && fallback[i]) {
            out[i] = fallback[i];
            ++i;
        }
        n = i;
    }
    out[n] = '\0';
}

static void pw_set_error(ech_pipewire_state *st, const char *message) {
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &st->error_publishing, &expected, 1, memory_order_acq_rel,
            memory_order_acquire)) {
        return;
    }
    snprintf(st->error, sizeof(st->error), "%s",
             message ? message : "pipewire: stream error");
    atomic_store_explicit(&st->ready, 0, memory_order_release);
    atomic_store_explicit(&st->failed, 1, memory_order_release);
    if (atomic_load_explicit(&st->active, memory_order_acquire)) {
        st->host.report_error(st->host.context, st->error);
    }
    if (st->loop) pw_thread_loop_signal(st->loop, false);
}

static void pw_on_state_changed(void *data, enum pw_stream_state old_state,
                                enum pw_stream_state state,
                                const char *error) {
    ech_pipewire_state *st = (ech_pipewire_state *)data;
    (void)old_state;
    switch (state) {
    case PW_STREAM_STATE_PAUSED:
    case PW_STREAM_STATE_STREAMING:
        if (!atomic_load_explicit(&st->failed, memory_order_acquire)) {
            atomic_store_explicit(&st->ready, 1, memory_order_release);
            if (st->loop) pw_thread_loop_signal(st->loop, false);
        }
        break;
    case PW_STREAM_STATE_ERROR: {
        char message[ECH_PW_ERROR_CAP];
        snprintf(message, sizeof(message), "pipewire: stream error (%s)",
                 error && error[0] ? error : "unknown error");
        pw_set_error(st, message);
        break;
    }
    case PW_STREAM_STATE_UNCONNECTED:
    default:
        break;
    }
}

static void pw_on_process(void *userdata) {
    ech_pipewire_state *st = (ech_pipewire_state *)userdata;
    if (atomic_load_explicit(&st->stopping, memory_order_acquire)) return;
    if (atomic_load_explicit(&st->failed, memory_order_acquire)) return;
    if (!atomic_load_explicit(&st->active, memory_order_acquire)) return;

    struct pw_buffer *buffer = pw_stream_dequeue_buffer(st->stream);
    if (!buffer) return;

    struct spa_buffer *spa_buf = buffer->buffer;
    if (!spa_buf || spa_buf->n_datas < 1 || !spa_buf->datas[0].data) {
        pw_stream_queue_buffer(st->stream, buffer);
        return;
    }

    struct spa_data *data = &spa_buf->datas[0];
    const uint64_t stride = (uint64_t)sizeof(float) * 2u;
    uint32_t max_frames = (uint32_t)(data->maxsize / stride);
    if (max_frames > ECH_MAX_RENDER_FRAMES) {
        max_frames = ECH_MAX_RENDER_FRAMES;
    }
    uint32_t requested = 0;
    if (buffer->requested > 0) {
        requested = buffer->requested > (uint64_t)UINT32_MAX
                        ? UINT32_MAX
                        : (uint32_t)buffer->requested;
    } else {
        requested = st->frames;
    }
    if (requested == 0) requested = st->frames;
    if (requested > max_frames) requested = max_frames;

    if (requested > 0) {
        uint64_t anchor_ns = pw_stream_get_nsec(st->stream);
        if (anchor_ns == 0) anchor_ns = ech_now_ns();
        struct pw_time time_info;
        memset(&time_info, 0, sizeof(time_info));
        if (pw_stream_get_time_n(st->stream, &time_info, sizeof(time_info)) ==
            0) {
            int ok = 0;
            const uint64_t computed = pw_anchor_ns(
                anchor_ns, time_info.now, time_info.delay,
                time_info.rate.num, time_info.rate.denom, time_info.queued,
                time_info.buffered, st->rate, &ok);
            if (ok) anchor_ns = computed;
        }

        float *out = (float *)data->data;
        (void)st->host.render(st->host.context, out, requested, anchor_ns);

        if (data->chunk) {
            data->chunk->offset = 0;
            data->chunk->stride = (uint32_t)stride;
            data->chunk->size = requested * (uint32_t)stride;
        }
        buffer->size = requested;
    } else if (data->chunk) {
        data->chunk->offset = 0;
        data->chunk->stride = (uint32_t)stride;
        data->chunk->size = 0;
        buffer->size = 0;
    }

    if (pw_stream_queue_buffer(st->stream, buffer) != 0) {
        st->host.report_error(st->host.context,
                              "pipewire: pw_stream_queue_buffer failed");
    }
}

static const struct pw_stream_events ech_pw_stream_events = {
    .version = PW_VERSION_STREAM_EVENTS,
    .state_changed = pw_on_state_changed,
    .process = pw_on_process,
};

static void pw_release_stream(ech_pipewire_state *st) {
    if (!st || !st->loop || st->loop_stopped) return;
    pw_thread_loop_lock(st->loop);
    if (st->stream) {
        pw_stream_disconnect(st->stream);
        pw_stream_destroy(st->stream);
        st->stream = NULL;
    }
    if (st->core) {
        pw_core_disconnect(st->core);
        st->core = NULL;
    }
    pw_thread_loop_unlock(st->loop);
    pw_thread_loop_stop(st->loop);
    st->loop_stopped = 1;
}

static int pw_prepare(const ech_backend_config *config,
                      const ech_backend_host *host, ech_backend_caps *caps,
                      void **state_out, char *err, size_t err_cap) {
    if (!config || !host || !caps || !state_out) return -1;
    ech_pipewire_state *st = (ech_pipewire_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "pipewire: out of memory");
        return -1;
    }
    st->host = *host;
    st->frames = config->buffer_frames;
    st->rate = config->sample_rate;
    atomic_init(&st->stopping, 0);
    atomic_init(&st->failed, 0);
    atomic_init(&st->active, 0);
    atomic_init(&st->ready, 0);
    atomic_init(&st->error_publishing, 0);

    const char *app = config->app_name ? config->app_name : "echeia";
    char node_name[128];
    pw_sanitize_node_name(app, node_name, sizeof(node_name));

    ech_pw_global_acquire();
    st->loop = pw_thread_loop_new("echeia", NULL);
    if (!st->loop) {
        if (err && err_cap) {
            snprintf(err, err_cap, "pipewire: pw_thread_loop_new failed");
        }
        ech_pw_global_release();
        free(st);
        return -1;
    }
    if (pw_thread_loop_start(st->loop) != 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "pipewire: pw_thread_loop_start failed");
        }
        pw_thread_loop_destroy(st->loop);
        ech_pw_global_release();
        free(st);
        return -1;
    }

    char latency[64];
    snprintf(latency, sizeof(latency), "%u/%u", st->frames, st->rate);

    int result = -1;
    pw_thread_loop_lock(st->loop);

    st->context = pw_context_new(pw_thread_loop_get_loop(st->loop), NULL, 0);
    if (!st->context) {
        pw_set_error(st, "pipewire: pw_context_new failed");
        goto done;
    }
    st->core = pw_context_connect(st->context, NULL, 0);
    if (!st->core) {
        pw_set_error(st, "pipewire: pw_context_connect failed");
        goto done;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_APP_NAME, app,
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Game",
        PW_KEY_NODE_NAME, node_name,
        PW_KEY_NODE_LATENCY, latency,
        NULL);
    if (!props) {
        pw_set_error(st, "pipewire: pw_properties_new failed");
        goto done;
    }
    if (config->device && config->device[0]) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, config->device);
    }

    st->stream = pw_stream_new(st->core, node_name, props);
    if (!st->stream) {
        pw_set_error(st, "pipewire: pw_stream_new failed");
        goto done;
    }
    pw_stream_add_listener(st->stream, &st->stream_listener,
                           &ech_pw_stream_events, st);

    uint8_t pod_buffer[1024];
    struct spa_pod_builder builder;
    spa_pod_builder_init(&builder, pod_buffer, sizeof(pod_buffer));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_F32_LE;
    info.rate = st->rate;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&builder,
                                           SPA_PARAM_EnumFormat, &info);
    if (!params[0]) {
        pw_set_error(st, "pipewire: failed to build audio format");
        goto done;
    }

    const enum pw_stream_flags flags =
        PW_STREAM_FLAG_RT_PROCESS |
        PW_STREAM_FLAG_AUTOCONNECT |
        PW_STREAM_FLAG_MAP_BUFFERS;
    int res = pw_stream_connect(st->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                flags, params, 1);
    if (res < 0) {
        char message[ECH_PW_ERROR_CAP];
        snprintf(message, sizeof(message),
                 "pipewire: pw_stream_connect failed (%s)", strerror(-res));
        pw_set_error(st, message);
        goto done;
    }

    for (int attempt = 0;
         attempt < ECH_PW_START_ATTEMPTS &&
         !atomic_load_explicit(&st->failed, memory_order_acquire) &&
         !atomic_load_explicit(&st->ready, memory_order_acquire);
         ++attempt) {
        pw_thread_loop_timed_wait(st->loop, 1);
    }
    if (!atomic_load_explicit(&st->ready, memory_order_acquire) ||
        atomic_load_explicit(&st->failed, memory_order_acquire)) {
        if (!atomic_load_explicit(&st->failed, memory_order_acquire)) {
            pw_set_error(st, "pipewire: timed out waiting for stream state");
        }
        goto done;
    }
    result = 0;

done:
    pw_thread_loop_unlock(st->loop);
    if (result != 0) {
        const char *message = st->error[0]
                                  ? st->error
                                  : "pipewire: initialization failed";
        if (err && err_cap) snprintf(err, err_cap, "%s", message);
        pw_release_stream(st);
        if (st->context) {
            pw_context_destroy(st->context);
            st->context = NULL;
        }
        if (st->loop) {
            pw_thread_loop_destroy(st->loop);
            st->loop = NULL;
        }
        ech_pw_global_release();
        free(st);
        return -1;
    }
    caps->sample_rate = st->rate;
    caps->buffer_frames = st->frames;
    *state_out = st;
    return 0;
}

static int pw_activate(void *state, char *err, size_t err_cap) {
    ech_pipewire_state *st = (ech_pipewire_state *)state;
    if (!st) return -1;
    if (atomic_load_explicit(&st->failed, memory_order_acquire)) {
        if (err && err_cap) {
            snprintf(err, err_cap, "%s",
                     st->error[0] ? st->error : "pipewire: stream failed");
        }
        return -1;
    }
    atomic_store_explicit(&st->active, 1, memory_order_seq_cst);
    return 0;
}

static void pw_stop(void *state) {
    ech_pipewire_state *st = (ech_pipewire_state *)state;
    if (!st) return;
    atomic_store_explicit(&st->stopping, 1, memory_order_release);
    atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
    pw_release_stream(st);
}

static void pw_destroy(void *state) {
    ech_pipewire_state *st = (ech_pipewire_state *)state;
    if (!st) return;
    pw_stop(st);
    if (st->context) {
        pw_context_destroy(st->context);
        st->context = NULL;
    }
    if (st->loop) {
        pw_thread_loop_destroy(st->loop);
        st->loop = NULL;
    }
    ech_pw_global_release();
    free(st);
}

static const ech_backend_ops ech_pipewire_ops = {
    .name = "pipewire",
    .prepare = pw_prepare,
    .activate = pw_activate,
    .stop = pw_stop,
    .destroy = pw_destroy,
};

const ech_backend_ops *ech_pipewire_backend_factory(void) {
    return &ech_pipewire_ops;
}

#endif /* __linux__ && ECHEIA_HAS_PIPEWIRE */
