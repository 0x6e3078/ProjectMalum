/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 *
 * malum-audio-probe: checks a CoreAudio output device from the client side of the HAL.
 *
 *   malum-audio-probe list                    every output device: UID, transport, rates, controls, default
 *   malum-audio-probe clock [secs] [UID] [n]  play silence for secs (default 20) and compare the device's
 *                                             sample position with the host clock
 *                                             n: IO buffer in frames, for this program only
 *   malum-audio-probe controls [UID]          set volume and mute, read them back, put them back; goes no
 *                                             louder than 0.5 or the volume it found
 *   malum-audio-probe volume [UID]            print volume (0 to 1) and mute (0 or 1)
 *   malum-audio-probe setvolume <v> <m> [UID] set both
 *   malum-audio-probe tone [dBFS] [UID]       left 440 Hz, right 660 Hz, both 550 Hz, 2 s each at dBFS
 *                                             (default -30, at most -12)
 *   malum-audio-probe formats [UID]           the formats the output offers, as Audio MIDI Setup lists them
 *   malum-audio-probe setrate <Hz> [UID]      change the sample rate and wait until it has changed
 *   malum-audio-probe setformat <Hz> <channels> <bits> [UID]   one of the listed ones
 *   malum-audio-probe exact [UID]             HDMI only: play 2 s of random samples of at most 3 steps of
 *                                             16 bit (-81 dBFS, not audible) at full volume and compare the
 *                                             driver's checksum of what it sent; puts the volume back
 *   malum-audio-probe modes                   the main display's modes; [current] marks the active one
 *   malum-audio-probe mode <WxH@Hz>           switch to a mode from that list, until logout
 *
 * A mode change takes the HDMI link down and up again, which the audio driver has to survive. Both mode
 * commands need the login session (from ssh: launchctl asuser <uid> sudo -u <user> ...).
 *
 * UID defaults to the default output device. Exit status: 0 good, 1 failed, 2 bad usage.
 */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector sel, AudioObjectPropertyScope scope,
                                       AudioObjectPropertyElement element) {
    return (AudioObjectPropertyAddress){sel, scope, element};
}

static AudioObjectPropertyAddress global(AudioObjectPropertySelector sel) {
    return addr(sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain);
}

static OSStatus get(AudioObjectID obj, AudioObjectPropertyAddress a, void *out, UInt32 size) {
    return AudioObjectGetPropertyData(obj, &a, 0, NULL, &size, out);
}

static double seconds(UInt64 ticks) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)ticks * tb.numer / tb.denom / 1e9;
}

static const char *text(AudioObjectID obj, AudioObjectPropertySelector sel, char *buf, size_t len) {
    CFStringRef s = NULL;
    strlcpy(buf, "?", len);
    if (get(obj, global(sel), &s, sizeof s) == noErr && s) {
        CFStringGetCString(s, buf, (CFIndex)len, kCFStringEncodingUTF8);
        CFRelease(s);
    }
    return buf;
}

static AudioObjectID find_device(const char *uid_text) {
    AudioObjectID dev = kAudioObjectUnknown;
    if (!uid_text) {
        if (get(kAudioObjectSystemObject, global(kAudioHardwarePropertyDefaultOutputDevice), &dev,
                sizeof dev) != noErr)
            dev = kAudioObjectUnknown;
    } else {
        CFStringRef uid = CFStringCreateWithCString(NULL, uid_text, kCFStringEncodingUTF8);
        AudioObjectPropertyAddress a = global(kAudioHardwarePropertyTranslateUIDToDevice);
        UInt32 size = sizeof dev;
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &dev) != noErr)
            dev = kAudioObjectUnknown;
        CFRelease(uid);
    }
    if (dev == kAudioObjectUnknown)
        fprintf(stderr, "no output device%s%s\n", uid_text ? " with UID " : "", uid_text ? uid_text : "");
    return dev;
}

static UInt32 output_channels(AudioObjectID dev) {
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyStreamConfiguration,
                                        kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain);
    UInt32 size = 0, channels = 0;
    if (AudioObjectGetPropertyDataSize(dev, &a, 0, NULL, &size) != noErr || size == 0) return 0;
    AudioBufferList *list = calloc(1, size);
    if (list && AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, list) == noErr)
        for (UInt32 i = 0; i < list->mNumberBuffers; i++)
            channels += list->mBuffers[i].mNumberChannels;
    free(list);
    return channels;
}

static AudioObjectPropertyAddress control(AudioObjectPropertySelector sel) {
    return addr(sel, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain);
}

static bool has(AudioObjectID dev, AudioObjectPropertyAddress a) {
    Boolean settable = false;
    return AudioObjectHasProperty(dev, &a) && AudioObjectIsPropertySettable(dev, &a, &settable) == noErr &&
           settable;
}

static void show(AudioObjectID dev, AudioObjectID def, AudioObjectID sys) {
    char name[128], uid[256];
    UInt32 transport = 0, latency = 0, safety = 0, frames = 0;
    Float64 rate = 0;
    get(dev, global(kAudioDevicePropertyTransportType), &transport, sizeof transport);
    get(dev, global(kAudioDevicePropertyNominalSampleRate), &rate, sizeof rate);
    get(dev, control(kAudioDevicePropertyLatency), &latency, sizeof latency);
    get(dev, control(kAudioDevicePropertySafetyOffset), &safety, sizeof safety);
    get(dev, global(kAudioDevicePropertyBufferFrameSize), &frames, sizeof frames);
    printf("device %u \"%s\"%s%s\n", (unsigned)dev, text(dev, kAudioObjectPropertyName, name, sizeof name),
           dev == def ? " [default output]" : "", dev == sys ? " [system output]" : "");
    printf("  uid %s\n", text(dev, kAudioDevicePropertyDeviceUID, uid, sizeof uid));
    printf("  transport '%c%c%c%c', %u ch, %.0f Hz now, latency %u, safety offset %u, IO buffer %u\n",
           (char)(transport >> 24), (char)(transport >> 16), (char)(transport >> 8), (char)transport,
           (unsigned)output_channels(dev), rate, (unsigned)latency, (unsigned)safety, (unsigned)frames);
    AudioValueRange ranges[16];
    UInt32 size = sizeof ranges;
    AudioObjectPropertyAddress a = global(kAudioDevicePropertyAvailableNominalSampleRates);
    printf("  rates");
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, ranges) == noErr)
        for (UInt32 i = 0; i < size / sizeof ranges[0]; i++)
            printf(" %.0f", ranges[i].mMinimum);
    printf("\n  volume control %s, mute control %s\n",
           has(dev, control(kAudioDevicePropertyVolumeScalar)) ? "yes" : "no",
           has(dev, control(kAudioDevicePropertyMute)) ? "yes" : "no");
}

static int list_devices(void) {
    AudioObjectID devs[64], def = 0, sys = 0;
    UInt32 size = sizeof devs, shown = 0;
    AudioObjectPropertyAddress a = global(kAudioHardwarePropertyDevices);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, devs) != noErr) return 1;
    get(kAudioObjectSystemObject, global(kAudioHardwarePropertyDefaultOutputDevice), &def, sizeof def);
    get(kAudioObjectSystemObject, global(kAudioHardwarePropertyDefaultSystemOutputDevice), &sys, sizeof sys);
    for (UInt32 i = 0; i < size / sizeof devs[0]; i++) {
        if (output_channels(devs[i]) == 0) continue;
        show(devs[i], def, sys);
        shown++;
    }
    printf("%u output device(s)\n", (unsigned)shown);
    return shown ? 0 : 1;
}

/* ---------------------------------------------------------------------------------------------- */

typedef struct {
    double rate;
    double freq[8]; /* per channel, 0 = silent */
    double amplitude;
    double phase[8];
    UInt64 played;          /* frames since the start of this tone */
    UInt64 length;          /* frames of this tone, 0 = endless */
    _Atomic(UInt64) frames; /* all frames delivered */
    _Atomic(UInt32) calls;
    _Atomic(UInt32) gaps; /* output times that did not follow on from the previous call */
    double next_sample;
    _Atomic(UInt32) overloads;
} Player;

/* 20 ms raised-cosine fades, so the tones themselves do not click. */
static double envelope(const Player *p) {
    if (p->length == 0) return 1.0;
    const double fade = p->rate * 0.02;
    const double left = p->played < p->length ? (double)(p->length - p->played) : 0.0;
    double edge = (double)p->played < left ? (double)p->played : left;
    return edge >= fade ? 1.0 : 0.5 - 0.5 * cos(M_PI * edge / fade);
}

static OSStatus render(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                       const AudioTimeStamp *in_time, AudioBufferList *out, const AudioTimeStamp *out_time,
                       void *ctx) {
    (void)dev, (void)now, (void)in, (void)in_time;
    Player *p = ctx;
    if (!out || out->mNumberBuffers == 0) return noErr;
    const UInt32 channels = out->mBuffers[0].mNumberChannels;
    Float32 *dst = out->mBuffers[0].mData;
    const UInt32 n = channels ? out->mBuffers[0].mDataByteSize / (channels * (UInt32)sizeof(Float32)) : 0;
    if (out_time && (out_time->mFlags & kAudioTimeStampSampleTimeValid)) {
        if (atomic_load(&p->calls) != 0 && fabs(out_time->mSampleTime - p->next_sample) > 0.5)
            atomic_fetch_add(&p->gaps, 1);
        p->next_sample = out_time->mSampleTime + n;
    }
    for (UInt32 i = 0; i < n; i++) {
        const double env = envelope(p) * p->amplitude;
        for (UInt32 c = 0; c < channels; c++) {
            double v = 0.0;
            if (c < 8 && p->freq[c] > 0.0 && (p->length == 0 || p->played < p->length)) {
                v = env * sin(p->phase[c]);
                p->phase[c] = fmod(p->phase[c] + 2.0 * M_PI * p->freq[c] / p->rate, 2.0 * M_PI);
            }
            dst[i * channels + c] = (Float32)v;
        }
        p->played++;
    }
    atomic_fetch_add(&p->frames, n);
    atomic_fetch_add(&p->calls, 1);
    return noErr;
}

static OSStatus on_overload(AudioObjectID dev, UInt32 count, const AudioObjectPropertyAddress *list,
                            void *ctx) {
    (void)dev, (void)count, (void)list;
    atomic_fetch_add(&((Player *)ctx)->overloads, 1);
    return noErr;
}

/* Device position against host time: sampled up to four times a second, fitted with a least-squares line. */
static int clock_check(AudioObjectID dev, double secs, UInt32 io_frames) {
    Player p = {.rate = 0};
    if (io_frames) {
        const AudioObjectPropertyAddress size = global(kAudioDevicePropertyBufferFrameSize);
        UInt32 got = 0;
        AudioObjectSetPropertyData(dev, &size, 0, NULL, sizeof io_frames, &io_frames);
        get(dev, size, &got, sizeof got);
        printf("IO buffer %u frames (asked for %u)\n", (unsigned)got, (unsigned)io_frames);
    }
    get(dev, global(kAudioDevicePropertyNominalSampleRate), &p.rate, sizeof p.rate);
    AudioDeviceIOProcID proc = NULL;
    const AudioObjectPropertyAddress overload = global(kAudioDeviceProcessorOverload);
    AudioObjectAddPropertyListener(dev, &overload, on_overload, &p);
    if (AudioDeviceCreateIOProcID(dev, render, &p, &proc) != noErr || AudioDeviceStart(dev, proc) != noErr) {
        fprintf(stderr, "could not start the device\n");
        return 1;
    }
    sleep(1); /* let the host lock on to the clock */
    const UInt64 frames0 = atomic_load(&p.frames);
    const UInt32 overloads0 = atomic_load(&p.overloads), gaps0 = atomic_load(&p.gaps);
    double sx = 0, sy = 0, sxx = 0, sxy = 0, worst = 0, prev = -1;
    double xs[1024], ys[1024];
    AudioTimeStamp first = {0};
    int n = 0, failed = 0, backwards = 0;
    const double step = secs * 4 < 1023 ? 0.25 : secs / 1023; /* seconds between two readings */
    const int want = (int)(secs / step) + 1 < 1024 ? (int)(secs / step) + 1 : 1024;
    for (int i = 0; i < want; i++) {
        AudioTimeStamp t = {0};
        if (AudioDeviceGetCurrentTime(dev, &t) != noErr) {
            failed++;
        } else {
            if (n == 0) first = t;
            xs[n] = seconds(t.mHostTime - first.mHostTime);
            ys[n] = t.mSampleTime - first.mSampleTime;
            if (ys[n] < prev) backwards++;
            prev = ys[n];
            sx += xs[n], sy += ys[n], sxx += xs[n] * xs[n], sxy += xs[n] * ys[n];
            n++;
        }
        usleep((useconds_t)(step * 1e6));
    }
    const UInt64 frames1 = atomic_load(&p.frames);
    AudioDeviceStop(dev, proc);
    AudioDeviceDestroyIOProcID(dev, proc);
    AudioObjectRemovePropertyListener(dev, &overload, on_overload, &p);
    if (n < 8) {
        printf("FAIL clock: only %d positions read, %d errors\n", n, failed);
        return 1;
    }
    const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx), base = (sy - slope * sx) / n;
    for (int i = 0; i < n; i++)
        worst = fmax(worst, fabs(ys[i] - (base + slope * xs[i])));
    const double span = xs[n - 1] - xs[0], ppm = (slope / p.rate - 1.0) * 1e6;
    const UInt32 overloads = atomic_load(&p.overloads) - overloads0, gaps = atomic_load(&p.gaps) - gaps0;
    printf(
        "nominal %.0f Hz, device clock %.2f Hz (%+.0f ppm) over %.1f s, %d positions, worst %.1f frames off "
        "the line, %d backward, %d read errors\n",
        p.rate, slope, ppm, span, n, worst, backwards, failed);
    printf("IOProc %.0f frames/s, %u timeline gaps, %u overloads\n",
           (double)(frames1 - frames0) / (span + step), (unsigned)gaps, (unsigned)overloads);
    printf("in the first second, not judged: %u timeline gaps, %u overloads\n", (unsigned)gaps0,
           (unsigned)overloads0);
    const int ok = fabs(ppm) < 1000 && backwards == 0 && failed == 0 && gaps == 0 && overloads == 0;
    printf("%s clock\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static int show_volume(AudioObjectID dev) {
    Float32 v = 0;
    UInt32 m = 0;
    if (get(dev, control(kAudioDevicePropertyVolumeScalar), &v, sizeof v) != noErr ||
        get(dev, control(kAudioDevicePropertyMute), &m, sizeof m) != noErr)
        return 1;
    printf("%.4f %u\n", v, (unsigned)m);
    return 0;
}

static int set_volume(AudioObjectID dev, Float32 v, UInt32 m) {
    const AudioObjectPropertyAddress vol = control(kAudioDevicePropertyVolumeScalar),
                                     mute = control(kAudioDevicePropertyMute);
    if (!(v >= 0.0f && v <= 1.0f) || m > 1) return 2;
    const OSStatus a = AudioObjectSetPropertyData(dev, &vol, 0, NULL, sizeof v, &v);
    const OSStatus b = AudioObjectSetPropertyData(dev, &mute, 0, NULL, sizeof m, &m);
    usleep(200000);
    return a != noErr || b != noErr || show_volume(dev);
}

static int controls_check(AudioObjectID dev) {
    const AudioObjectPropertyAddress vol = control(kAudioDevicePropertyVolumeScalar),
                                     db = control(kAudioDevicePropertyVolumeDecibels),
                                     mute = control(kAudioDevicePropertyMute);
    if (!has(dev, vol) || !has(dev, mute)) {
        printf("FAIL controls: the device has no settable volume and mute\n");
        return 1;
    }
    Float32 vol0 = 1.0f, back = 0, decibels = 0;
    UInt32 mute0 = 0, muted = 0;
    int bad = 0;
    get(dev, vol, &vol0, sizeof vol0);
    get(dev, mute, &mute0, sizeof mute0);
    static const Float32 steps[] = {0.0f, 0.1f, 0.25f, 0.4f, 0.5f, 0.75f, 1.0f};
    for (size_t i = 0; i < sizeof steps / sizeof steps[0]; i++) {
        if (steps[i] > fmaxf(0.5f, vol0)) break; /* something else may be playing */
        OSStatus st = AudioObjectSetPropertyData(dev, &vol, 0, NULL, sizeof steps[i], &steps[i]);
        usleep(200000);
        get(dev, vol, &back, sizeof back);
        get(dev, db, &decibels, sizeof decibels);
        const int ok = st == noErr && fabsf(back - steps[i]) < 0.02f;
        printf("  volume %.2f -> %.3f (%.1f dB) %s\n", steps[i], back, decibels, ok ? "ok" : "MISMATCH");
        bad += !ok;
    }
    for (UInt32 i = 0; i < 2; i++) {
        const UInt32 set = i == 0;
        OSStatus st = AudioObjectSetPropertyData(dev, &mute, 0, NULL, sizeof set, &set);
        usleep(200000);
        get(dev, mute, &muted, sizeof muted);
        const int ok = st == noErr && muted == set;
        printf("  mute %u -> %u %s\n", (unsigned)set, (unsigned)muted, ok ? "ok" : "MISMATCH");
        bad += !ok;
    }
    AudioObjectSetPropertyData(dev, &vol, 0, NULL, sizeof vol0, &vol0);
    AudioObjectSetPropertyData(dev, &mute, 0, NULL, sizeof mute0, &mute0);
    printf("%s controls (left at volume %.2f, mute %u)\n", bad ? "FAIL" : "PASS", vol0, (unsigned)mute0);
    return bad ? 1 : 0;
}

/* Which speaker macOS takes each channel for: the labels of CoreAudioTypes, 1 = left, 2 = right, 3 = centre... */
static void show_layout(AudioObjectID dev) {
    union {
        AudioChannelLayout layout;
        char room[sizeof(AudioChannelLayout) + 63 * sizeof(AudioChannelDescription)];
    } u;
    UInt32 size = sizeof u;
    AudioObjectPropertyAddress a = control(kAudioDevicePropertyPreferredChannelLayout);
    memset(&u, 0, sizeof u);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &u) != noErr) return;
    printf("layout tag %u", (unsigned)u.layout.mChannelLayoutTag);
    for (UInt32 i = 0; i < u.layout.mNumberChannelDescriptions && i < 64; i++)
        printf(" %d", (int)u.layout.mChannelDescriptions[i].mChannelLabel);
    printf("\n");
}

/* Lists the formats, or sets the one with this rate, channel count and sample size. */
static int formats(AudioObjectID dev, double hz, UInt32 channels, UInt32 bits) {
    AudioStreamID streams[4];
    UInt32 size = sizeof streams;
    AudioObjectPropertyAddress a = control(kAudioDevicePropertyStreams);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, streams) != noErr || size == 0) return 1;
    AudioStreamBasicDescription now = {0};
    get(streams[0], global(kAudioStreamPropertyPhysicalFormat), &now, sizeof now);
    AudioStreamRangedDescription list[256];
    size = sizeof list;
    a = global(kAudioStreamPropertyAvailablePhysicalFormats);
    if (AudioObjectGetPropertyData(streams[0], &a, 0, NULL, &size, list) != noErr) return 1;
    for (UInt32 i = 0; i < size / sizeof list[0]; i++) {
        const AudioStreamBasicDescription *f = &list[i].mFormat;
        if (hz > 0) {
            if (f->mSampleRate != hz || f->mChannelsPerFrame != channels || f->mBitsPerChannel != bits)
                continue;
            a = global(kAudioStreamPropertyPhysicalFormat);
            const OSStatus st = AudioObjectSetPropertyData(streams[0], &a, 0, NULL, sizeof *f, f);
            bool done = false;
            for (int tries = 0; tries < 40 && !done; tries++) {
                usleep(50000);
                get(streams[0], a, &now, sizeof now);
                done =
                    now.mSampleRate == hz && now.mChannelsPerFrame == channels && now.mBitsPerChannel == bits;
            }
            printf("format now %.0f %u %u\n", now.mSampleRate, (unsigned)now.mChannelsPerFrame,
                   (unsigned)now.mBitsPerChannel);
            return st != noErr || !done;
        }
        const bool cur = f->mSampleRate == now.mSampleRate && f->mBitsPerChannel == now.mBitsPerChannel &&
                         f->mChannelsPerFrame == now.mChannelsPerFrame && f->mFormatID == now.mFormatID;
        printf("format %.0f %u %u%s\n", f->mSampleRate, (unsigned)f->mChannelsPerFrame,
               (unsigned)f->mBitsPerChannel, cur ? " [current]" : "");
    }
    if (hz > 0) {
        printf("format %.0f %u %u is not offered\n", hz, (unsigned)channels, (unsigned)bits);
        return 1;
    }
    show_layout(dev);
    return 0;
}

static int set_rate(AudioObjectID dev, Float64 hz) {
    const AudioObjectPropertyAddress a = global(kAudioDevicePropertyNominalSampleRate);
    Float64 now = 0;
    const OSStatus st = AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof hz, &hz);
    for (int i = 0; i < 40 && now != hz; i++) {
        usleep(50000);
        get(dev, a, &now, sizeof now);
    }
    UInt32 safety = 0;
    get(dev, control(kAudioDevicePropertySafetyOffset), &safety, sizeof safety);
    printf("sample rate %.0f, safety offset %u\n", now, (unsigned)safety);
    return st != noErr || now != hz;
}

/* ---- Is what arrives in the driver's DMA buffer what a program played? ------------------------- */

typedef struct {
    UInt64 rng, lead, length, at; /* frames: silence first, then `length` frames of the pattern */
    UInt32 channels, bits;
    float offset; /* in steps of the output */
    UInt64 hash;
    _Atomic(UInt64) sent;
    _Atomic(bool) done;
} Pattern;

/* Same numbers as calc::sent_hash() in drivers/bcm2712/hdmi_audio_calc.hpp. */
static const UInt64 kHashStart = 0xCBF29CE484222325ull, kHashPrime = 0x100000001B3ull;

static OSStatus play_pattern(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                             const AudioTimeStamp *in_time, AudioBufferList *out,
                             const AudioTimeStamp *out_time, void *ctx) {
    (void)dev, (void)now, (void)in, (void)in_time, (void)out_time;
    Pattern *p = ctx;
    if (!out || out->mNumberBuffers == 0 || out->mBuffers[0].mNumberChannels != p->channels) return noErr;
    Float32 *dst = out->mBuffers[0].mData;
    const UInt32 n = out->mBuffers[0].mDataByteSize / (p->channels * (UInt32)sizeof(Float32));
    const int limit = 3 << (p->bits - 16); /* 3 steps of 16 bit, in steps of the output */
    const float full = (float)(1u << (p->bits - 1));
    for (UInt32 i = 0; i < n; i++, p->at++) {
        const bool on = p->at >= p->lead && p->at < p->lead + p->length;
        UInt64 pair = 0;
        for (UInt32 c = 0; c < p->channels; c++) {
            int v = 0;
            if (on) {
                p->rng ^= p->rng << 13, p->rng ^= p->rng >> 7, p->rng ^= p->rng << 17;
                v = (int)((p->rng >> 20) % (2u * (unsigned)limit)) - limit; /* never 0: no pair is silent */
                if (v >= 0) v++;
                const UInt64 slot = (UInt32)(v * (1 << (24 - p->bits))) & 0xFFFFFFu;
                pair |= slot << (c & 1 ? 24 : 0);
                if (c & 1) p->hash = (p->hash ^ pair) * kHashPrime, pair = 0;
            }
            *dst++ = ((float)v + (v ? p->offset : 0.0f)) / full;
        }
        if (on) atomic_fetch_add(&p->sent, 1);
    }
    if (p->at > p->lead + p->length + 24000) atomic_store(&p->done, true);
    return noErr;
}

static io_registry_entry_t hdmi_engine(void) {
    io_iterator_t it = IO_OBJECT_NULL;
    io_registry_entry_t e, found = IO_OBJECT_NULL;
    if (IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &it) !=
        KERN_SUCCESS)
        return IO_OBJECT_NULL;
    while (!found && (e = IOIteratorNext(it))) {
        io_name_t cls;
        if (IOObjectGetClass(e, cls) == KERN_SUCCESS && !strcmp(cls, "MalumHdmiAudioEngine"))
            found = e;
        else
            IOObjectRelease(e);
    }
    IOObjectRelease(it);
    return found;
}

static UInt64 counter(io_registry_entry_t engine, CFStringRef key) {
    SInt64 v = -1;
    CFTypeRef n = IORegistryEntryCreateCFProperty(engine, key, kCFAllocatorDefault, 0);
    if (n) {
        if (CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberSInt64Type, &v);
        CFRelease(n);
    }
    return (UInt64)v;
}

static int run_pattern(AudioObjectID dev, io_registry_entry_t engine, float offset) {
    Pattern p = {.rng = 0x9E3779B97F4A7C15ull,
                 .offset = offset,
                 .hash = kHashStart,
                 .channels = output_channels(dev),
                 .bits = (UInt32)counter(engine, CFSTR("MalumAudioBits"))};
    if (p.bits < 16 || p.bits > 24 || p.channels < 2 || (p.channels & 1)) {
        printf("FAIL exact: %u channels, %u bit\n", (unsigned)p.channels, (unsigned)p.bits);
        return 1;
    }
    Float64 rate = 0;
    get(dev, global(kAudioDevicePropertyNominalSampleRate), &rate, sizeof rate);
    p.lead = (UInt64)(rate / 2), p.length = (UInt64)(rate * 2);
    AudioDeviceIOProcID proc = NULL;
    if (AudioDeviceCreateIOProcID(dev, play_pattern, &p, &proc) != noErr ||
        AudioDeviceStart(dev, proc) != noErr) {
        printf("FAIL exact: could not start the device\n");
        return 1;
    }
    for (int i = 0; i < 200 && !atomic_load(&p.done); i++)
        usleep(50000);
    usleep(1200000); /* the driver publishes once a second */
    const UInt64 hash = counter(engine, CFSTR("MalumAudioSentHash")),
                 frames = counter(engine, CFSTR("MalumAudioSentFrames")),
                 dithered = counter(engine, CFSTR("MalumAudioDitherWrites")),
                 exact = counter(engine, CFSTR("MalumAudioExactWrites")),
                 mismatch = counter(engine, CFSTR("MalumAudioRingMismatch")),
                 channels = counter(engine, CFSTR("MalumAudioChannels"));
    AudioDeviceStop(dev, proc);
    AudioDeviceDestroyIOProcID(dev, proc);
    const UInt64 sent = atomic_load(&p.sent);
    printf(
        "  %.0f Hz, %u bit, %llu channels: played %llu frames, driver sent %llu; checksums %016llx %016llx;\n"
        "  %llu writes unchanged, %llu rounded, %llu read back wrong\n",
        rate, (unsigned)p.bits, channels, sent, frames, p.hash, hash, exact, dithered, mismatch);
    if (offset != 0.0f) {
        const bool ok = dithered > 0 && dithered != ~0ull && mismatch == 0;
        printf("%s round: samples between two steps are %srounded%s\n", ok ? "PASS" : "FAIL",
               ok ? "" : "not ", ok && p.bits < 24 ? " with dither" : "");
        return !ok;
    }
    const bool ok = sent == p.length && frames == sent && channels == p.channels && hash == p.hash &&
                    dithered == 0 && mismatch == 0;
    printf("%s exact: every sample read back from the DMA buffer is %sthe one played\n", ok ? "PASS" : "FAIL",
           ok ? "" : "NOT ");
    return !ok;
}

static int exact_check(AudioObjectID dev) {
    char uid[256];
    UInt32 busy = 0, m0 = 0;
    Float32 v0 = 0;
    if (strncmp(text(dev, kAudioDevicePropertyDeviceUID, uid, sizeof uid), "MalumHdmiAudioEngine", 20)) {
        fprintf(stderr, "exact needs the Malum HDMI device\n");
        return 2;
    }
    get(dev, global(kAudioDevicePropertyDeviceIsRunningSomewhere), &busy, sizeof busy);
    if (busy) {
        printf(
            "SKIP exact: another program is playing, which would be mixed in and be loud at full volume\n");
        return 3;
    }
    const io_registry_entry_t engine = hdmi_engine();
    if (!engine || get(dev, control(kAudioDevicePropertyVolumeScalar), &v0, sizeof v0) != noErr ||
        get(dev, control(kAudioDevicePropertyMute), &m0, sizeof m0) != noErr) {
        printf("FAIL exact: no driver counters or no volume to put back\n");
        return 1;
    }
    printf("  at full volume: ");
    int bad = set_volume(dev, 1.0f, 0);
    if (!bad) bad = run_pattern(dev, engine, 0.0f) | run_pattern(dev, engine, 0.3f);
    printf("  volume back: ");
    bad |= set_volume(dev, v0, m0);
    IOObjectRelease(engine);
    return bad;
}

static int tones(AudioObjectID dev, double dbfs) {
    static const struct {
        const char *what;
        UInt32 first, last; /* channels */
        double freq;
    } parts[] = {{"LEFT only, 440 Hz", 0, 0, 440},      {"RIGHT only, 660 Hz", 1, 1, 660},
                 {"LEFT and RIGHT, 550 Hz", 0, 1, 550}, {"CENTRE, 550 Hz", 2, 2, 550},
                 {"SUBWOOFER, 60 Hz", 3, 3, 60},        {"SURROUND LEFT, 440 Hz", 4, 4, 440},
                 {"SURROUND RIGHT, 660 Hz", 5, 5, 660}, {"BACK LEFT, 440 Hz", 6, 6, 440},
                 {"BACK RIGHT, 660 Hz", 7, 7, 660}};
    const UInt32 channels = output_channels(dev);
    if (dbfs > -12) dbfs = -12;
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        if (parts[i].last >= channels) break;
        Player p = {.amplitude = pow(10.0, dbfs / 20.0)};
        for (UInt32 c = parts[i].first; c <= parts[i].last; c++)
            p.freq[c] = parts[i].freq;
        get(dev, global(kAudioDevicePropertyNominalSampleRate), &p.rate, sizeof p.rate);
        p.length = (UInt64)(p.rate * 2);
        AudioDeviceIOProcID proc = NULL;
        printf("  now playing: %s at %.0f dBFS\n", parts[i].what, dbfs);
        fflush(stdout);
        if (AudioDeviceCreateIOProcID(dev, render, &p, &proc) != noErr ||
            AudioDeviceStart(dev, proc) != noErr) {
            printf("FAIL tone: could not start the device\n");
            return 1;
        }
        usleep(2700000);
        AudioDeviceStop(dev, proc);
        AudioDeviceDestroyIOProcID(dev, proc);
    }
    printf("DONE tone: only a listener can say whether that was audible and clean\n");
    return 0;
}

/* 1920x1080@59.940: pixels and refresh rate. The system's own mode ids are not always distinct. */
static const char *mode_name(CGDisplayModeRef m, char *buf, size_t len) {
    snprintf(buf, len, "%zux%zu@%.3f", CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m),
             CGDisplayModeGetRefreshRate(m));
    return buf;
}

/* Lists the modes, or switches to the first one with the given name. */
static int display_modes(const char *wanted) {
    const CGDirectDisplayID display = CGMainDisplayID();
    CFArrayRef modes = display != kCGNullDirectDisplay ? CGDisplayCopyAllDisplayModes(display, NULL) : NULL;
    CGDisplayModeRef now = modes ? CGDisplayCopyDisplayMode(display) : NULL;
    if (!modes || !now) {
        fprintf(stderr, "no display in this session\n");
        if (modes) CFRelease(modes);
        return 1;
    }
    char current[64], name[64];
    mode_name(now, current, sizeof current);
    int rc = wanted ? 1 : 0;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)(uintptr_t)CFArrayGetValueAtIndex(modes, i);
        mode_name(m, name, sizeof name);
        if (!wanted) {
            printf("mode %s%s\n", name, strcmp(name, current) ? "" : " [current]");
        } else if (!strcmp(name, wanted)) {
            CGDisplayConfigRef change = NULL;
            CGError err = CGBeginDisplayConfiguration(&change);
            if (err == kCGErrorSuccess) {
                err = CGConfigureDisplayWithDisplayMode(change, display, m, NULL);
                if (err == kCGErrorSuccess)
                    err = CGCompleteDisplayConfiguration(change, kCGConfigureForSession);
                else
                    CGCancelDisplayConfiguration(change);
            }
            printf("%s %s (error %d)\n", err == kCGErrorSuccess ? "switched to" : "FAIL switching to", name,
                   (int)err);
            rc = err != kCGErrorSuccess;
            break;
        }
    }
    CGDisplayModeRelease(now);
    CFRelease(modes);
    return rc;
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        int args; /* before the UID */
        bool optional;
    } cmds[] = {{"clock", 1, true},    {"tone", 1, true},       {"setvolume", 2, false},
                {"setrate", 1, false}, {"setformat", 3, false}, {"controls", 0, true},
                {"volume", 0, true},   {"formats", 0, true},    {"exact", 0, true}};
    const char *cmd = argc > 1 ? argv[1] : "";
    if (!strcmp(cmd, "list") && argc == 2) return list_devices();
    if (!strcmp(cmd, "modes") && argc == 2) return display_modes(NULL);
    if (!strcmp(cmd, "mode") && argc == 3) return display_modes(argv[2]);
    int at = -1;
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
        if (!strcmp(cmd, cmds[i].name) && (cmds[i].optional || argc >= 2 + cmds[i].args))
            at = 2 + cmds[i].args;
    if (at < 0) {
        fprintf(stderr,
                "usage: %s list | clock [secs] [UID] [frames] | controls [UID] | volume [UID] |\n"
                "       setvolume <0..1> <0|1> [UID] | formats [UID] | setrate <Hz> [UID] | exact [UID] |\n"
                "       setformat <Hz> <channels> <bits> [UID] |\n"
                "       tone [dBFS] [UID] | modes | mode <WxH@Hz>\n",
                argv[0]);
        return 2;
    }
    const AudioObjectID dev = find_device(argc > at ? argv[at] : NULL);
    if (dev == kAudioObjectUnknown) return 1;
    if (!strcmp(cmd, "clock"))
        return clock_check(dev, argc > 2 ? atof(argv[2]) : 20.0, argc > 4 ? (UInt32)atoi(argv[4]) : 0);
    if (!strcmp(cmd, "volume")) return show_volume(dev);
    if (!strcmp(cmd, "setvolume")) return set_volume(dev, (Float32)atof(argv[2]), (UInt32)atoi(argv[3]));
    if (!strcmp(cmd, "setrate")) return set_rate(dev, atof(argv[2]));
    if (!strcmp(cmd, "formats")) return formats(dev, 0, 0, 0);
    if (!strcmp(cmd, "setformat"))
        return formats(dev, atof(argv[2]), (UInt32)atoi(argv[3]), (UInt32)atoi(argv[4]));
    if (!strcmp(cmd, "exact")) return exact_check(dev);
    if (!strcmp(cmd, "tone")) return tones(dev, argc > 2 ? atof(argv[2]) : -30.0);
    return controls_check(dev);
}
