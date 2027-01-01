/* SPDX-License-Identifier: MPL-2.0 */
/*
 * macOS CoreAudio backend.
 *
 * A default-output AudioUnit is configured for interleaved stereo float32 at
 * the requested sample rate and driven by CoreAudio's real-time render
 * callback. The callback renders through a preallocated temporary buffer
 * (handling arbitrary frame counts in chunks), copies to the AudioBufferList
 * layout, and derives timestamps from the supplied host time. All setup and
 * allocation occur in prepare(); the callback performs no allocation, locks,
 * I/O, or blocking calls.
 */
#include "echeia_backend.h"

#if !defined(__APPLE__) || !defined(ECHEIA_HAS_COREAUDIO)
typedef int ech_coreaudio_unused_translation_unit;
const ech_backend_ops *ech_coreaudio_backend_factory(void) { return NULL; }
#else

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ECH_CA_LAYOUT_NONE 0
#define ECH_CA_LAYOUT_INTERLEAVED 1
#define ECH_CA_LAYOUT_PLANAR 2

static inline int ca_layout_kind(uint32_t buffer_count) {
    if (buffer_count == 0) return ECH_CA_LAYOUT_NONE;
    return buffer_count == 1 ? ECH_CA_LAYOUT_INTERLEAVED : ECH_CA_LAYOUT_PLANAR;
}

static inline uint32_t ca_copy_interleaved(const float *src, uint32_t frames,
                                           float *dst, uint32_t frame_offset,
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

static inline void ca_copy_channel(const float *src, uint32_t frames,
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

static inline void ca_zero_channel(float *dst, uint32_t frames,
                                   uint32_t frame_offset,
                                   uint32_t capacity_frames) {
    if (!dst || frame_offset >= capacity_frames) return;
    uint32_t n = frames;
    if (n > capacity_frames - frame_offset) {
        n = capacity_frames - frame_offset;
    }
    memset(dst + frame_offset, 0, (size_t)n * sizeof(float));
}

static inline uint32_t ca_reported_bytes(uint32_t frames,
                                         uint32_t bytes_per_frame) {
    if (bytes_per_frame == 0 || frames > UINT32_MAX / bytes_per_frame) {
        return UINT32_MAX;
    }
    return frames * bytes_per_frame;
}

/* Kept local to the backend seam rather than sharing core internals. */
static inline uint64_t ca_frame_offset_ns(uint32_t frame_offset,
                                          uint32_t sample_rate) {
    if (sample_rate == 0) return 0;
    const uint64_t frames = (uint64_t)frame_offset;
    const uint64_t whole = frames / (uint64_t)sample_rate;
    const uint64_t rem = frames % (uint64_t)sample_rate;
    return whole * 1000000000ull +
           (rem * 1000000000ull) / (uint64_t)sample_rate;
}

typedef struct ech_coreaudio_state {
    ech_backend_host host;
    AudioComponentInstance unit;
    float *scratch;
    UInt32 scratch_frames;
    uint32_t sample_rate;
    uint64_t timebase_numer;
    uint64_t timebase_denom;
    _Atomic int running;
    int unit_initialized;
    int started;
    int device_listener_installed;
    AudioObjectPropertyAddress device_address;
} ech_coreaudio_state;

static uint64_t ca_base_anchor_ns(const ech_coreaudio_state *st,
                                  const AudioTimeStamp *timestamp) {
    if (timestamp &&
        (timestamp->mFlags & kAudioTimeStampHostTimeValid) &&
        st->timebase_denom != 0) {
        return (uint64_t)(((__uint128_t)timestamp->mHostTime *
                           (__uint128_t)st->timebase_numer) /
                          (__uint128_t)st->timebase_denom);
    }
    return ech_now_ns();
}

static int ca_bind_output_buffers(AudioBufferList *ioData, int layout,
                                  AudioBuffer **interleaved,
                                  AudioBuffer **left, AudioBuffer **right,
                                  UInt32 *cap_left, UInt32 *cap_right) {
    if (layout == ECH_CA_LAYOUT_INTERLEAVED) {
        *interleaved = &ioData->mBuffers[0];
        if (!(*interleaved)->mData || (*interleaved)->mDataByteSize < 8u) {
            if ((*interleaved)->mData) {
                (*interleaved)->mDataByteSize = 0;
            }
            return 0;
        }
        *cap_left = (*interleaved)->mDataByteSize / 8u;
        return 1;
    }
    *left = &ioData->mBuffers[0];
    *right = &ioData->mBuffers[1];
    if ((*left)->mData) *cap_left = (*left)->mDataByteSize / 4u;
    if ((*right)->mData) *cap_right = (*right)->mDataByteSize / 4u;
    return 1;
}

static void ca_render_chunk(ech_coreaudio_state *st, int layout,
                            UInt32 offset, uint64_t anchor,
                            UInt32 chunk, AudioBuffer *interleaved,
                            AudioBuffer *left, AudioBuffer *right,
                            UInt32 cap_left, UInt32 cap_right) {
    (void)st->host.render(st->host.context, st->scratch, chunk, anchor);
    if (layout == ECH_CA_LAYOUT_INTERLEAVED) {
        (void)ca_copy_interleaved(st->scratch, chunk,
                                  (float *)interleaved->mData, offset,
                                  cap_left);
    } else if (layout == ECH_CA_LAYOUT_PLANAR) {
        if (left->mData) {
            ca_copy_channel(st->scratch, chunk, (float *)left->mData,
                            0, offset, cap_left);
        }
        if (right->mData) {
            ca_copy_channel(st->scratch, chunk, (float *)right->mData,
                            1, offset, cap_right);
        }
    }
}

static void ca_report_output_buffers(AudioBufferList *ioData, int layout,
                                     UInt32 frames, AudioBuffer *interleaved,
                                     AudioBuffer *left, AudioBuffer *right,
                                     UInt32 cap_left, UInt32 cap_right) {
    if (layout == ECH_CA_LAYOUT_INTERLEAVED) {
        const UInt32 cap = interleaved->mDataByteSize / 8u;
        const UInt32 written = frames < cap ? frames : cap;
        interleaved->mDataByteSize = ca_reported_bytes(written, 8u);
        return;
    }
    if (layout != ECH_CA_LAYOUT_PLANAR) return;

    const UInt32 written_l =
        left->mData ? (frames < cap_left ? frames : cap_left) : 0;
    const UInt32 written_r =
        right->mData ? (frames < cap_right ? frames : cap_right) : 0;
    left->mDataByteSize = left->mData ? ca_reported_bytes(written_l, 4u) : 0;
    right->mDataByteSize =
        right->mData ? ca_reported_bytes(written_r, 4u) : 0;
    for (UInt32 ch = 2; ch < ioData->mNumberBuffers; ++ch) {
        AudioBuffer *extra = &ioData->mBuffers[ch];
        if (!extra->mData) {
            extra->mDataByteSize = 0;
            continue;
        }
        const UInt32 cap_extra = extra->mDataByteSize / 4u;
        const UInt32 written = frames < cap_extra ? frames : cap_extra;
        if (written > 0) {
            ca_zero_channel((float *)extra->mData, written, 0, cap_extra);
        }
        extra->mDataByteSize = ca_reported_bytes(written, 4u);
    }
}

static OSStatus ca_render_callback(void *inRefCon,
                                   AudioUnitRenderActionFlags *ioActionFlags,
                                   const AudioTimeStamp *inTimeStamp,
                                   UInt32 inBusNumber,
                                   UInt32 inNumberFrames,
                                   AudioBufferList *ioData) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)inRefCon;
    (void)ioActionFlags;
    (void)inBusNumber;

    if (!st || !ioData || inNumberFrames == 0) return noErr;
    if (ioData->mNumberBuffers == 0) return noErr;
    if (!atomic_load_explicit(&st->running, memory_order_acquire)) {
        return noErr;
    }

    const int layout = ca_layout_kind(ioData->mNumberBuffers);
    UInt32 cap_left = 0;
    UInt32 cap_right = 0;
    AudioBuffer *interleaved = NULL;
    AudioBuffer *left = NULL;
    AudioBuffer *right = NULL;
    if (!ca_bind_output_buffers(ioData, layout, &interleaved, &left,
                                &right, &cap_left, &cap_right)) {
        return noErr;
    }

    const uint64_t base_anchor = ca_base_anchor_ns(st, inTimeStamp);
    const uint32_t rate = st->sample_rate;

    UInt32 remaining = inNumberFrames;
    UInt32 offset = 0;
    while (remaining > 0) {
        UInt32 chunk = remaining;
        if (chunk > st->scratch_frames) chunk = st->scratch_frames;
        if (chunk == 0) break;

        const uint64_t anchor =
            base_anchor + ca_frame_offset_ns(offset, rate);
        ca_render_chunk(st, layout, offset, anchor, chunk, interleaved,
                        left, right, cap_left, cap_right);
        offset += chunk;
        remaining -= chunk;
    }

    ca_report_output_buffers(ioData, layout, inNumberFrames, interleaved,
                             left, right, cap_left, cap_right);
    return noErr;
}

static OSStatus ca_default_device_changed(
    AudioObjectID inObjectID, UInt32 inNumberAddresses,
    const AudioObjectPropertyAddress inAddresses[], void *inClientData) {
    (void)inObjectID;
    (void)inNumberAddresses;
    (void)inAddresses;
    ech_coreaudio_state *st = (ech_coreaudio_state *)inClientData;
    if (st &&
        atomic_load_explicit(&st->running, memory_order_acquire) != 0) {
        st->host.report_error(st->host.context,
                              "coreaudio: default output device changed");
    }
    return noErr;
}

static void ca_error(char *err, size_t err_cap, const char *what,
                     OSStatus status) {
    if (!err || err_cap == 0) return;
    snprintf(err, err_cap, "coreaudio: %s failed (OSStatus %d)", what,
             (int)status);
}

static void ca_release(ech_coreaudio_state *st) {
    if (!st) return;
    if (st->device_listener_installed) {
        (void)AudioObjectRemovePropertyListener(
            kAudioObjectSystemObject, &st->device_address,
            ca_default_device_changed, st);
        st->device_listener_installed = 0;
    }
    if (st->unit) {
        if (st->unit_initialized) {
            AudioUnitUninitialize(st->unit);
            st->unit_initialized = 0;
        }
        AudioComponentInstanceDispose(st->unit);
        st->unit = NULL;
    }
    free(st->scratch);
    free(st);
}

static int ca_query_device_caps(AudioDeviceID device_id, uint32_t *rate_out,
                                uint32_t *frames_out, char *err,
                                size_t err_cap) {
    AudioObjectPropertyAddress address;
    memset(&address, 0, sizeof(address));
    address.mSelector = kAudioDevicePropertyNominalSampleRate;
    address.mScope = kAudioObjectPropertyScopeGlobal;
    address.mElement = 0;
    Float64 nominal_rate = 0.0;
    UInt32 size = (UInt32)sizeof(nominal_rate);
    OSStatus status = AudioObjectGetPropertyData(
        device_id, &address, 0, NULL, &size, &nominal_rate);
    if (status != noErr) {
        ca_error(err, err_cap, "AudioObjectGetPropertyData(NominalSampleRate)",
                 status);
        return -1;
    }
    if (!(nominal_rate >= (Float64)ECH_MIN_SAMPLE_RATE &&
          nominal_rate <= (Float64)ECH_MAX_SAMPLE_RATE)) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "coreaudio: unsupported device sample rate %.1f",
                     (double)nominal_rate);
        }
        return -1;
    }
    const uint32_t rate = (uint32_t)(nominal_rate + 0.5);
    if (rate < ECH_MIN_SAMPLE_RATE || rate > ECH_MAX_SAMPLE_RATE) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "coreaudio: unsupported device sample rate %.1f",
                     (double)nominal_rate);
        }
        return -1;
    }

    memset(&address, 0, sizeof(address));
    address.mSelector = kAudioDevicePropertyBufferFrameSize;
    address.mScope = kAudioObjectPropertyScopeGlobal;
    address.mElement = 0;
    UInt32 buffer_frames = 0;
    size = (UInt32)sizeof(buffer_frames);
    status = AudioObjectGetPropertyData(device_id, &address, 0, NULL, &size,
                                        &buffer_frames);
    if (status != noErr) {
        ca_error(err, err_cap,
                 "AudioObjectGetPropertyData(BufferFrameSize)", status);
        return -1;
    }
    if (buffer_frames == 0 || buffer_frames > ECH_MAX_RENDER_FRAMES) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "coreaudio: invalid device buffer frame size %u",
                     (unsigned)buffer_frames);
        }
        return -1;
    }
    *rate_out = rate;
    *frames_out = buffer_frames;
    return 0;
}

static int ca_prepare(const ech_backend_config *config,
                      const ech_backend_host *host, ech_backend_caps *caps,
                      void **state_out, char *err, size_t err_cap) {
    if (!config || !host || !caps || !state_out) return -1;
    ech_coreaudio_state *st = (ech_coreaudio_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "coreaudio: out of memory");
        return -1;
    }
    st->host = *host;
    st->sample_rate = config->sample_rate;
    st->scratch_frames = 8192;
    atomic_init(&st->running, 0);

    st->scratch = (float *)calloc((size_t)st->scratch_frames * 2u,
                                  sizeof(float));
    if (!st->scratch) {
        if (err && err_cap) snprintf(err, err_cap, "coreaudio: out of memory");
        goto fail;
    }

    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.denom == 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "coreaudio: mach_timebase_info failed");
        }
        goto fail;
    }
    st->timebase_numer = timebase.numer;
    st->timebase_denom = timebase.denom;

    const int explicit_device = config->device && config->device[0];
    AudioDeviceID device_id = kAudioObjectUnknown;
    if (explicit_device) {
        errno = 0;
        char *end = NULL;
        const char *device_text = config->device;
        const unsigned long parsed =
            (device_text[0] >= '0' && device_text[0] <= '9')
                ? strtoul(device_text, &end, 10)
                : 0;
        if (device_text[0] < '0' || device_text[0] > '9' || errno == ERANGE ||
            !end || end == device_text || *end != '\0' ||
            parsed > (unsigned long)UINT32_MAX) {
            if (err && err_cap) {
                snprintf(err, err_cap,
                         "coreaudio: device must be a numeric AudioDeviceID");
            }
            goto fail;
        }
        device_id = (AudioDeviceID)parsed;
    } else {
        AudioObjectPropertyAddress address;
        memset(&address, 0, sizeof(address));
        address.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
        address.mScope = kAudioObjectPropertyScopeGlobal;
        address.mElement = 0;
        UInt32 size = (UInt32)sizeof(device_id);
        const OSStatus status = AudioObjectGetPropertyData(
            kAudioObjectSystemObject, &address, 0, NULL, &size, &device_id);
        if (status != noErr || device_id == kAudioObjectUnknown) {
            ca_error(err, err_cap,
                     "AudioObjectGetPropertyData(DefaultOutputDevice)",
                     status != noErr ? status : -1);
            goto fail;
        }
    }

    uint32_t actual_rate = 0;
    uint32_t actual_buffer_frames = 0;
    if (ca_query_device_caps(device_id, &actual_rate, &actual_buffer_frames,
                             err, err_cap) != 0) {
        goto fail;
    }
    st->sample_rate = actual_rate;

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = explicit_device ? kAudioUnitSubType_HALOutput
                                            : kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    if (!component) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "coreaudio: default output AudioUnit not found");
        }
        goto fail;
    }

    OSStatus status = AudioComponentInstanceNew(component, &st->unit);
    if (status != noErr || !st->unit) {
        ca_error(err, err_cap, "AudioComponentInstanceNew",
                 status != noErr ? status : -1);
        goto fail;
    }

    if (explicit_device) {
        status = AudioUnitSetProperty(
            st->unit, kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global, 0, &device_id, sizeof(device_id));
        if (status != noErr) {
            ca_error(err, err_cap,
                     "AudioUnitSetProperty(CurrentDevice)", status);
            goto fail;
        }
    }

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = (Float64)actual_rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    fmt.mBitsPerChannel = 32;
    fmt.mChannelsPerFrame = 2;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = 8;
    fmt.mBytesPerPacket = 8;

    status = AudioUnitSetProperty(st->unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input, 0, &fmt,
                                  sizeof(fmt));
    if (status != noErr) {
        ca_error(err, err_cap, "AudioUnitSetProperty(StreamFormat)",
                 status);
        goto fail;
    }

    UInt32 max_frames = st->scratch_frames;
    status = AudioUnitSetProperty(
        st->unit, kAudioUnitProperty_MaximumFramesPerSlice,
        kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));
    if (status != noErr) {
        ca_error(err, err_cap,
                 "AudioUnitSetProperty(MaximumFramesPerSlice)", status);
        goto fail;
    }

    AURenderCallbackStruct callback;
    memset(&callback, 0, sizeof(callback));
    callback.inputProc = ca_render_callback;
    callback.inputProcRefCon = st;
    status = AudioUnitSetProperty(
        st->unit, kAudioUnitProperty_SetRenderCallback,
        kAudioUnitScope_Input, 0, &callback, sizeof(callback));
    if (status != noErr) {
        ca_error(err, err_cap, "AudioUnitSetProperty(SetRenderCallback)",
                 status);
        goto fail;
    }

    status = AudioUnitInitialize(st->unit);
    if (status != noErr) {
        ca_error(err, err_cap, "AudioUnitInitialize", status);
        goto fail;
    }
    st->unit_initialized = 1;

    if (!explicit_device) {
        AudioObjectPropertyAddress address;
        memset(&address, 0, sizeof(address));
        address.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
        address.mScope = kAudioObjectPropertyScopeGlobal;
        address.mElement = 0;
        const OSStatus listen_status = AudioObjectAddPropertyListener(
            kAudioObjectSystemObject, &address, ca_default_device_changed, st);
        if (listen_status == noErr) {
            st->device_address = address;
            st->device_listener_installed = 1;
        }
    }

    caps->sample_rate = actual_rate;
    caps->buffer_frames = actual_buffer_frames;
    *state_out = st;
    return 0;

fail:
    ca_release(st);
    return -1;
}

static int ca_activate(void *state, char *err, size_t err_cap) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)state;
    if (!st || !st->unit || !st->unit_initialized) return -1;
    atomic_store_explicit(&st->running, 1, memory_order_release);
    const OSStatus status = AudioOutputUnitStart(st->unit);
    if (status != noErr) {
        atomic_store_explicit(&st->running, 0, memory_order_release);
        ca_error(err, err_cap, "AudioOutputUnitStart", status);
        return -1;
    }
    st->started = 1;
    return 0;
}

static void ca_stop(void *state) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)state;
    if (!st) return;
    atomic_store_explicit(&st->running, 0, memory_order_release);
    if (st->started && st->unit) {
        AudioOutputUnitStop(st->unit);
        st->started = 0;
    }
}

static void ca_destroy(void *state) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)state;
    if (!st) return;
    ca_stop(st);
    ca_release(st);
}

static const ech_backend_ops ech_coreaudio_ops = {
    .name = "coreaudio",
    .prepare = ca_prepare,
    .activate = ca_activate,
    .stop = ca_stop,
    .destroy = ca_destroy,
};

const ech_backend_ops *ech_coreaudio_backend_factory(void) {
    return &ech_coreaudio_ops;
}

#endif /* __APPLE__ && ECHEIA_HAS_COREAUDIO */
