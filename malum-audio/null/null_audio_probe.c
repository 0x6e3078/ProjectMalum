/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 *
 * malum-null-audio-probe: checks MalumNullAudio from the client side of the HAL.
 *
 *   malum-null-audio-probe                 show the device and the current default output
 *   malum-null-audio-probe default-uid     print the UID of the current default output device
 *   malum-null-audio-probe set-default UID make UID the default output and system output device
 *   malum-null-audio-probe set-rate HZ     switch the device's nominal rate (44100 or 48000)
 *   malum-null-audio-probe clock [secs]    run the device for secs (default 5) and compare its clock with
 *                                          mach_absolute_time()
 *
 * Exit status is 0 on success, 1 if the device is missing or a check fails, 2 on bad usage.
 */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NULL_UID "org.projectmalum.audio.null:output"

static AudioObjectPropertyAddress global(AudioObjectPropertySelector sel) {
    return (AudioObjectPropertyAddress){sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain};
}

static AudioObjectID device_for_uid(const char *uid_text) {
    CFStringRef uid = CFStringCreateWithCString(NULL, uid_text, kCFStringEncodingUTF8);
    AudioObjectPropertyAddress a = global(kAudioHardwarePropertyTranslateUIDToDevice);
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof dev;
    OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &dev);
    CFRelease(uid);
    return st == noErr ? dev : kAudioObjectUnknown;
}

static AudioObjectID default_output(void) {
    AudioObjectPropertyAddress a = global(kAudioHardwarePropertyDefaultOutputDevice);
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof dev;
    return AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &size, &dev) == noErr
               ? dev
               : kAudioObjectUnknown;
}

static int copy_string(AudioObjectID obj, AudioObjectPropertySelector sel, char *buf, size_t len) {
    AudioObjectPropertyAddress a = global(sel);
    CFStringRef s = NULL;
    UInt32 size = sizeof s;
    buf[0] = 0;
    if (AudioObjectGetPropertyData(obj, &a, 0, NULL, &size, &s) != noErr || !s) return -1;
    Boolean ok = CFStringGetCString(s, buf, (CFIndex)len, kCFStringEncodingUTF8);
    CFRelease(s);
    return ok ? 0 : -1;
}

static int set_default(const char *uid) {
    AudioObjectID dev = device_for_uid(uid);
    if (dev == kAudioObjectUnknown) {
        fprintf(stderr, "no device with UID %s\n", uid);
        return 1;
    }
    const AudioObjectPropertySelector sels[] = {kAudioHardwarePropertyDefaultOutputDevice,
                                                kAudioHardwarePropertyDefaultSystemOutputDevice};
    for (size_t i = 0; i < sizeof sels / sizeof sels[0]; i++) {
        AudioObjectPropertyAddress a = global(sels[i]);
        OSStatus st = AudioObjectSetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, sizeof dev, &dev);
        if (st != noErr) {
            fprintf(stderr, "setting default %u failed: %d\n", (unsigned)i, (int)st);
            return 1;
        }
    }
    printf("default output -> %s (id %u)\n", uid, (unsigned)dev);
    return 0;
}

static int set_rate(double hz) {
    AudioObjectID dev = device_for_uid(NULL_UID);
    if (dev == kAudioObjectUnknown) {
        fprintf(stderr, "Malum Null Audio not found\n");
        return 1;
    }
    AudioObjectPropertyAddress a = global(kAudioDevicePropertyNominalSampleRate);
    Float64 rate = hz;
    OSStatus st = AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof rate, &rate);
    if (st != noErr) {
        fprintf(stderr, "setting %.0f Hz failed: %d\n", hz, (int)st);
        return 1;
    }
    /* The change goes through the host's configuration change, so give it a moment. */
    for (int i = 0; i < 20; i++) {
        UInt32 size = sizeof rate;
        AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &rate);
        if (rate == hz) break;
        usleep(50000);
    }
    printf("nominal rate now %.0f Hz\n", rate);
    return rate == hz ? 0 : 1;
}

static int show(void) {
    char name[256], uid[256];
    AudioObjectID dev = device_for_uid(NULL_UID);
    if (dev == kAudioObjectUnknown) {
        printf("Malum Null Audio: not found\n");
        return 1;
    }
    AudioObjectPropertyAddress a = global(kAudioDevicePropertyNominalSampleRate);
    Float64 rate = 0;
    UInt32 size = sizeof rate;
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &rate);
    copy_string(dev, kAudioObjectPropertyName, name, sizeof name);
    printf("device %u: \"%s\" %s at %.0f Hz\n", (unsigned)dev, name, NULL_UID, rate);

    a = (AudioObjectPropertyAddress){kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                     kAudioObjectPropertyElementMain};
    AudioObjectID stream = kAudioObjectUnknown;
    size = sizeof stream;
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &stream);
    a = global(kAudioStreamPropertyVirtualFormat);
    AudioStreamBasicDescription f = {0};
    size = sizeof f;
    if (stream != kAudioObjectUnknown && AudioObjectGetPropertyData(stream, &a, 0, NULL, &size, &f) == noErr)
        printf("output format: %u ch, %u bit, flags 0x%x, %.0f Hz\n", (unsigned)f.mChannelsPerFrame,
               (unsigned)f.mBitsPerChannel, (unsigned)f.mFormatFlags, f.mSampleRate);

    AudioObjectID def = default_output();
    copy_string(def, kAudioDevicePropertyDeviceUID, uid, sizeof uid);
    printf("default output: id %u %s%s\n", (unsigned)def, uid, def == dev ? " (this device)" : "");
    return 0;
}

static _Atomic(UInt64) g_frames;

static OSStatus count_frames(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in,
                             const AudioTimeStamp *in_time, AudioBufferList *out,
                             const AudioTimeStamp *out_time, void *ctx) {
    (void)dev, (void)now, (void)in, (void)in_time, (void)out_time, (void)ctx;
    if (out && out->mNumberBuffers > 0) {
        memset(out->mBuffers[0].mData, 0, out->mBuffers[0].mDataByteSize);
        atomic_fetch_add(&g_frames, out->mBuffers[0].mDataByteSize / (2 * sizeof(Float32)));
    }
    return noErr;
}

static double host_seconds(UInt64 ticks) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return (double)ticks * tb.numer / tb.denom / 1e9;
}

static int clock_check(double secs) {
    AudioObjectID dev = device_for_uid(NULL_UID);
    if (dev == kAudioObjectUnknown) {
        fprintf(stderr, "Malum Null Audio not found\n");
        return 1;
    }
    AudioObjectPropertyAddress a = global(kAudioDevicePropertyNominalSampleRate);
    Float64 rate = 0;
    UInt32 size = sizeof rate;
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &size, &rate);

    AudioDeviceIOProcID proc = NULL;
    if (AudioDeviceCreateIOProcID(dev, count_frames, NULL, &proc) != noErr ||
        AudioDeviceStart(dev, proc) != noErr) {
        fprintf(stderr, "could not start the device\n");
        return 1;
    }
    usleep(500000); /* let the host lock on to the clock */
    AudioTimeStamp t0 = {0}, t1 = {0};
    OSStatus s0 = AudioDeviceGetCurrentTime(dev, &t0);
    const UInt64 f0 = atomic_load(&g_frames);
    usleep((useconds_t)(secs * 1e6));
    OSStatus s1 = AudioDeviceGetCurrentTime(dev, &t1);
    const UInt64 f1 = atomic_load(&g_frames);
    AudioDeviceStop(dev, proc);
    AudioDeviceDestroyIOProcID(dev, proc);
    if (s0 != noErr || s1 != noErr) {
        fprintf(stderr, "AudioDeviceGetCurrentTime failed: %d %d\n", (int)s0, (int)s1);
        return 1;
    }
    const double wall = host_seconds(t1.mHostTime - t0.mHostTime);
    const double clock_rate = (t1.mSampleTime - t0.mSampleTime) / wall;
    const double io_rate = (double)(f1 - f0) / wall;
    printf("nominal %.0f Hz, device clock %.1f Hz, IOProc %.1f frames/s over %.2f s\n", rate, clock_rate,
           io_rate, wall);
    /* Within 0.5 % for the clock; the IOProc count is quantised by its buffer size. */
    const int ok = fabs(clock_rate / rate - 1.0) < 0.005 && fabs(io_rate / rate - 1.0) < 0.05;
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc == 1) return show();
    if (!strcmp(argv[1], "default-uid") && argc == 2) {
        char uid[256];
        if (copy_string(default_output(), kAudioDevicePropertyDeviceUID, uid, sizeof uid)) return 1;
        printf("%s\n", uid);
        return 0;
    }
    if (!strcmp(argv[1], "set-default") && argc == 3) return set_default(argv[2]);
    if (!strcmp(argv[1], "set-rate") && argc == 3) return set_rate(atof(argv[2]));
    if (!strcmp(argv[1], "clock") && argc <= 3) return clock_check(argc == 3 ? atof(argv[2]) : 5.0);
    fprintf(stderr, "usage: %s [default-uid | set-default UID | set-rate HZ | clock [secs]]\n", argv[0]);
    return 2;
}
