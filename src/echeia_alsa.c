/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Linux ALSA backend.
 *
 * ALSA is opened non-blocking with an exact interleaved F32LE stereo stream.
 * The dedicated playback thread waits for a full period with snd_pcm_wait(),
 * anchors the period using the device delay, renders exactly one period with
 * ech_core_render(), and writes it out (handling partial writes and
 * underruns). All buffers are preallocated in alsa_start().
 */
#if !defined(__linux__) || !defined(ECHEIA_HAS_ALSA)
typedef int ech_alsa_unused_translation_unit;
#else

#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "echeia_internal.h"

#include <alsa/asoundlib.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ech_alsa_state {
    ech *engine;
    snd_pcm_t *pcm;
    pthread_t thread;
    int thread_started;
    _Atomic int stop;
    float *period_buffer;
    snd_pcm_uframes_t frames;
    uint32_t rate;
} ech_alsa_state;

static void *alsa_thread_main(void *arg) {
    ech_alsa_state *st = (ech_alsa_state *)arg;
    snd_pcm_t *pcm = st->pcm;

    while (!atomic_load_explicit(&st->stop, memory_order_acquire)) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
        if (avail < 0) {
            if (snd_pcm_recover(pcm, (int)avail, 1) < 0) break;
            continue;
        }
        if ((snd_pcm_uframes_t)avail < st->frames) {
            int ready = snd_pcm_wait(pcm, 100);
            if (ready < 0 && ready != -EAGAIN && ready != -EINTR) {
                if (snd_pcm_recover(pcm, ready, 1) < 0) break;
            }
            continue;
        }

        uint64_t anchor = ech_now_ns();
        snd_pcm_sframes_t delay = 0;
        if (snd_pcm_delay(pcm, &delay) == 0 && delay > 0) {
            anchor += (uint64_t)delay * 1000000000ull / st->rate;
        }

        ech_core_render(st->engine, st->period_buffer, st->frames, anchor);

        snd_pcm_uframes_t offset = 0;
        while (offset < st->frames &&
               !atomic_load_explicit(&st->stop, memory_order_acquire)) {
            snd_pcm_sframes_t written = snd_pcm_writei(
                pcm, st->period_buffer + (size_t)offset * 2u,
                st->frames - offset);
            if (written < 0) {
                if (written == -EAGAIN || written == -EINTR) {
                    (void)snd_pcm_wait(pcm, 100);
                    continue;
                }
                if (snd_pcm_recover(pcm, (int)written, 1) < 0) {
                    return NULL;
                }
                continue;
            }
            if (written == 0) {
                (void)snd_pcm_wait(pcm, 100);
                continue;
            }
            offset += (snd_pcm_uframes_t)written;
        }
    }
    return NULL;
}

static int alsa_start(ech *engine, char *err, size_t err_cap) {
    ech_alsa_state *st = (ech_alsa_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "alsa: out of memory");
        return -1;
    }
    st->engine = engine;
    atomic_init(&st->stop, 0);

    const char *device = engine->config.device && engine->config.device[0]
                             ? engine->config.device
                             : "default";

    int rc = snd_pcm_open(&st->pcm, device, SND_PCM_STREAM_PLAYBACK,
                          SND_PCM_NONBLOCK);
    if (rc < 0) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "alsa: cannot open playback device '%s': %s", device,
                     snd_strerror(rc));
        }
        free(st);
        return -1;
    }

    snd_pcm_hw_params_t *params = NULL;
    rc = snd_pcm_hw_params_malloc(&params);
    if (rc < 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: hw params allocation failed: %s",
                     snd_strerror(rc));
        }
        snd_pcm_close(st->pcm);
        free(st);
        return -1;
    }

    int dir = 0;
    unsigned int rate = engine->caps.sample_rate;
    snd_pcm_uframes_t frames = engine->caps.buffer_frames;
    unsigned int periods = 2;

    rc = snd_pcm_hw_params_any(st->pcm, params);
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_access(
            st->pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_format(
            st->pcm, params, SND_PCM_FORMAT_FLOAT_LE);
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_channels(st->pcm, params, 2);
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_rate_near(st->pcm, params, &rate, &dir);
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_period_size_near(
            st->pcm, params, &frames, &dir);
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_set_periods_near(
            st->pcm, params, &periods, &dir);
    }
    if (rc >= 0) {
        snd_pcm_uframes_t buffer_frames = frames * 2u;
        rc = snd_pcm_hw_params_set_buffer_size_near(
            st->pcm, params, &buffer_frames);
    }
    if (rc >= 0) rc = snd_pcm_hw_params(st->pcm, params);

    unsigned int actual_channels = 0;
    unsigned int actual_rate = 0;
    snd_pcm_uframes_t actual_period = 0;
    int verify_dir = 0;
    if (rc >= 0) {
        rc = snd_pcm_hw_params_get_channels(params, &actual_channels);
        if (rc >= 0 && actual_channels != 2) rc = -EINVAL;
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_get_rate(params, &actual_rate, &verify_dir);
        if (rc >= 0 && (actual_rate < ECH_MIN_SAMPLE_RATE ||
                        actual_rate > ECH_MAX_SAMPLE_RATE)) {
            rc = -EINVAL;
        }
    }
    if (rc >= 0) {
        rc = snd_pcm_hw_params_get_period_size(
            params, &actual_period, &verify_dir);
    }
    if (rc >= 0 &&
        (actual_period == 0 || actual_period > (snd_pcm_uframes_t)UINT32_MAX)) {
        rc = -EINVAL;
    }
    snd_pcm_hw_params_free(params);

    if (rc < 0) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "alsa: cannot configure stereo F32LE stream: %s",
                     snd_strerror(rc));
        }
        snd_pcm_close(st->pcm);
        free(st);
        return -1;
    }

    rc = snd_pcm_prepare(st->pcm);
    if (rc < 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: cannot prepare stream: %s",
                     snd_strerror(rc));
        }
        snd_pcm_close(st->pcm);
        free(st);
        return -1;
    }

    st->rate = actual_rate;
    st->frames = actual_period;
    st->period_buffer =
        (float *)calloc((size_t)actual_period * 2u, sizeof(float));
    if (!st->period_buffer) {
        if (err && err_cap) snprintf(err, err_cap, "alsa: out of memory");
        snd_pcm_close(st->pcm);
        free(st);
        return -1;
    }

    engine->caps.sample_rate = actual_rate;
    engine->caps.buffer_frames = (uint32_t)actual_period;

    rc = pthread_create(&st->thread, NULL, alsa_thread_main, st);
    if (rc != 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: cannot start playback thread: %s",
                     strerror(rc));
        }
        snd_pcm_close(st->pcm);
        free(st->period_buffer);
        free(st);
        return -1;
    }
    st->thread_started = 1;
    engine->backend = st;
    return 0;
}

static void alsa_stop(ech *engine) {
    ech_alsa_state *st = (ech_alsa_state *)engine->backend;
    if (!st) return;
    engine->backend = NULL;
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    if (st->thread_started) {
        pthread_join(st->thread, NULL);
    }
    if (st->pcm) {
        snd_pcm_drop(st->pcm);
        snd_pcm_close(st->pcm);
    }
    free(st->period_buffer);
    free(st);
}

const ech_backend_ops ech_alsa_ops = {
    "alsa",
    alsa_start,
    alsa_stop,
};

#endif /* __linux__ && ECHEIA_HAS_ALSA */
