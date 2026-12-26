/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Linux ALSA backend.
 *
 * ALSA is opened non-blocking with an exact interleaved F32LE stereo stream.
 * The dedicated playback thread polls the ALSA descriptors together with a
 * self-pipe wake descriptor (for bounded stop latency), anchors the period
 * using the device delay, renders one period with ech_core_render(), and
 * writes it out (handling partial writes and underruns). It requests
 * best-effort SCHED_FIFO priority and reports unrecoverable runtime errors to
 * ech_backend_error(). All buffers are preallocated in alsa_start().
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
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct ech_alsa_state {
    ech *engine;
    snd_pcm_t *pcm;
    pthread_t thread;
    int thread_started;
    _Atomic int stop;
    /* Startup error gate: the playback thread records its first error in
     * error[], then only publishes it once startup has committed. */
    _Atomic int failed;
    _Atomic int active;
    char error[ECH_REASON_CAPACITY];
    float *period_buffer;
    snd_pcm_uframes_t frames;
    uint32_t rate;
    int wake_pipe[2];
} ech_alsa_state;

static void alsa_report_code(ech_alsa_state *st, const char *context,
                             int code) {
    if (atomic_load_explicit(&st->failed, memory_order_relaxed) == 0) {
        snprintf(st->error, sizeof(st->error), "alsa: %s: %s", context,
                 snd_strerror(code));
        atomic_store_explicit(&st->failed, 1, memory_order_seq_cst);
    }
    /* Sequence both sides with seq_cst so either this thread observes the
     * committed active flag or alsa_start() observes failed and reports. */
    if (atomic_load_explicit(&st->active, memory_order_seq_cst) != 0) {
        ech_backend_report_error(
            st->engine,
            st->error[0] ? st->error : "alsa: unrecoverable playback error");
    }
}

static void alsa_close_wake(ech_alsa_state *st) {
    for (int i = 0; i < 2; ++i) {
        if (st->wake_pipe[i] >= 0) {
            close(st->wake_pipe[i]);
            st->wake_pipe[i] = -1;
        }
    }
}

static void alsa_drain_wake(ech_alsa_state *st) {
    char scratch[32];
    while (read(st->wake_pipe[0], scratch, sizeof(scratch)) > 0) {
    }
}

/* Poll ALSA descriptors plus the stop wake pipe. Returns 1 when stop was
 * requested, 0 on ready/timeout/EINTR, or a negative errno on error. */
static int alsa_wait_ready(ech_alsa_state *st, int timeout_ms) {
    if (atomic_load_explicit(&st->stop, memory_order_acquire)) return 1;
    int count = snd_pcm_poll_descriptors_count(st->pcm);
    if (count < 1 || count > 7) {
        const int rc = snd_pcm_wait(st->pcm, timeout_ms);
        if (atomic_load_explicit(&st->stop, memory_order_acquire)) return 1;
        if (rc < 0 && rc != -EAGAIN && rc != -EINTR) return rc;
        return 0;
    }
    struct pollfd fds[8];
    memset(fds, 0, sizeof(fds));
    count = snd_pcm_poll_descriptors(st->pcm, fds, (unsigned int)count);
    if (count < 0) return count;
    if (count > 7) return 0;
    const int wake_index = count;
    fds[wake_index].fd = st->wake_pipe[0];
    fds[wake_index].events = POLLIN;
    int ready;
    do {
        ready = poll(fds, (nfds_t)(count + 1), timeout_ms);
    } while (ready < 0 && errno == EINTR &&
             !atomic_load_explicit(&st->stop, memory_order_acquire));
    if (atomic_load_explicit(&st->stop, memory_order_acquire)) return 1;
    if (ready < 0) return -errno;
    if (ready == 0) return 0;
    if (fds[wake_index].revents & POLLIN) {
        alsa_drain_wake(st);
        return 1;
    }
    unsigned short revents = 0;
    const int prc = snd_pcm_poll_descriptors_revents(
        st->pcm, fds, (unsigned int)count, &revents);
    if (prc < 0) return prc;
    if (revents & (POLLERR | POLLNVAL | POLLHUP)) return -EIO;
    return 0;
}

static void *alsa_thread_main(void *arg) {
    ech_alsa_state *st = (ech_alsa_state *)arg;
    snd_pcm_t *pcm = st->pcm;

    struct sched_param sched;
    memset(&sched, 0, sizeof(sched));
    sched.sched_priority = 70;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sched);

    while (!atomic_load_explicit(&st->stop, memory_order_acquire)) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(pcm);
        if (avail < 0) {
            if (snd_pcm_recover(pcm, (int)avail, 1) < 0) {
                alsa_report_code(st, "unrecoverable playback error", (int)avail);
                break;
            }
            continue;
        }
        if ((snd_pcm_uframes_t)avail < st->frames) {
            int wait_rc = alsa_wait_ready(st, 100);
            if (wait_rc > 0) break;
            if (wait_rc < 0 &&
                snd_pcm_recover(pcm, wait_rc, 1) < 0) {
                alsa_report_code(st, "unrecoverable wait error", wait_rc);
                break;
            }
            continue;
        }

        uint64_t anchor = ech_now_ns();
        snd_pcm_sframes_t delay = 0;
        if (snd_pcm_delay(pcm, &delay) == 0 && delay > 0) {
            const uint64_t max_frames =
                ((uint64_t)st->rate * ECH_PW_MAX_AHEAD_NS) / 1000000000ull;
            uint64_t d = (uint64_t)delay;
            if (d > max_frames) d = max_frames;
            anchor += d * 1000000000ull / st->rate;
        }

        (void)ech_transport_render(st->engine, st->period_buffer,
                                   (uint32_t)st->frames, anchor);

        snd_pcm_uframes_t offset = 0;
        int stopped = 0;
        while (offset < st->frames &&
               !atomic_load_explicit(&st->stop, memory_order_acquire)) {
            snd_pcm_sframes_t written = snd_pcm_writei(
                pcm, st->period_buffer + (size_t)offset * 2u,
                st->frames - offset);
            if (written < 0) {
                if (written == -EAGAIN || written == -EINTR) {
                    const int wait_rc = alsa_wait_ready(st, 100);
                    if (wait_rc > 0) {
                        stopped = 1;
                        break;
                    }
                    if (wait_rc < 0 &&
                        snd_pcm_recover(pcm, wait_rc, 1) < 0) {
                        alsa_report_code(st, "unrecoverable wait error",
                                         wait_rc);
                        return NULL;
                    }
                    continue;
                }
                if (snd_pcm_recover(pcm, (int)written, 1) < 0) {
                    alsa_report_code(st, "unrecoverable write error",
                                     (int)written);
                    return NULL;
                }
                continue;
            }
            if (written == 0) {
                const int wait_rc = alsa_wait_ready(st, 100);
                if (wait_rc > 0) {
                    stopped = 1;
                    break;
                }
                continue;
            }
            offset += (snd_pcm_uframes_t)written;
        }
        if (stopped) break;
    }
    return NULL;
}

static int alsa_prepare(ech *engine, char *err, size_t err_cap) {
    ech_alsa_state *st = (ech_alsa_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "alsa: out of memory");
        return -1;
    }
    st->engine = engine;
    st->wake_pipe[0] = -1;
    st->wake_pipe[1] = -1;
    atomic_init(&st->stop, 0);
    atomic_init(&st->failed, 0);
    atomic_init(&st->active, 0);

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
        (actual_period == 0 ||
         actual_period > (snd_pcm_uframes_t)UINT32_MAX ||
         actual_period > (snd_pcm_uframes_t)ECH_MAX_RENDER_FRAMES ||
         actual_period > (snd_pcm_uframes_t)(SIZE_MAX / (2u * sizeof(float))))) {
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

    if (pipe(st->wake_pipe) != 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: cannot create wake pipe: %s",
                     strerror(errno));
        }
        snd_pcm_close(st->pcm);
        free(st->period_buffer);
        free(st);
        return -1;
    }
    int pipe_ok = 1;
    for (int i = 0; i < 2; ++i) {
        const int flags = fcntl(st->wake_pipe[i], F_GETFL, 0);
        if (flags < 0 ||
            fcntl(st->wake_pipe[i], F_SETFL, flags | O_NONBLOCK) != 0) {
            pipe_ok = 0;
        }
    }
    if (!pipe_ok) {
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: cannot configure wake pipe: %s",
                     strerror(errno));
        }
        alsa_close_wake(st);
        snd_pcm_close(st->pcm);
        free(st->period_buffer);
        free(st);
        return -1;
    }

    /* Commit negotiated capabilities before activation can start callbacks.
     * ech_try_start_backend() rolls caps back if activation still fails. */
    engine->caps.sample_rate = actual_rate;
    engine->caps.buffer_frames = (uint32_t)actual_period;
    engine->backend = st;
    return 0;
}

static int alsa_activate(ech *engine, char *err, size_t err_cap) {
    ech_alsa_state *st = (ech_alsa_state *)engine->backend;
    if (!st) return -1;
    atomic_store_explicit(&st->active, 1, memory_order_seq_cst);
    const int rc = pthread_create(&st->thread, NULL, alsa_thread_main, st);
    if (rc != 0) {
        atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
        if (err && err_cap) {
            snprintf(err, err_cap, "alsa: cannot start playback thread: %s",
                     strerror(rc));
        }
        return -1;
    }
    st->thread_started = 1;
    if (atomic_load_explicit(&st->failed, memory_order_seq_cst) != 0) {
        ech_backend_report_error(
            engine,
            st->error[0] ? st->error : "alsa: unrecoverable playback error");
    }
    return 0;
}

static void alsa_stop(ech *engine) {
    ech_alsa_state *st = (ech_alsa_state *)engine->backend;
    if (!st) return;
    atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    if (st->wake_pipe[1] >= 0) {
        const char byte = 1;
        (void)write(st->wake_pipe[1], &byte, 1);
    }
    if (st->thread_started) {
        pthread_join(st->thread, NULL);
        st->thread_started = 0;
    }
    if (st->pcm) snd_pcm_drop(st->pcm);
}

static void alsa_dispose(ech *engine) {
    ech_alsa_state *st = (ech_alsa_state *)engine->backend;
    if (!st) return;
    engine->backend = NULL;
    atomic_store_explicit(&st->active, 0, memory_order_seq_cst);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    if (st->wake_pipe[1] >= 0) {
        const char byte = 1;
        (void)write(st->wake_pipe[1], &byte, 1);
    }
    if (st->thread_started) {
        pthread_join(st->thread, NULL);
        st->thread_started = 0;
    }
    alsa_close_wake(st);
    if (st->pcm) {
        snd_pcm_drop(st->pcm);
        snd_pcm_close(st->pcm);
        st->pcm = NULL;
    }
    free(st->period_buffer);
    free(st);
}

const ech_backend_ops ech_alsa_ops = {
    "alsa",
    alsa_prepare,
    alsa_activate,
    alsa_stop,
    alsa_dispose,
};

#endif /* __linux__ && ECHEIA_HAS_ALSA */
