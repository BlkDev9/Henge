/* The guest's sound on the host (Mac or iOS): the default output device through an AudioUnit
   whose render callback pulls PCM straight from the virtio-snd ring. The unit
   is set to the stream's own format, and CoreAudio converts to the device.

   The device asks for a start or a stop on a guest CPU, holding the device lock. Making,
   starting and stopping a unit waits on the audio server, which can take long (a busy audio
   session) or, with the server wedged, never return: every other CPU then waited behind that
   lock, or for this CPU's TLBI acknowledgements, and the whole Mac stopped. So the unit is
   made, started and stopped on a queue of its own, in order, and nothing else waits for it:

   - A start the server has not finished within three seconds, or that fails, sends the device
     back to draining the ring by the clock (it clears backend.start) until the next attach,
     so the guest's sound never stalls on the host's. A start that finishes later stops its
     unit again, so the ring never has two readers.
   - The render callback reads the device through `live`, which detach clears and then waits
     only for a callback already running (microseconds), so a detach (a pause, a save, the end)
     never waits on the server either, and no callback touches a device detached since. */
#include "audio_mac.h"

#include <AudioToolbox/AudioToolbox.h>
#include <TargetConditionals.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

/* The Mac's default output device, or the iOS app's own output (the app sets its audio session to playback). */
#if TARGET_OS_IPHONE
#define HV_OUTPUT_UNIT kAudioUnitSubType_RemoteIO
#else
#define HV_OUTPUT_UNIT kAudioUnitSubType_DefaultOutput
#endif
#include <stdio.h>
#include <string.h>

#define START_PATIENCE_NS (3000ull * 1000 * 1000)

/* The audio queue's. */
static AudioComponentInstance unit;
static int unit_running;
static unsigned cur_channels, cur_format, cur_rate;

static _Atomic(HvVirtioSnd *) live;  /* the device callbacks may pull from (0: detached) */
static _Atomic unsigned live_gen;    /* attach/detach generation: stale queued work does not touch a later device */
static _Atomic int in_render;        /* render callbacks running now */
static pthread_mutex_t live_mu = PTHREAD_MUTEX_INITIALIZER; /* for clearing backend.start of the live device only */
static _Atomic uint64_t starts_asked, starts_done;
static _Atomic int gave_up;          /* the device drains by the clock until the next attach */
static _Atomic int unit_made;        /* a unit exists (the queue's `unit`), for detach to know there is work */

static OSStatus render(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                       UInt32 frames, AudioBufferList *io) {
    (void)ref, (void)flags, (void)ts, (void)bus, (void)frames;
    atomic_fetch_add(&in_render, 1);
    HvVirtioSnd *d = atomic_load(&live);
    for (UInt32 i = 0; i < io->mNumberBuffers; i++) {
        if (d) hv_virtio_snd_pull(d, io->mBuffers[i].mData, io->mBuffers[i].mDataByteSize);
        else memset(io->mBuffers[i].mData, 0, io->mBuffers[i].mDataByteSize);
    }
    atomic_fetch_sub(&in_render, 1);
    return noErr;
}

static dispatch_queue_t audio_queue(void) {
    static dispatch_once_t once;
    static dispatch_queue_t q;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t a = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        q = dispatch_queue_create("henge.audio", a);
    });
    return q;
}

/* Back to the clock, if d is still the attached device of this attachment generation. */
static void use_the_clock(HvVirtioSnd *d, unsigned gen) {
    pthread_mutex_lock(&live_mu);
    if (atomic_load(&live) == d && atomic_load(&live_gen) == gen) {
        atomic_store(&gave_up, 1);
        __atomic_store_n(&d->backend.start, NULL, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&live_mu);
}

/* On the audio queue. */
static void teardown(void) {
    if (unit) {
        AudioOutputUnitStop(unit);
        AudioUnitUninitialize(unit);
        AudioComponentInstanceDispose(unit);
        unit = NULL;
    }
    atomic_store(&unit_made, 0);
    unit_running = 0;
    cur_channels = cur_format = cur_rate = 0;
}

/* On the audio queue. */
static int start_now(unsigned channels, unsigned format, unsigned rate_hz) {
    if (unit && (channels != cur_channels || format != cur_format || rate_hz != cur_rate)) teardown();
    if (!unit) {
        AudioComponentDescription desc = {kAudioUnitType_Output, HV_OUTPUT_UNIT,
                                          kAudioUnitManufacturer_Apple, 0, 0};
        AudioComponent comp = AudioComponentFindNext(NULL, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &unit) != noErr) {
            unit = NULL;
            return -1;
        }
        atomic_store(&unit_made, 1);
        unsigned bytes = format == HV_VSND_FMT_S16 ? 2 : 4;
        AudioStreamBasicDescription f = {0};
        f.mSampleRate = rate_hz;
        f.mFormatID = kAudioFormatLinearPCM;
        f.mFormatFlags = (format == HV_VSND_FMT_FLOAT ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger) |
                         kAudioFormatFlagIsPacked;
        f.mBytesPerPacket = f.mBytesPerFrame = bytes * channels;
        f.mFramesPerPacket = 1;
        f.mChannelsPerFrame = channels;
        f.mBitsPerChannel = bytes * 8;
        AURenderCallbackStruct cb = {render, NULL};
        if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f) != noErr ||
            AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) != noErr ||
            AudioUnitInitialize(unit) != noErr) {
            fprintf(stderr, "hengevm: sound: the output device refused %u ch, format %u, %u Hz\n", channels, format, rate_hz);
            AudioComponentInstanceDispose(unit);
            unit = NULL;
            atomic_store(&unit_made, 0);
            return -1;
        }
        cur_channels = channels, cur_format = format, cur_rate = rate_hz;
    }
    if (!unit_running && AudioOutputUnitStart(unit) == noErr) unit_running = 1;
    return unit_running ? 0 : -1;
}

/* On a guest CPU: queued, so it never waits on the audio server. */
static int start(void *opaque, unsigned channels, unsigned format, unsigned rate_hz) {
    HvVirtioSnd *d = opaque;
    unsigned gen = atomic_load(&live_gen);
    uint64_t n = atomic_fetch_add(&starts_asked, 1) + 1;
    dispatch_async(audio_queue(), ^{
        int r = atomic_load(&gave_up) ? -1 : start_now(channels, format, rate_hz);
        if (r == 0 && atomic_load(&gave_up)) { /* too late: the clock drains it now */
            AudioOutputUnitStop(unit);
            unit_running = 0;
            r = -1;
        }
        atomic_store(&starts_done, n);
        if (r != 0) use_the_clock(d, gen);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)START_PATIENCE_NS), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (atomic_load(&starts_done) < n) {
            fprintf(stderr, "hengevm: sound: the host's audio did not start within three seconds; the guest's sound plays silently\n");
            use_the_clock(d, gen);
        }
    });
    return 0;
}

static void stop(void *opaque) {
    (void)opaque;
    dispatch_async(audio_queue(), ^{
        if (unit && unit_running) AudioOutputUnitStop(unit);
        unit_running = 0;
    });
}

void hv_audio_attach(HvVirtioSnd *d) {
    pthread_mutex_lock(&live_mu);
    atomic_fetch_add(&live_gen, 1);
    atomic_store(&gave_up, 0);
    d->backend = (HvVirtioSndBackend){start, stop, d};
    atomic_store(&live, d);
    pthread_mutex_unlock(&live_mu);
}

/* Once this returns no render callback touches the device; the unit goes on the queue. The guest's
   CPUs are stopped here, so no start comes in meanwhile; with no unit and none on its way there is
   nothing to queue (and no queue thread to start). */
void hv_audio_detach(void) {
    pthread_mutex_lock(&live_mu);
    atomic_store(&live, NULL);
    atomic_fetch_add(&live_gen, 1);
    pthread_mutex_unlock(&live_mu);
    while (atomic_load(&in_render)) sched_yield(); /* a callback that read `live` before: a few microseconds */
    if (atomic_load(&unit_made) || atomic_load(&starts_done) != atomic_load(&starts_asked))
        dispatch_async(audio_queue(), ^{ teardown(); });
}
