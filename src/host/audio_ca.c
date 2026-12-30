/*
 * Brick - Real-Time CoreAudio PCM Output Backend (AudioUnit DefaultOutput).
 *
 * Accepts interleaved S16LE PCM frames from guest Intel ICH6 HDA / SB16 via
 * BRICK_HVC_AUDIO_PCM into a lock-free SPSC ring buffer and renders them with
 * zero blocking on the VMM thread.
 */

#include "brick_internal.h"

#include <AudioToolbox/AudioToolbox.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* Power-of-two stereo sample ring (~0.34s at 48 kHz stereo = 16384 frames = 32768 int16s) */
#define AUDIO_RING_SAMPLES 32768u
#define AUDIO_RING_MASK    (AUDIO_RING_SAMPLES - 1u)

struct brick_audio {
    AudioComponentInstance unit;
    bool                   started;
    uint32_t               sample_rate;
    int16_t                ring[AUDIO_RING_SAMPLES];
    _Atomic uint32_t       rpos;
    _Atomic uint32_t       wpos;
};

static OSStatus audio_render_cb(void *in_ref_con,
                                AudioUnitRenderActionFlags *io_action_flags,
                                const AudioTimeStamp *in_time_stamp,
                                UInt32 in_bus_number,
                                UInt32 in_number_frames,
                                AudioBufferList *io_data) {
    (void)io_action_flags;
    (void)in_time_stamp;
    (void)in_bus_number;

    brick_audio_t *a = (brick_audio_t *)in_ref_con;
    if (!a || !io_data || io_data->mNumberBuffers == 0u) {
        return noErr;
    }

    int16_t *dst = (int16_t *)io_data->mBuffers[0].mData;
    uint32_t want = in_number_frames * 2u; /* stereo */

    uint32_t r = atomic_load_explicit(&a->rpos, memory_order_relaxed);
    uint32_t w = atomic_load_explicit(&a->wpos, memory_order_acquire);
    uint32_t avail = w - r;
    uint32_t take = (avail < want) ? avail : want;

    for (uint32_t i = 0u; i < take; i++) {
        dst[i] = a->ring[(r + i) & AUDIO_RING_MASK];
    }
    if (take < want) {
        memset(dst + take, 0, (size_t)(want - take) * sizeof(int16_t));
    }

    atomic_store_explicit(&a->rpos, r + take, memory_order_release);
    return noErr;
}

static void audio_stop_unit(brick_audio_t *a) {
    if (!a || !a->unit) {
        return;
    }
    if (a->started) {
        AudioOutputUnitStop(a->unit);
        a->started = false;
    }
    AudioUnitUninitialize(a->unit);
    AudioComponentInstanceDispose(a->unit);
    a->unit = NULL;
}

static bool audio_start_unit(brick_audio_t *a, uint32_t sample_rate) {
    audio_stop_unit(a);

    if (sample_rate < 8000u || sample_rate > 192000u) {
        sample_rate = 48000u;
    }

    AudioComponentDescription desc;
    memset(&desc, 0, sizeof(desc));
    desc.componentType         = kAudioUnitType_Output;
    desc.componentSubType      = kAudioUnitSubType_DefaultOutput;
    desc.componentManufacturer = kAudioUnitManufacturer_Apple;

    AudioComponent comp = AudioComponentFindNext(NULL, &desc);
    if (!comp) {
        return false;
    }

    if (AudioComponentInstanceNew(comp, &a->unit) != noErr || !a->unit) {
        a->unit = NULL;
        return false;
    }

    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = (Float64)sample_rate;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    asbd.mFramesPerPacket  = 1u;
    asbd.mChannelsPerFrame = 2u;
    asbd.mBitsPerChannel   = 16u;
    asbd.mBytesPerFrame    = 4u;
    asbd.mBytesPerPacket   = 4u;

    if (AudioUnitSetProperty(a->unit, kAudioUnitProperty_StreamFormat,
                             kAudioUnitScope_Input, 0u, &asbd, sizeof(asbd)) != noErr) {
        audio_stop_unit(a);
        return false;
    }

    AURenderCallbackStruct cb;
    cb.inputProc       = audio_render_cb;
    cb.inputProcRefCon = a;
    if (AudioUnitSetProperty(a->unit, kAudioUnitProperty_SetRenderCallback,
                             kAudioUnitScope_Input, 0u, &cb, sizeof(cb)) != noErr) {
        audio_stop_unit(a);
        return false;
    }

    if (AudioUnitInitialize(a->unit) != noErr) {
        audio_stop_unit(a);
        return false;
    }

    atomic_store_explicit(&a->rpos, 0u, memory_order_relaxed);
    atomic_store_explicit(&a->wpos, 0u, memory_order_relaxed);

    if (AudioOutputUnitStart(a->unit) != noErr) {
        audio_stop_unit(a);
        return false;
    }

    a->sample_rate = sample_rate;
    a->started     = true;
    return true;
}

brick_audio_t *brick_audio_create(void) {
    brick_audio_t *a = (brick_audio_t *)calloc(1u, sizeof(*a));
    return a; /* AudioUnit is initialized lazily on first guest PCM output */
}

void brick_audio_destroy(brick_audio_t *a) {
    if (!a) {
        return;
    }
    audio_stop_unit(a);
    free(a);
}

void brick_audio_write_pcm(brick_audio_t *a, const int16_t *samples,
                           uint32_t frame_count, uint32_t sample_rate_hz,
                           uint32_t channels) {
    if (!a || !samples || frame_count == 0u || channels == 0u) {
        return;
    }
    if (sample_rate_hz < 8000u || sample_rate_hz > 192000u) {
        sample_rate_hz = 48000u;
    }
    if (!a->started || a->sample_rate != sample_rate_hz) {
        if (!audio_start_unit(a, sample_rate_hz)) {
            return;
        }
    }

    uint32_t w = atomic_load_explicit(&a->wpos, memory_order_relaxed);
    uint32_t r = atomic_load_explicit(&a->rpos, memory_order_acquire);
    uint32_t free_samples = AUDIO_RING_SAMPLES - (w - r);
    uint32_t want_samples = frame_count * 2u;
    if (want_samples > free_samples) {
        /* Cap to available space to keep latency bounded without blocking VMM */
        frame_count = free_samples / 2u;
    }

    for (uint32_t f = 0u; f < frame_count; f++) {
        int16_t l, rch;
        if (channels == 1u) {
            l = rch = samples[f];
        } else {
            l   = samples[f * channels + 0u];
            rch = samples[f * channels + 1u];
        }
        a->ring[(w + 0u) & AUDIO_RING_MASK] = l;
        a->ring[(w + 1u) & AUDIO_RING_MASK] = rch;
        w += 2u;
    }

    atomic_store_explicit(&a->wpos, w, memory_order_release);
}
