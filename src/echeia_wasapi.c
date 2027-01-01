/* SPDX-License-Identifier: MPL-2.0 */
/*
 * Windows WASAPI shared-mode backend.
 *
 * All COM setup and teardown happen on the dedicated playback thread. On
 * Windows 10+ the backend prefers IAudioClient3 shared streams with an engine
 * period close to the requested buffer size, falling back to the
 * IAudioClient event-driven shared stream. The playback thread waits on the
 * buffer-ready and stop events, renders through the host callback into a
 * preallocated float stereo buffer, and converts to the negotiated device
 * format (F32, S16, or S32) without allocating.
 */
#include "echeia_backend.h"

#if !defined(_WIN32) || !defined(ECHEIA_HAS_WASAPI)
typedef int ech_wasapi_unused_translation_unit;
const ech_backend_ops *ech_wasapi_backend_factory(void) { return NULL; }
#else

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0A00
#endif
#if !defined(NTDDI_VERSION)
#define NTDDI_VERSION 0x0A000000
#endif

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <objbase.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ECH_WASAPI_ERROR_CAP 256u
#define ECH_WASAPI_START_TIMEOUT_MS 3000u
#define ECH_WASAPI_STOP_TIMEOUT_MS 3000u
/* Keep the handful of WASAPI GUIDs local so C11 builds do not depend on
 * initguid.h / uuid.lib symbol emission quirks across Windows toolchains. */
static const GUID ech_guid_clsid_mmdevice_enumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const GUID ech_guid_iid_mmdevice_enumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const GUID ech_guid_iid_iaudio_client = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 }
};
static const GUID ech_guid_iid_iaudio_client3 = {
    0x7ed4ee07, 0x8e67, 0x4cd4, { 0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42 }
};
static const GUID ech_guid_iid_iaudio_render_client = {
    0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 }
};
static const GUID ech_guid_ksdataformat_subtype_pcm = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};
static const GUID ech_guid_ksdataformat_subtype_ieee_float = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};

#define ECH_WAVE_FORMAT_PCM 0x0001u
#define ECH_WAVE_FORMAT_IEEE_FLOAT 0x0003u
#define ECH_WAVE_FORMAT_EXTENSIBLE 0xfffeu

enum ech_wave_format_kind {
    ECH_WAVE_UNKNOWN = 0,
    ECH_WAVE_F32 = 1,
    ECH_WAVE_S16 = 2,
    ECH_WAVE_S32 = 3
};

/* Deliberately local to the backend seam instead of sharing core internals. */
static inline float wasapi_clean_f32(float value) {
    if (!isfinite(value)) return 0.0f;
    if (value > -FLT_MIN && value < FLT_MIN) return 0.0f;
    return value;
}

static inline int16_t wasapi_float_to_s16(float value) {
    if (isnan(value)) return 0;
    const double scaled = (double)value * 32768.0;
    if (scaled >= 32767.0) return INT16_MAX;
    if (scaled <= -32768.0) return INT16_MIN;
    return (int16_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

static inline int32_t wasapi_float_to_s32(float value) {
    if (isnan(value)) return 0;
    const double scaled = (double)value * 2147483648.0;
    if (scaled >= 2147483647.0) return INT32_MAX;
    if (scaled <= -2147483648.0) return INT32_MIN;
    return (int32_t)(scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
}

static enum ech_wave_format_kind wasapi_classify_wave_format(
    uint16_t base_tag, uint16_t bits_per_sample) {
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

typedef struct ech_wasapi_state {
    ech_backend_host host;
    ech_backend_config config;
    IMMDeviceEnumerator *enumerator;
    IMMDevice *device;
    IAudioClient *client;
    IAudioRenderClient *render;
    WAVEFORMATEX *format;
    float *mix_buffer;
    UINT32 buffer_frames;
    uint32_t rate;
    enum ech_wave_format_kind format_kind;

    HANDLE ready_event;
    HANDLE buffer_event;
    HANDLE stop_event;
    HANDLE activate_event;
    HANDLE thread;
    _Atomic int setup_ok;
    _Atomic int error_lock;
    char error[ECH_WASAPI_ERROR_CAP];
    _Atomic int stop;
    _Atomic int active;
    _Atomic int started;
    _Atomic int refs;
    int thread_joined;
} ech_wasapi_state;

static void wasapi_error_lock(ech_wasapi_state *st) {
    while (atomic_exchange_explicit(&st->error_lock, 1,
                                    memory_order_acquire) != 0) {
    }
}

static void wasapi_error_unlock(ech_wasapi_state *st) {
    atomic_store_explicit(&st->error_lock, 0, memory_order_release);
}

static void wasapi_set_error_format(ech_wasapi_state *st, const char *format,
                                    ...) {
    wasapi_error_lock(st);
    if (!st->error[0]) {
        va_list args;
        va_start(args, format);
        vsnprintf(st->error, sizeof(st->error), format, args);
        va_end(args);
    }
    wasapi_error_unlock(st);
}

static void wasapi_set_error(ech_wasapi_state *st, const char *what,
                             HRESULT hr) {
    wasapi_set_error_format(st, "wasapi: %s (0x%08lX)", what,
                            (unsigned long)hr);
}

static enum ech_wave_format_kind wasapi_format_kind(
    const WAVEFORMATEX *fmt) {
    if (!fmt || fmt->nChannels != 2) return ECH_WAVE_UNKNOWN;
    uint16_t base_tag = fmt->wFormatTag;
    if (base_tag == ECH_WAVE_FORMAT_EXTENSIBLE) {
        if (fmt->cbSize < 22u) return ECH_WAVE_UNKNOWN;
        const WAVEFORMATEXTENSIBLE *ext =
            (const WAVEFORMATEXTENSIBLE *)fmt;
        if (IsEqualGUID(&ext->SubFormat,
                        &ech_guid_ksdataformat_subtype_ieee_float)) {
            base_tag = ECH_WAVE_FORMAT_IEEE_FLOAT;
        } else if (IsEqualGUID(&ext->SubFormat,
                               &ech_guid_ksdataformat_subtype_pcm)) {
            base_tag = ECH_WAVE_FORMAT_PCM;
        } else {
            return ECH_WAVE_UNKNOWN;
        }
    }
    return wasapi_classify_wave_format(base_tag, fmt->wBitsPerSample);
}

static void wasapi_release_com(ech_wasapi_state *st) {
    if (st->render) {
        st->render->lpVtbl->Release(st->render);
        st->render = NULL;
    }
    if (st->client) {
        st->client->lpVtbl->Release(st->client);
        st->client = NULL;
    }
    if (st->device) {
        st->device->lpVtbl->Release(st->device);
        st->device = NULL;
    }
    if (st->enumerator) {
        st->enumerator->lpVtbl->Release(st->enumerator);
        st->enumerator = NULL;
    }
}

static void wasapi_convert(const float *src, UINT32 frames, BYTE *dst,
                           enum ech_wave_format_kind kind) {
    const size_t count = (size_t)frames * 2u;
    if (kind == ECH_WAVE_F32) {
        for (size_t i = 0; i < count; ++i) {
            ((float *)dst)[i] = wasapi_clean_f32(src[i]);
        }
        return;
    }
    if (kind == ECH_WAVE_S16) {
        int16_t *out = (int16_t *)dst;
        for (size_t i = 0; i < count; ++i) {
            out[i] = wasapi_float_to_s16(wasapi_clean_f32(src[i]));
        }
        return;
    }
    if (kind == ECH_WAVE_S32) {
        int32_t *out = (int32_t *)dst;
        for (size_t i = 0; i < count; ++i) {
            out[i] = wasapi_float_to_s32(wasapi_clean_f32(src[i]));
        }
    }
}

static int wasapi_open_device(ech_wasapi_state *st) {
    HRESULT hr = CoCreateInstance(&ech_guid_clsid_mmdevice_enumerator, NULL,
                                  CLSCTX_ALL,
                                  &ech_guid_iid_mmdevice_enumerator,
                                  (void **)&st->enumerator);
    if (FAILED(hr)) {
        wasapi_set_error(st, "CoCreateInstance(MMDeviceEnumerator)", hr);
        return -1;
    }

    const char *device_name = st->config.device;
    if (device_name && device_name[0]) {
        wchar_t wide[512];
        const int n = MultiByteToWideChar(
            CP_UTF8, 0, device_name, -1, wide,
            (int)(sizeof(wide) / sizeof(wide[0])));
        if (n <= 0) {
            wasapi_set_error_format(st, "wasapi: device name conversion failed");
            return -1;
        }
        hr = st->enumerator->lpVtbl->GetDevice(st->enumerator, wide,
                                               &st->device);
        if (FAILED(hr)) {
            wasapi_set_error_format(st,
                                    "wasapi: device '%s' not found (0x%08lX)",
                                    device_name, (unsigned long)hr);
            return -1;
        }
    } else {
        hr = st->enumerator->lpVtbl->GetDefaultAudioEndpoint(
            st->enumerator, eRender, eConsole, &st->device);
        if (FAILED(hr)) {
            wasapi_set_error(st, "GetDefaultAudioEndpoint", hr);
            return -1;
        }
    }

    hr = st->device->lpVtbl->Activate(st->device,
                                      &ech_guid_iid_iaudio_client,
                                      CLSCTX_ALL, NULL,
                                      (void **)&st->client);
    if (FAILED(hr)) {
        wasapi_set_error(st, "IMMDevice::Activate", hr);
        return -1;
    }
    return 0;
}

static int wasapi_configure_format(ech_wasapi_state *st, WAVEFORMATEX *mix) {
    WAVEFORMATEX *closest = NULL;
    int result = -1;

    WAVEFORMATEXTENSIBLE requested;
    memset(&requested, 0, sizeof(requested));
    requested.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    requested.Format.nChannels = 2;
    requested.Format.nSamplesPerSec = st->config.sample_rate;
    requested.Format.wBitsPerSample = 32;
    requested.Format.nBlockAlign = 8;
    requested.Format.nAvgBytesPerSec =
        (DWORD)st->config.sample_rate * 8u;
    requested.Format.cbSize =
        (WORD)(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX));
    requested.Samples.wValidBitsPerSample = 32;
    requested.dwChannelMask = 3u;
    requested.SubFormat = ech_guid_ksdataformat_subtype_ieee_float;

    HRESULT hr = st->client->lpVtbl->IsFormatSupported(
        st->client, AUDCLNT_SHAREMODE_SHARED,
        (const WAVEFORMATEX *)&requested, &closest);

    const WAVEFORMATEX *chosen = NULL;
    if (hr == S_OK) {
        chosen = (const WAVEFORMATEX *)&requested;
    } else if (hr == S_FALSE && closest &&
               wasapi_format_kind(closest) != ECH_WAVE_UNKNOWN) {
        chosen = closest;
    } else if (wasapi_format_kind(mix) != ECH_WAVE_UNKNOWN) {
        chosen = mix;
    }

    if (!chosen || chosen->nChannels != 2 || chosen->nSamplesPerSec == 0 ||
        chosen->nSamplesPerSec > ECH_MAX_SAMPLE_RATE ||
        chosen->nSamplesPerSec < ECH_MIN_SAMPLE_RATE) {
        wasapi_set_error_format(
            st,
            "wasapi: unsupported mix format (channels=%u, bits=%u, rate=%lu)",
            (unsigned)mix->nChannels, (unsigned)mix->wBitsPerSample,
            (unsigned long)mix->nSamplesPerSec);
        goto done;
    }

    const enum ech_wave_format_kind kind = wasapi_format_kind(chosen);
    if (kind == ECH_WAVE_UNKNOWN) {
        wasapi_set_error_format(
            st,
            "wasapi: unsupported sample format (tag=0x%04X, bits=%u)",
            (unsigned)chosen->wFormatTag,
            (unsigned)chosen->wBitsPerSample);
        goto done;
    }

    if (chosen->cbSize > 512) {
        wasapi_set_error_format(st, "wasapi: format extension too large");
        goto done;
    }
    const size_t format_size = sizeof(WAVEFORMATEX) + chosen->cbSize;
    st->format = (WAVEFORMATEX *)calloc(1, format_size);
    if (!st->format) {
        wasapi_set_error_format(st, "wasapi: out of memory");
        goto done;
    }
    memcpy(st->format, chosen, format_size);
    st->format_kind = kind;
    st->rate = st->format->nSamplesPerSec;
    result = 0;

done:
    if (closest) CoTaskMemFree(closest);
    CoTaskMemFree(mix);
    return result;
}

static int wasapi_try_client3_period(ech_wasapi_state *st) {
    IAudioClient3 *client3 = NULL;
    HRESULT hr = st->client->lpVtbl->QueryInterface(
        st->client, &ech_guid_iid_iaudio_client3, (void **)&client3);
    if (FAILED(hr) || !client3) return 0;

    int initialized = 0;
    UINT32 default_period = 0, fundamental = 0;
    UINT32 min_period = 0, max_period = 0;
    hr = client3->lpVtbl->GetSharedModeEnginePeriod(
        client3, st->format, &default_period, &fundamental,
        &min_period, &max_period);
    if (SUCCEEDED(hr) && fundamental > 0 &&
        min_period >= fundamental && max_period >= min_period) {
        const UINT32 target = st->config.buffer_frames;
        UINT32 period = default_period;
        if (target < min_period) {
            period = min_period;
        } else if (target > max_period) {
            period = max_period;
        } else {
            const UINT32 steps = (target - min_period) / fundamental;
            period = min_period + steps * fundamental;
            if (period > max_period) period = max_period;
        }
        if (period >= min_period && period <= max_period) {
            hr = client3->lpVtbl->InitializeSharedAudioStream(
                client3, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                period, st->format, NULL);
            if (SUCCEEDED(hr)) initialized = 1;
        }
    }
    client3->lpVtbl->Release(client3);
    return initialized;
}

static int wasapi_initialize_client(ech_wasapi_state *st) {
    if (wasapi_try_client3_period(st)) return 0;

    REFERENCE_TIME duration =
        (REFERENCE_TIME)(((uint64_t)st->config.buffer_frames *
                          10000000ull) /
                         st->rate);
    if (duration <= 0) duration = 100000;
    REFERENCE_TIME default_period = 0;
    REFERENCE_TIME min_period = 0;
    if (SUCCEEDED(st->client->lpVtbl->GetDevicePeriod(
            st->client, &default_period, &min_period)) &&
        default_period > 0 && duration < default_period) {
        duration = default_period;
    }
    const HRESULT hr = st->client->lpVtbl->Initialize(
        st->client, AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, duration, 0, st->format, NULL);
    if (FAILED(hr)) {
        wasapi_set_error(st, "IAudioClient::Initialize", hr);
        return -1;
    }
    return 0;
}

static int wasapi_configure_buffer(ech_wasapi_state *st) {
    HRESULT hr = st->client->lpVtbl->SetEventHandle(st->client,
                                                     st->buffer_event);
    if (FAILED(hr)) {
        wasapi_set_error(st, "SetEventHandle", hr);
        return -1;
    }

    hr = st->client->lpVtbl->GetBufferSize(st->client,
                                           &st->buffer_frames);
    if (FAILED(hr) || st->buffer_frames == 0) {
        wasapi_set_error(st, "GetBufferSize", FAILED(hr) ? hr : E_FAIL);
        return -1;
    }
    if (st->buffer_frames > ECH_MAX_RENDER_FRAMES) {
        wasapi_set_error_format(st,
                                "wasapi: device buffer size %lu is too large",
                                (unsigned long)st->buffer_frames);
        return -1;
    }

    hr = st->client->lpVtbl->GetService(
        st->client, &ech_guid_iid_iaudio_render_client, (void **)&st->render);
    if (FAILED(hr)) {
        wasapi_set_error(st, "GetService(IAudioRenderClient)", hr);
        return -1;
    }

    st->mix_buffer = (float *)calloc((size_t)st->buffer_frames * 2u,
                                      sizeof(float));
    if (!st->mix_buffer) {
        wasapi_set_error_format(st, "wasapi: out of memory");
        return -1;
    }
    return 0;
}

static int wasapi_setup_stream(ech_wasapi_state *st) {
    if (wasapi_open_device(st) != 0) return -1;

    WAVEFORMATEX *mix = NULL;
    const HRESULT hr = st->client->lpVtbl->GetMixFormat(st->client, &mix);
    if (FAILED(hr) || !mix) {
        if (mix) CoTaskMemFree(mix);
        wasapi_set_error(st, "GetMixFormat", FAILED(hr) ? hr : E_FAIL);
        return -1;
    }
    if (wasapi_configure_format(st, mix) != 0) return -1;
    if (wasapi_initialize_client(st) != 0) return -1;
    return wasapi_configure_buffer(st);
}

static void wasapi_free_state(ech_wasapi_state *st);
static void wasapi_state_release(ech_wasapi_state *st);

static DWORD WINAPI wasapi_thread_main(LPVOID arg) {
    ech_wasapi_state *st = (ech_wasapi_state *)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com_initialized = SUCCEEDED(co);
    if (!com_initialized) {
        wasapi_set_error_format(st,
                                "wasapi: CoInitializeEx failed (0x%08lX)",
                                (unsigned long)co);
        SetEvent(st->ready_event);
        wasapi_state_release(st);
        return 1;
    }

    if (wasapi_setup_stream(st) != 0) {
        SetEvent(st->ready_event);
        wasapi_release_com(st);
        CoUninitialize();
        wasapi_state_release(st);
        return 1;
    }

    atomic_store_explicit(&st->setup_ok, 1, memory_order_release);
    SetEvent(st->ready_event);

    int runtime_error = 0;
    while (!atomic_load_explicit(&st->stop, memory_order_acquire) &&
           !atomic_load_explicit(&st->active, memory_order_acquire)) {
        HANDLE gate[2] = { st->stop_event, st->activate_event };
        DWORD wait = WaitForMultipleObjects(2, gate, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_OBJECT_0 + 1) break;
        if (wait == WAIT_FAILED) {
            wasapi_set_error_format(
                st, "wasapi: activation wait failed (0x%08lX)",
                (unsigned long)GetLastError());
            runtime_error = 1;
            break;
        }
    }
    if (!runtime_error &&
        !atomic_load_explicit(&st->stop, memory_order_acquire) &&
        atomic_load_explicit(&st->active, memory_order_acquire)) {
        HANDLE handles[2];
        handles[0] = st->stop_event;
        handles[1] = st->buffer_event;

        while (!atomic_load_explicit(&st->stop, memory_order_acquire)) {
            const DWORD wait =
                WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (wait == WAIT_OBJECT_0) break;
            if (wait == WAIT_FAILED) {
                wasapi_set_error_format(
                    st, "wasapi: WaitForMultipleObjects failed (0x%08lX)",
                    (unsigned long)GetLastError());
                runtime_error = 1;
                break;
            }
            if (wait != WAIT_OBJECT_0 + 1) {
                wasapi_set_error_format(
                    st, "wasapi: unexpected wait result (%lu)",
                    (unsigned long)wait);
                runtime_error = 1;
                break;
            }
            if (atomic_load_explicit(&st->stop, memory_order_acquire)) {
                break;
            }

            UINT32 padding = 0;
            HRESULT hr = st->client->lpVtbl->GetCurrentPadding(
                st->client, &padding);
            if (FAILED(hr)) {
                wasapi_set_error(st, "IAudioClient::GetCurrentPadding", hr);
                runtime_error = 1;
                break;
            }
            if (padding >= st->buffer_frames) continue;
            const UINT32 frames = st->buffer_frames - padding;

            uint64_t anchor = ech_now_ns();
            anchor +=
                (uint64_t)padding * 1000000000ull / (uint64_t)st->rate;

            (void)st->host.render(st->host.context, st->mix_buffer, frames,
                                  anchor);

            BYTE *device_data = NULL;
            hr = st->render->lpVtbl->GetBuffer(st->render, frames,
                                               &device_data);
            if (FAILED(hr) || !device_data) {
                wasapi_set_error(st, "IAudioRenderClient::GetBuffer",
                                 FAILED(hr) ? hr : E_FAIL);
                runtime_error = 1;
                break;
            }
            wasapi_convert(st->mix_buffer, frames, device_data,
                           st->format_kind);
            hr = st->render->lpVtbl->ReleaseBuffer(st->render, frames, 0);
            if (FAILED(hr)) {
                wasapi_set_error(st, "IAudioRenderClient::ReleaseBuffer",
                                 hr);
                runtime_error = 1;
                break;
            }
        }
    }

    if (runtime_error) {
        st->host.report_error(
            st->host.context,
            st->error[0] ? st->error : "wasapi: playback failed");
    }
    if (st->client &&
        atomic_load_explicit(&st->started, memory_order_acquire)) {
        st->client->lpVtbl->Stop(st->client);
    }
    wasapi_release_com(st);
    if (com_initialized) CoUninitialize();
    wasapi_state_release(st);
    return 0;
}

static void wasapi_free_state(ech_wasapi_state *st) {
    if (!st) return;
    if (st->format) free(st->format);
    if (st->mix_buffer) free(st->mix_buffer);
    if (st->ready_event) CloseHandle(st->ready_event);
    if (st->buffer_event) CloseHandle(st->buffer_event);
    if (st->stop_event) CloseHandle(st->stop_event);
    if (st->activate_event) CloseHandle(st->activate_event);
    if (st->thread) CloseHandle(st->thread);
    free(st);
}

static void wasapi_state_release(ech_wasapi_state *st) {
    if (!st) return;
    if (atomic_fetch_sub_explicit(&st->refs, 1, memory_order_acq_rel) == 1) {
        wasapi_free_state(st);
    }
}

static int wasapi_prepare(const ech_backend_config *config,
                          const ech_backend_host *host,
                          ech_backend_caps *caps, void **state_out,
                          char *err, size_t err_cap) {
    if (!config || !host || !caps || !state_out) return -1;
    ech_wasapi_state *st = (ech_wasapi_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "wasapi: out of memory");
        return -1;
    }
    st->host = *host;
    st->config = *config;
    atomic_init(&st->stop, 0);
    atomic_init(&st->setup_ok, 0);
    atomic_init(&st->error_lock, 0);
    atomic_init(&st->active, 0);
    atomic_init(&st->started, 0);
    atomic_init(&st->refs, 1);

    st->ready_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    st->buffer_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    st->stop_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    st->activate_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!st->ready_event || !st->buffer_event || !st->stop_event ||
        !st->activate_event) {
        if (err && err_cap) {
            snprintf(err, err_cap, "wasapi: event creation failed");
        }
        wasapi_free_state(st);
        return -1;
    }

    /* One reference belongs to this caller and one to the playback thread.
     * Whichever finishes last frees the state, so a timed-out startup or stop
     * can return without racing the thread. */
    atomic_store_explicit(&st->refs, 2, memory_order_relaxed);
    st->thread = CreateThread(NULL, 0, wasapi_thread_main, st, 0, NULL);
    if (!st->thread) {
        atomic_store_explicit(&st->refs, 1, memory_order_relaxed);
        if (err && err_cap) {
            snprintf(err, err_cap, "wasapi: CreateThread failed");
        }
        wasapi_free_state(st);
        return -1;
    }

    const DWORD wait =
        WaitForSingleObject(st->ready_event, ECH_WASAPI_START_TIMEOUT_MS);
    if (wait == WAIT_TIMEOUT) {
        atomic_store_explicit(&st->stop, 1, memory_order_release);
        if (st->stop_event) SetEvent(st->stop_event);
        if (st->activate_event) SetEvent(st->activate_event);
        if (err && err_cap) {
            snprintf(err, err_cap, "wasapi: audio stream initialization timed out");
        }
        wasapi_state_release(st);
        return -1;
    }
    const int ok = wait == WAIT_OBJECT_0 &&
                   atomic_load_explicit(&st->setup_ok,
                                        memory_order_acquire) != 0;
    if (!ok) {
        char message[ECH_WASAPI_ERROR_CAP];
        message[0] = '\0';
        if (wait == WAIT_OBJECT_0) {
            wasapi_error_lock(st);
            snprintf(message, sizeof(message), "%s", st->error);
            wasapi_error_unlock(st);
        }
        atomic_store_explicit(&st->stop, 1, memory_order_release);
        if (st->stop_event) SetEvent(st->stop_event);
        if (err && err_cap) {
            if (message[0]) {
                snprintf(err, err_cap, "%s", message);
            } else {
                snprintf(err, err_cap,
                         "wasapi: audio stream initialization failed");
            }
        }
        wasapi_state_release(st);
        return -1;
    }

    caps->sample_rate = st->rate;
    caps->buffer_frames = st->buffer_frames;
    *state_out = st;
    return 0;
}

static int wasapi_activate(void *state, char *err, size_t err_cap) {
    ech_wasapi_state *st = (ech_wasapi_state *)state;
    if (!st || !st->client) return -1;
    HRESULT hr = st->client->lpVtbl->Start(st->client);
    if (FAILED(hr)) {
        wasapi_set_error(st, "IAudioClient::Start", hr);
        if (err && err_cap) {
            snprintf(err, err_cap, "%s",
                     st->error[0] ? st->error : "wasapi: Start failed");
        }
        return -1;
    }
    atomic_store_explicit(&st->started, 1, memory_order_release);
    atomic_store_explicit(&st->active, 1, memory_order_release);
    if (st->activate_event) SetEvent(st->activate_event);
    return 0;
}

static void wasapi_stop(void *state) {
    ech_wasapi_state *st = (ech_wasapi_state *)state;
    if (!st) return;
    atomic_store_explicit(&st->active, 0, memory_order_release);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    if (st->stop_event) SetEvent(st->stop_event);
    if (st->thread && !st->thread_joined) {
        if (WaitForSingleObject(st->thread, ECH_WASAPI_STOP_TIMEOUT_MS) ==
            WAIT_OBJECT_0) {
            st->thread_joined = 1;
        }
    }
}

static void wasapi_destroy(void *state) {
    ech_wasapi_state *st = (ech_wasapi_state *)state;
    if (!st) return;
    wasapi_stop(st);
    wasapi_state_release(st);
}

static const ech_backend_ops ech_wasapi_ops = {
    .name = "wasapi",
    .prepare = wasapi_prepare,
    .activate = wasapi_activate,
    .stop = wasapi_stop,
    .destroy = wasapi_destroy,
};

const ech_backend_ops *ech_wasapi_backend_factory(void) {
    return &ech_wasapi_ops;
}

#endif /* _WIN32 && ECHEIA_HAS_WASAPI */
