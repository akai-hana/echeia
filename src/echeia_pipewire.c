/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Linux PipeWire backend.
 *
 * The stream uses PW_STREAM_FLAG_RT_PROCESS so the process callback runs on
 * PipeWire's real-time data thread. The process callback is strictly RT-safe:
 * it only uses PipeWire's explicitly RT-safe stream functions, renders with
 * ech_core_render into the mapped interleaved stereo buffer, and queues it.
 * All object setup/teardown and allocation happen in start/stop.
 */
#if !defined(__linux__) || !defined(ECHEIA_HAS_PIPEWIRE)
/* Intentionally empty when the backend is not compiled. */
typedef int ech_pipewire_unused_translation_unit;
#else

#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "echeia_internal.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    ech *engine;
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;

    _Atomic int stopping;
    _Atomic int failed;
    _Atomic int active; /* activated: process may render and errors publish */
    int loop_stopped;
    int ready;
    char error[ECH_REASON_CAPACITY];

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
            &st->failed, &expected, 1, memory_order_acq_rel,
            memory_order_acquire)) {
        return;
    }
    st->ready = 0;
    snprintf(st->error, sizeof(st->error), "%s",
             message ? message : "pipewire: stream error");
    if (atomic_load_explicit(&st->active, memory_order_acquire)) {
        ech_backend_report_error(st->engine, st->error);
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
            st->ready = 1;
            if (st->loop) pw_thread_loop_signal(st->loop, false);
        }
        break;
    case PW_STREAM_STATE_ERROR: {
        char message[ECH_REASON_CAPACITY];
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
            const uint64_t computed = ech_pw_anchor_ns(
                anchor_ns, time_info.now, time_info.delay,
                time_info.rate.num, time_info.rate.denom, time_info.queued,
                time_info.buffered, st->rate, &ok);
            if (ok) anchor_ns = computed;
        }

        float *out = (float *)data->data;
        ech_core_render(st->engine, out, requested, anchor_ns);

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
        ech_backend_report_error(st->engine,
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

static int pw_prepare(ech *engine, char *err, size_t err_cap) {
    ech_pipewire_state *st = (ech_pipewire_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "pipewire: out of memory");
        return -1;
    }
    st->engine = engine;
    st->frames = engine->caps.buffer_frames;
    st->rate = engine->caps.sample_rate;
    atomic_init(&st->stopping, 0);
    atomic_init(&st->failed, 0);
    atomic_init(&st->active, 0);

    const char *app = engine->config.app_name ? engine->config.app_name
                                             : "echeia";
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
    if (engine->config.device && engine->config.device[0]) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, engine->config.device);
    }

    st->stream = pw_stream_new(st->core, node_name, props);
    if (!st->stream) {
        /* props ownership transfers even on failure. */
        pw_set_error(st, "pipewire: pw_stream_new failed");
        goto done;
    }
    pw_stream_add_listener(st->stream, &st->stream_listener,
                           &ech_pw_stream_events, st);

    uint8_t pod_buffer[1024];
    struct spa_pod_builder builder =
        SPA_POD_BUILDER_INIT(pod_buffer, sizeof(pod_buffer));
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
        char message[ECH_REASON_CAPACITY];
        snprintf(message, sizeof(message),
                 "pipewire: pw_stream_connect failed (%s)", strerror(-res));
        pw_set_error(st, message);
        goto done;
    }

    for (int attempt = 0;
         attempt < 10 &&
         !atomic_load_explicit(&st->failed, memory_order_acquire) &&
         !st->ready;
         ++attempt) {
        pw_thread_loop_timed_wait(st->loop, 1);
    }
    if (!st->ready ||
        atomic_load_explicit(&st->failed, memory_order_acquire)) {
        if (!atomic_load_explicit(&st->failed, memory_order_acquire)) {
            pw_set_error(st, "pipewire: timed out waiting for stream state");
        }
        goto done;
    }
    result = 0;

done:
    if (result != 0) {
        const char *message = st->error[0]
                                  ? st->error
                                  : "pipewire: initialization failed";
        if (err && err_cap) snprintf(err, err_cap, "%s", message);
        /* Destroy stream/core while the loop lock is still held. */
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
        if (st->context) {
            pw_context_destroy(st->context);
            st->context = NULL;
        }
        pw_thread_loop_destroy(st->loop);
        st->loop = NULL;
        ech_pw_global_release();
        free(st);
        return -1;
    }
    pw_thread_loop_unlock(st->loop);
    engine->backend = st;
    return 0;
}

static int pw_activate(ech *engine, char *err, size_t err_cap) {
    ech_pipewire_state *st = (ech_pipewire_state *)engine->backend;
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

static void pw_stop(ech *engine) {
    ech_pipewire_state *st = (ech_pipewire_state *)engine->backend;
    if (!st) return;
    atomic_store_explicit(&st->stopping, 1, memory_order_release);
    atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
    pw_release_stream(st);
}

static void pw_dispose(ech *engine) {
    ech_pipewire_state *st = (ech_pipewire_state *)engine->backend;
    if (!st) return;
    engine->backend = NULL;
    atomic_store_explicit(&st->stopping, 1, memory_order_release);
    atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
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
}

const ech_backend_ops ech_pipewire_ops = {
    "pipewire",
    pw_prepare,
    pw_activate,
    pw_stop,
    pw_dispose,
};

#endif /* __linux__ && ECHEIA_HAS_PIPEWIRE */
