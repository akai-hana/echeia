/* SPDX-License-Identifier: MPL-2.0 */
/*
 * macOS CoreAudio backend.
 *
 * A default-output AudioUnit is configured for interleaved stereo float32 at
 * the engine sample rate and driven by CoreAudio's real-time render callback.
 * The callback renders through a preallocated temporary buffer (handling
 * arbitrary frame counts in chunks), copies to the AudioBufferList layout,
 * and derives the timestamp from the supplied host time. All setup and
 * allocation occur in ca_start(); the callback performs no allocation, locks,
 * I/O, or blocking calls.
 */
#if !defined(__APPLE__) || !defined(ECHEIA_HAS_COREAUDIO)
typedef int ech_coreaudio_unused_translation_unit;
#else

#include "echeia_internal.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ech_coreaudio_state {
    ech *engine;
    AudioComponentInstance unit;
    float *scratch;
    UInt32 scratch_frames;
    uint64_t timebase_numer;
    uint64_t timebase_denom;
} ech_coreaudio_state;

static void ca_copy_interleaved(const float *src, UInt32 frames,
                                float *dst, UInt32 frame_offset,
                                UInt32 capacity_frames) {
    if (!src || !dst) return;
    if ((uint64_t)frame_offset + (uint64_t)frames > (uint64_t)capacity_frames) {
        return;
    }
    memcpy(dst + (size_t)frame_offset * 2u, src,
           (size_t)frames * 2u * sizeof(float));
}

static void ca_copy_noninterleaved(const float *src, UInt32 frames,
                                   AudioBufferList *ioData,
                                   UInt32 frame_offset,
                                   UInt32 capacity_frames) {
    if (!src || !ioData) return;
    if ((uint64_t)frame_offset + (uint64_t)frames > (uint64_t)capacity_frames) {
        return;
    }
    for (UInt32 ch = 0; ch < ioData->mNumberBuffers && ch < 2; ++ch) {
        AudioBuffer *buf = &ioData->mBuffers[ch];
        if (!buf->mData) continue;
        float *dst = (float *)buf->mData + frame_offset;
        for (UInt32 i = 0; i < frames; ++i) {
            dst[i] = src[(size_t)i * 2u + ch];
        }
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

    uint64_t anchor = ech_now_ns();
    if (inTimeStamp &&
        (inTimeStamp->mFlags & kAudioTimeStampHostTimeValid) &&
        st->timebase_denom != 0) {
        anchor = (uint64_t)(((__uint128_t)inTimeStamp->mHostTime *
                             (__uint128_t)st->timebase_numer) /
                            (__uint128_t)st->timebase_denom);
    }

    UInt32 remaining = inNumberFrames;
    UInt32 offset = 0;
    while (remaining > 0) {
        UInt32 chunk = remaining;
        if (chunk > st->scratch_frames) chunk = st->scratch_frames;
        if (chunk == 0) break;

        ech_core_render(st->engine, st->scratch, chunk, anchor);

        if (ioData->mNumberBuffers == 1) {
            AudioBuffer *buf = &ioData->mBuffers[0];
            UInt32 capacity = buf->mData ? buf->mDataByteSize / 8u : 0;
            ca_copy_interleaved(st->scratch, chunk, (float *)buf->mData,
                                offset, capacity);
        } else if (ioData->mNumberBuffers >= 2) {
            AudioBuffer *left = &ioData->mBuffers[0];
            AudioBuffer *right = &ioData->mBuffers[1];
            UInt32 capacity = 0;
            if (left->mData && right->mData) {
                UInt32 left_cap = left->mDataByteSize / 4u;
                UInt32 right_cap = right->mDataByteSize / 4u;
                capacity = left_cap < right_cap ? left_cap : right_cap;
            }
            ca_copy_noninterleaved(st->scratch, chunk, ioData, offset,
                                   capacity);
        }

        offset += chunk;
        remaining -= chunk;
        anchor += (uint64_t)chunk * 1000000000ull /
                  (uint64_t)st->engine->caps.sample_rate;
    }

    if (ioData->mNumberBuffers == 1) {
        AudioBuffer *buf = &ioData->mBuffers[0];
        if (buf->mData) buf->mDataByteSize = inNumberFrames * 8u;
    } else {
        for (UInt32 ch = 0;
             ch < ioData->mNumberBuffers && ch < 2; ++ch) {
            AudioBuffer *buf = &ioData->mBuffers[ch];
            if (buf->mData) buf->mDataByteSize = inNumberFrames * 4u;
        }
    }
    return noErr;
}

static void ca_error(char *err, size_t err_cap, const char *what,
                     OSStatus status) {
    if (!err || err_cap == 0) return;
    snprintf(err, err_cap, "coreaudio: %s failed (OSStatus %d)", what,
             (int)status);
}

static int ca_start(ech *engine, char *err, size_t err_cap) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)calloc(1, sizeof(*st));
    if (!st) {
        if (err && err_cap) snprintf(err, err_cap, "coreaudio: out of memory");
        return -1;
    }
    st->engine = engine;
    st->scratch_frames = 8192;
    st->scratch = (float *)calloc((size_t)st->scratch_frames * 2u,
                                  sizeof(float));
    if (!st->scratch) {
        if (err && err_cap) snprintf(err, err_cap, "coreaudio: out of memory");
        free(st);
        return -1;
    }

    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) != KERN_SUCCESS || timebase.denom == 0) {
        if (err && err_cap) {
            snprintf(err, err_cap, "coreaudio: mach_timebase_info failed");
        }
        free(st->scratch);
        free(st);
        return -1;
    }
    st->timebase_numer = timebase.numer;
    st->timebase_denom = timebase.denom;

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType = kAudioUnitType_Output;
    desc.componentSubType = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    if (!component) {
        if (err && err_cap) {
            snprintf(err, err_cap,
                     "coreaudio: default output AudioUnit not found");
        }
        free(st->scratch);
        free(st);
        return -1;
    }

    OSStatus status = AudioComponentInstanceNew(component, &st->unit);
    if (status != noErr || !st->unit) {
        ca_error(err, err_cap, "AudioComponentInstanceNew",
                 status != noErr ? status : -1);
        free(st->scratch);
        free(st);
        return -1;
    }

    int initialized = 0;
    if (engine->config.device && engine->config.device[0]) {
        char *end = NULL;
        unsigned long parsed = strtoul(engine->config.device, &end, 10);
        if (!end || end == engine->config.device || *end != '\0') {
            if (err && err_cap) {
                snprintf(err, err_cap,
                         "coreaudio: device must be a numeric AudioDeviceID");
            }
            goto fail;
        }
        AudioDeviceID dev_id = (AudioDeviceID)parsed;
        status = AudioUnitSetProperty(
            st->unit, kAudioOutputUnitProperty_CurrentDevice,
            kAudioUnitScope_Global, 0, &dev_id, sizeof(dev_id));
        if (status != noErr) {
            ca_error(err, err_cap,
                     "AudioUnitSetProperty(CurrentDevice)", status);
            goto fail;
        }
    }

    AudioStreamBasicDescription fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.mSampleRate = engine->caps.sample_rate;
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
    initialized = 1;

    status = AudioOutputUnitStart(st->unit);
    if (status != noErr) {
        ca_error(err, err_cap, "AudioOutputUnitStart", status);
        goto fail;
    }

    engine->backend = st;
    return 0;

fail:
    if (initialized) AudioUnitUninitialize(st->unit);
    if (st->unit) AudioComponentInstanceDispose(st->unit);
    free(st->scratch);
    free(st);
    return -1;
}

static void ca_stop(ech *engine) {
    ech_coreaudio_state *st = (ech_coreaudio_state *)engine->backend;
    if (!st) return;
    engine->backend = NULL;
    if (st->unit) {
        AudioOutputUnitStop(st->unit);
        AudioUnitUninitialize(st->unit);
        AudioComponentInstanceDispose(st->unit);
        st->unit = NULL;
    }
    free(st->scratch);
    free(st);
}

const ech_backend_ops ech_coreaudio_ops = {
    "coreaudio",
    ca_start,
    ca_stop,
};

#endif /* __APPLE__ && ECHEIA_HAS_COREAUDIO */
