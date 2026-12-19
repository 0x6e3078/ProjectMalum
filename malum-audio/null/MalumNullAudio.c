/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Project Malum contributors
 *
 * MalumNullAudio: a CoreAudio output device that throws its samples away.
 *
 * Malum has no working sound hardware yet, and some apps refuse to play anything when the system has no
 * output device at all (Safari shows a video error instead of playing). This AudioServerPlugIn publishes
 * one stereo 32-bit float device, "Malum Null Audio", whose clock runs from mach_absolute_time() so that
 * playback advances in real time. Written from the AudioServerPlugIn.h and AudioHardwareBase.h contract
 * only; see CLEANROOM.md.
 *
 * Objects: the plug-in (1) owns one device (2), which owns one output stream (3), a volume control (4)
 * and a mute control (5). Nothing here allocates after Initialize() except the CFUUID in QueryInterface.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define NA_DEVICE_NAME "Malum Null Audio"
#define NA_MAKER "Project Malum"
#define NA_DEVICE_UID "org.projectmalum.audio.null:output"
#define NA_MODEL_UID "org.projectmalum.audio.null:model"

enum {
    kObjPlugIn = kAudioObjectPlugInObject,
    kObjDevice = 2,
    kObjStream = 3,
    kObjVolume = 4,
    kObjMute = 5,
};

enum {
    kChannels = 2,
    kBytesPerFrame = kChannels * (UInt32)sizeof(Float32),
    /* Frames between two zero time stamps. The header asks for at least 10923. */
    kPeriodFrames = 16384,
};

static const Float64 kRates[] = {44100.0, 48000.0};
#define NA_RATE_COUNT ((UInt32)(sizeof kRates / sizeof kRates[0]))

/* Volume is linear in dB over this range. Nothing is attenuated: the samples are discarded anyway. */
static const Float32 kVolumeMinDb = -64.0f;
static const Float32 kVolumeMaxDb = 0.0f;

static struct {
    _Atomic(ULONG) refs;
    AudioServerPlugInHostRef host;
    double ticks_per_second;
    pthread_mutex_t io_lock; /* serialises StartIO/StopIO */
    UInt32 io_clients;       /* under io_lock */
    _Atomic(bool) running;
    _Atomic(double) rate;
    _Atomic(UInt64) anchor; /* host time of sample 0 of the current timeline */
    _Atomic(UInt64) seed;
    _Atomic(float) volume; /* scalar 0..1 */
    _Atomic(UInt32) muted;
} g = {
    .io_lock = PTHREAD_MUTEX_INITIALIZER,
    .rate = 48000.0,
    .seed = 1,
    .volume = 1.0f,
};

/* ---------------------------------------------------------------------------------------------- */
/* Small helpers                                                                                   */

static bool rate_supported(Float64 rate) {
    for (UInt32 i = 0; i < NA_RATE_COUNT; i++)
        if (rate == kRates[i]) return true;
    return false;
}

static AudioStreamBasicDescription stream_format(Float64 rate) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof f);
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
    f.mBytesPerPacket = kBytesPerFrame;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = kBytesPerFrame;
    f.mChannelsPerFrame = kChannels;
    f.mBitsPerChannel = 32;
    return f;
}

static bool format_acceptable(const AudioStreamBasicDescription *f) {
    return f->mFormatID == kAudioFormatLinearPCM && f->mFormatFlags == kAudioFormatFlagsNativeFloatPacked &&
           f->mChannelsPerFrame == kChannels && f->mBitsPerChannel == 32 &&
           f->mBytesPerFrame == kBytesPerFrame && f->mFramesPerPacket == 1 &&
           f->mBytesPerPacket == kBytesPerFrame && rate_supported(f->mSampleRate);
}

static Float32 clamp01(Float32 v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static Float32 scalar_to_db(Float32 s) {
    return kVolumeMinDb + clamp01(s) * (kVolumeMaxDb - kVolumeMinDb);
}

static Float32 db_to_scalar(Float32 db) {
    return clamp01((db - kVolumeMinDb) / (kVolumeMaxDb - kVolumeMinDb));
}

/* The current zero time stamp, computed rather than stored: the n-th period boundary at or before now.
 * Safe on the IO thread (atomics only, no locks). */
static void current_zero_stamp(Float64 *sample_time, UInt64 *host_time, UInt64 *seed) {
    const double ticks_per_period = (double)kPeriodFrames * g.ticks_per_second / atomic_load(&g.rate);
    const UInt64 anchor = atomic_load(&g.anchor);
    const UInt64 now = mach_absolute_time();
    const UInt64 periods = now > anchor ? (UInt64)((double)(now - anchor) / ticks_per_period) : 0;
    *sample_time = (Float64)periods * kPeriodFrames;
    *host_time = anchor + (UInt64)((double)periods * ticks_per_period);
    *seed = atomic_load(&g.seed);
}

/* ---------------------------------------------------------------------------------------------- */
/* Property replies
 *
 * One function per object answers every property it has. It writes through a Reply, which either
 * only counts bytes (out == NULL: HasProperty and GetPropertyDataSize) or copies them into the caller's
 * buffer (GetPropertyData). That keeps "has", "size" and "data" from drifting apart.                */

typedef struct {
    void *out; /* NULL when measuring */
    UInt32 room;
    UInt32 used;
} Reply;

static OSStatus reply_bytes(Reply *r, const void *src, UInt32 len) {
    if (r->out) {
        if (len > r->room - r->used) return kAudioHardwareBadPropertySizeError;
        if (len) memcpy((char *)r->out + r->used, src, len);
    }
    r->used += len;
    return noErr;
}

/* Arrays return as many whole items as fit. */
static OSStatus reply_items(Reply *r, const void *items, UInt32 count, UInt32 item_size) {
    if (r->out) {
        const UInt32 fit = (r->room - r->used) / item_size;
        if (count > fit) count = fit;
    }
    return reply_bytes(r, items, count * item_size);
}

static OSStatus reply_u32(Reply *r, UInt32 v) {
    return reply_bytes(r, &v, sizeof v);
}
static OSStatus reply_f32(Reply *r, Float32 v) {
    return reply_bytes(r, &v, sizeof v);
}
static OSStatus reply_f64(Reply *r, Float64 v) {
    return reply_bytes(r, &v, sizeof v);
}

/* CF objects are returned retained; the caller releases them. */
static OSStatus reply_cf(Reply *r, CFTypeRef obj) {
    if (r->out && r->room - r->used < sizeof obj) return kAudioHardwareBadPropertySizeError;
    if (r->out) CFRetain(obj);
    return reply_bytes(r, &obj, sizeof obj);
}

/* In-place conversions read their input from the caller's buffer. */
static OSStatus reply_convert(Reply *r, Float32 (*convert)(Float32)) {
    if (!r->out) return reply_f32(r, 0.0f);
    if (r->room < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
    Float32 v;
    memcpy(&v, r->out, sizeof v);
    return reply_f32(r, convert(v));
}

static OSStatus reply_formats(Reply *r) {
    AudioStreamRangedDescription list[NA_RATE_COUNT];
    for (UInt32 i = 0; i < NA_RATE_COUNT; i++) {
        list[i].mFormat = stream_format(kRates[i]);
        list[i].mSampleRateRange.mMinimum = kRates[i];
        list[i].mSampleRateRange.mMaximum = kRates[i];
    }
    return reply_items(r, list, NA_RATE_COUNT, sizeof list[0]);
}

static OSStatus describe_plugin(const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
                                Reply *r) {
    static const AudioObjectID devices[] = {kObjDevice};
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        return reply_u32(r, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        return reply_u32(r, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner:
        return reply_u32(r, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer:
        return reply_cf(r, CFSTR(NA_MAKER));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        return reply_items(r, devices, 1, sizeof devices[0]);
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyClockDeviceList:
        return reply_items(r, NULL, 0, sizeof(AudioObjectID));
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        AudioObjectID found = kAudioObjectUnknown;
        if (r->out) {
            if (!qdata || qsize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            CFStringRef uid;
            memcpy(&uid, qdata, sizeof uid);
            if (uid && CFStringCompare(uid, CFSTR(NA_DEVICE_UID), 0) == kCFCompareEqualTo) found = kObjDevice;
        }
        return reply_u32(r, found);
    }
    case kAudioPlugInPropertyResourceBundle:
        return reply_cf(r, CFSTR(""));
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus describe_device(const AudioObjectPropertyAddress *a, Reply *r) {
    static const AudioObjectID children[] = {kObjStream, kObjVolume, kObjMute};
    static const AudioObjectID controls[] = {kObjVolume, kObjMute};
    static const AudioObjectID self[] = {kObjDevice};
    static const UInt32 stereo_pair[] = {1, 2};
    const bool input_scope = a->mScope == kAudioObjectPropertyScopeInput;

    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        return reply_u32(r, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        return reply_u32(r, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner:
        return reply_u32(r, kObjPlugIn);
    case kAudioObjectPropertyName:
        return reply_cf(r, CFSTR(NA_DEVICE_NAME));
    case kAudioObjectPropertyManufacturer:
        return reply_cf(r, CFSTR(NA_MAKER));
    case kAudioObjectPropertyOwnedObjects:
        return reply_items(r, children, input_scope ? 0 : 3, sizeof children[0]);
    case kAudioDevicePropertyConfigurationApplication:
        return reply_cf(r, CFSTR("com.apple.audio.AudioMIDISetup"));
    case kAudioDevicePropertyDeviceUID:
        return reply_cf(r, CFSTR(NA_DEVICE_UID));
    case kAudioDevicePropertyModelUID:
        return reply_cf(r, CFSTR(NA_MODEL_UID));
    case kAudioDevicePropertyTransportType:
        return reply_u32(r, kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices:
        return reply_items(r, self, 1, sizeof self[0]);
    case kAudioDevicePropertyClockDomain:
        return reply_u32(r, 0);
    case kAudioDevicePropertyDeviceIsAlive:
        return reply_u32(r, 1);
    case kAudioDevicePropertyDeviceIsRunning:
        return reply_u32(r, atomic_load(&g.running) ? 1 : 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        return reply_u32(r, input_scope ? 0 : 1);
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        return reply_u32(r, input_scope ? 0 : 1);
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
        return reply_u32(r, 0);
    case kAudioDevicePropertyStreams:
        return reply_items(r, children, input_scope ? 0 : 1, sizeof children[0]);
    case kAudioObjectPropertyControlList:
        return reply_items(r, controls, 2, sizeof controls[0]);
    case kAudioDevicePropertyNominalSampleRate:
        return reply_f64(r, atomic_load(&g.rate));
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        AudioValueRange ranges[NA_RATE_COUNT];
        for (UInt32 i = 0; i < NA_RATE_COUNT; i++)
            ranges[i] = (AudioValueRange){kRates[i], kRates[i]};
        return reply_items(r, ranges, NA_RATE_COUNT, sizeof ranges[0]);
    }
    case kAudioDevicePropertyIsHidden:
        return reply_u32(r, 0);
    case kAudioDevicePropertyPreferredChannelsForStereo:
        return reply_bytes(r, stereo_pair, sizeof stereo_pair);
    case kAudioDevicePropertyPreferredChannelLayout: {
        /* AudioChannelLayout ends in a one-element array; room for the second description follows it. */
        struct {
            AudioChannelLayout layout;
            AudioChannelDescription right;
        } stereo;
        memset(&stereo, 0, sizeof stereo);
        stereo.layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        stereo.layout.mNumberChannelDescriptions = 2;
        stereo.layout.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
        stereo.right.mChannelLabel = kAudioChannelLabel_Right;
        const UInt32 size = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                     2 * sizeof(AudioChannelDescription));
        _Static_assert(offsetof(AudioChannelLayout, mChannelDescriptions) +
                               2 * sizeof(AudioChannelDescription) <=
                           sizeof stereo,
                       "stereo layout does not fit");
        return reply_bytes(r, &stereo, size);
    }
    case kAudioDevicePropertyZeroTimeStampPeriod:
        return reply_u32(r, kPeriodFrames);
    case kAudioDevicePropertyClockIsStable:
        return reply_u32(r, 1);
    case kAudioDevicePropertyClockAlgorithm:
        /* The stamps are exact multiples of the period, so they need no smoothing. */
        return reply_u32(r, kAudioDeviceClockAlgorithmRaw);
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus describe_stream(const AudioObjectPropertyAddress *a, Reply *r) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        return reply_u32(r, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        return reply_u32(r, kAudioStreamClassID);
    case kAudioObjectPropertyOwner:
        return reply_u32(r, kObjDevice);
    case kAudioObjectPropertyName:
        return reply_cf(r, CFSTR(NA_DEVICE_NAME " output"));
    case kAudioObjectPropertyOwnedObjects:
        return reply_items(r, NULL, 0, sizeof(AudioObjectID));
    case kAudioStreamPropertyIsActive:
        return reply_u32(r, 1);
    case kAudioStreamPropertyDirection:
        return reply_u32(r, 0); /* output */
    case kAudioStreamPropertyTerminalType:
        return reply_u32(r, kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel:
        return reply_u32(r, 1);
    case kAudioStreamPropertyLatency:
        return reply_u32(r, 0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
        const AudioStreamBasicDescription f = stream_format(atomic_load(&g.rate));
        return reply_bytes(r, &f, sizeof f);
    }
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return reply_formats(r);
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

/* Properties every control has. */
static OSStatus describe_control_common(const AudioObjectPropertyAddress *a, AudioClassID base,
                                        AudioClassID cls, Reply *r) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        return reply_u32(r, base);
    case kAudioObjectPropertyClass:
        return reply_u32(r, cls);
    case kAudioObjectPropertyOwner:
        return reply_u32(r, kObjDevice);
    case kAudioObjectPropertyOwnedObjects:
        return reply_items(r, NULL, 0, sizeof(AudioObjectID));
    case kAudioControlPropertyScope:
        return reply_u32(r, kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement:
        return reply_u32(r, kAudioObjectPropertyElementMain);
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus describe_volume(const AudioObjectPropertyAddress *a, Reply *r) {
    switch (a->mSelector) {
    case kAudioLevelControlPropertyScalarValue:
        return reply_f32(r, atomic_load(&g.volume));
    case kAudioLevelControlPropertyDecibelValue:
        return reply_f32(r, scalar_to_db(atomic_load(&g.volume)));
    case kAudioLevelControlPropertyDecibelRange: {
        const AudioValueRange range = {kVolumeMinDb, kVolumeMaxDb};
        return reply_bytes(r, &range, sizeof range);
    }
    case kAudioLevelControlPropertyConvertScalarToDecibels:
        return reply_convert(r, scalar_to_db);
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        return reply_convert(r, db_to_scalar);
    default:
        return describe_control_common(a, kAudioLevelControlClassID, kAudioVolumeControlClassID, r);
    }
}

static OSStatus describe_mute(const AudioObjectPropertyAddress *a, Reply *r) {
    if (a->mSelector == kAudioBooleanControlPropertyValue) return reply_u32(r, atomic_load(&g.muted));
    return describe_control_common(a, kAudioBooleanControlClassID, kAudioMuteControlClassID, r);
}

static OSStatus describe(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qsize,
                         const void *qdata, Reply *r) {
    if (!a) return kAudioHardwareIllegalOperationError;
    switch (obj) {
    case kObjPlugIn:
        return describe_plugin(a, qsize, qdata, r);
    case kObjDevice:
        return describe_device(a, r);
    case kObjStream:
        return describe_stream(a, r);
    case kObjVolume:
        return describe_volume(a, r);
    case kObjMute:
        return describe_mute(a, r);
    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---------------------------------------------------------------------------------------------- */
/* Changing things                                                                                 */

static bool property_settable(AudioObjectID obj, AudioObjectPropertySelector sel) {
    switch (obj) {
    case kObjDevice:
        return sel == kAudioDevicePropertyNominalSampleRate;
    case kObjStream:
        return sel == kAudioStreamPropertyVirtualFormat || sel == kAudioStreamPropertyPhysicalFormat;
    case kObjVolume:
        return sel == kAudioLevelControlPropertyScalarValue || sel == kAudioLevelControlPropertyDecibelValue;
    case kObjMute:
        return sel == kAudioBooleanControlPropertyValue;
    default:
        return false;
    }
}

static void notify(AudioObjectID obj, const AudioObjectPropertySelector *sels, UInt32 count) {
    AudioObjectPropertyAddress addrs[2];
    if (!g.host || count > 2) return;
    for (UInt32 i = 0; i < count; i++)
        addrs[i] = (AudioObjectPropertyAddress){sels[i], kAudioObjectPropertyScopeGlobal,
                                                kAudioObjectPropertyElementMain};
    g.host->PropertiesChanged(g.host, obj, count, addrs);
}

/* A new rate changes IO, so the host has to stop IO and call PerformDeviceConfigurationChange() first.
 * The requested rate travels as the change action. */
static OSStatus request_rate(Float64 rate) {
    if (!rate_supported(rate)) return kAudioDeviceUnsupportedFormatError;
    if (rate == atomic_load(&g.rate)) return noErr;
    if (!g.host) return kAudioHardwareNotRunningError;
    return g.host->RequestDeviceConfigurationChange(g.host, kObjDevice, (UInt64)rate, NULL);
}

static void set_volume(Float32 scalar) {
    static const AudioObjectPropertySelector changed[] = {kAudioLevelControlPropertyScalarValue,
                                                          kAudioLevelControlPropertyDecibelValue};
    atomic_store(&g.volume, clamp01(scalar));
    notify(kObjVolume, changed, 2);
}

static OSStatus set_property(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 size,
                             const void *data) {
    switch (obj) {
    case kObjDevice: {
        Float64 rate;
        if (size < sizeof rate) return kAudioHardwareBadPropertySizeError;
        memcpy(&rate, data, sizeof rate);
        return request_rate(rate);
    }
    case kObjStream: {
        AudioStreamBasicDescription f;
        if (size < sizeof f) return kAudioHardwareBadPropertySizeError;
        memcpy(&f, data, sizeof f);
        if (!format_acceptable(&f)) return kAudioDeviceUnsupportedFormatError;
        return request_rate(f.mSampleRate);
    }
    case kObjVolume: {
        Float32 v;
        if (size < sizeof v) return kAudioHardwareBadPropertySizeError;
        memcpy(&v, data, sizeof v);
        set_volume(a->mSelector == kAudioLevelControlPropertyDecibelValue ? db_to_scalar(v) : v);
        return noErr;
    }
    case kObjMute: {
        static const AudioObjectPropertySelector changed[] = {kAudioBooleanControlPropertyValue};
        UInt32 v;
        if (size < sizeof v) return kAudioHardwareBadPropertySizeError;
        memcpy(&v, data, sizeof v);
        atomic_store(&g.muted, v ? 1u : 0u);
        notify(kObjMute, changed, 1);
        return noErr;
    }
    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---------------------------------------------------------------------------------------------- */
/* AudioServerPlugInDriverInterface                                                                */

/* The IO-thread entry points carry the header's real-time attribute. */
static OSStatus na_zero_time_stamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                   Float64 *sample_time, UInt64 *host_time, UInt64 *seed) CA_REALTIME_API;
static OSStatus na_io_phase(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 op,
                            UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) CA_REALTIME_API;
static OSStatus na_do_io(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                         UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle,
                         void *main_buffer, void *secondary_buffer) CA_REALTIME_API;

static AudioServerPlugInDriverInterface g_interface;
static AudioServerPlugInDriverInterface *g_interface_ptr = &g_interface;
#define NA_DRIVER (&g_interface_ptr) /* an AudioServerPlugInDriverRef */

static ULONG na_add_ref(void *driver) {
    if (driver != NA_DRIVER) return 0;
    return atomic_fetch_add(&g.refs, 1) + 1;
}

static ULONG na_release(void *driver) {
    if (driver != NA_DRIVER) return 0;
    ULONG refs = atomic_load(&g.refs);
    /* The driver is static, so the count only reports; it never frees anything. */
    while (refs > 0 && !atomic_compare_exchange_weak(&g.refs, &refs, refs - 1)) {
    }
    return refs > 0 ? refs - 1 : 0;
}

static HRESULT na_query_interface(void *driver, REFIID iid, LPVOID *out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (driver != NA_DRIVER) return E_NOINTERFACE;
    CFUUIDRef asked = CFUUIDCreateFromUUIDBytes(NULL, iid);
    if (!asked) return E_OUTOFMEMORY;
    const bool known = CFEqual(asked, IUnknownUUID) || CFEqual(asked, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(asked);
    if (!known) return E_NOINTERFACE;
    na_add_ref(driver);
    *out = driver;
    return S_OK;
}

static OSStatus na_initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    mach_timebase_info_data_t tb;
    if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0) return kAudioHardwareUnspecifiedError;
    g.ticks_per_second = 1.0e9 * (double)tb.denom / (double)tb.numer;
    g.host = host;
    return noErr;
}

static OSStatus na_create_device(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                                 const AudioServerPlugInClientInfo *client, AudioObjectID *out) {
    (void)driver, (void)description, (void)client, (void)out;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus na_destroy_device(AudioServerPlugInDriverRef driver, AudioObjectID device) {
    (void)driver, (void)device;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus na_client_changed(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                  const AudioServerPlugInClientInfo *client) {
    (void)client;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static OSStatus na_perform_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                  void *info) {
    (void)info;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    const Float64 rate = (Float64)action;
    if (!rate_supported(rate)) return kAudioDeviceUnsupportedFormatError;
    atomic_store(&g.rate, rate);
    return noErr;
}

static OSStatus na_abort_change(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                void *info) {
    (void)action, (void)info;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static Boolean na_has_property(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
                               const AudioObjectPropertyAddress *a) {
    (void)pid;
    Reply probe = {0};
    return driver == NA_DRIVER && describe(obj, a, 0, NULL, &probe) == noErr;
}

static OSStatus na_is_settable(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
                               const AudioObjectPropertyAddress *a, Boolean *out) {
    (void)pid;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (!a || !out) return kAudioHardwareIllegalOperationError;
    Reply probe = {0};
    const OSStatus st = describe(obj, a, 0, NULL, &probe);
    if (st != noErr) return st;
    *out = property_settable(obj, a->mSelector);
    return noErr;
}

static OSStatus na_get_size(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
                            const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata,
                            UInt32 *out) {
    (void)pid;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (!out) return kAudioHardwareIllegalOperationError;
    Reply probe = {0};
    const OSStatus st = describe(obj, a, qsize, qdata, &probe);
    if (st == noErr) *out = probe.used;
    return st;
}

static OSStatus na_get_data(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
                            const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata, UInt32 size,
                            UInt32 *out_size, void *out) {
    (void)pid;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (!out || !out_size) return kAudioHardwareIllegalOperationError;
    Reply reply = {out, size, 0};
    const OSStatus st = describe(obj, a, qsize, qdata, &reply);
    if (st == noErr) *out_size = reply.used;
    return st;
}

static OSStatus na_set_data(AudioServerPlugInDriverRef driver, AudioObjectID obj, pid_t pid,
                            const AudioObjectPropertyAddress *a, UInt32 qsize, const void *qdata, UInt32 size,
                            const void *data) {
    (void)pid, (void)qsize, (void)qdata;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (!a || !data) return kAudioHardwareIllegalOperationError;
    Reply probe = {0};
    const OSStatus st = describe(obj, a, 0, NULL, &probe);
    if (st != noErr) return st;
    if (!property_settable(obj, a->mSelector)) return kAudioHardwareUnsupportedOperationError;
    return set_property(obj, a, size, data);
}

static OSStatus na_start_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    (void)client;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&g.io_lock);
    if (g.io_clients++ == 0) {
        /* First client: start a new timeline now. */
        atomic_store(&g.anchor, mach_absolute_time());
        atomic_fetch_add(&g.seed, 1);
        atomic_store(&g.running, true);
    }
    pthread_mutex_unlock(&g.io_lock);
    return noErr;
}

static OSStatus na_stop_io(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
    (void)client;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&g.io_lock);
    if (g.io_clients > 0 && --g.io_clients == 0) atomic_store(&g.running, false);
    pthread_mutex_unlock(&g.io_lock);
    return noErr;
}

static OSStatus na_zero_time_stamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                   Float64 *sample_time, UInt64 *host_time, UInt64 *seed) {
    (void)client;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    current_zero_stamp(sample_time, host_time, seed);
    return noErr;
}

static OSStatus na_will_do(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 op,
                           Boolean *will_do, Boolean *in_place) {
    (void)client;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    /* Only the final write is needed; it is where the samples get dropped. */
    if (will_do) *will_do = op == kAudioServerPlugInIOOperationWriteMix;
    if (in_place) *in_place = true;
    return noErr;
}

static OSStatus na_io_phase(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 op,
                            UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)client, (void)op, (void)frames, (void)cycle;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    return device == kObjDevice ? noErr : kAudioHardwareBadDeviceError;
}

static OSStatus na_do_io(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                         UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle,
                         void *main_buffer, void *secondary_buffer) {
    (void)client, (void)op, (void)frames, (void)cycle, (void)main_buffer, (void)secondary_buffer;
    if (driver != NA_DRIVER) return kAudioHardwareBadObjectError;
    if (device != kObjDevice) return kAudioHardwareBadDeviceError;
    /* The mixed output is discarded here. */
    return stream == kObjStream ? noErr : kAudioHardwareBadStreamError;
}

static AudioServerPlugInDriverInterface g_interface = {
    ._reserved = NULL,
    .QueryInterface = na_query_interface,
    .AddRef = na_add_ref,
    .Release = na_release,
    .Initialize = na_initialize,
    .CreateDevice = na_create_device,
    .DestroyDevice = na_destroy_device,
    .AddDeviceClient = na_client_changed,
    .RemoveDeviceClient = na_client_changed,
    .PerformDeviceConfigurationChange = na_perform_change,
    .AbortDeviceConfigurationChange = na_abort_change,
    .HasProperty = na_has_property,
    .IsPropertySettable = na_is_settable,
    .GetPropertyDataSize = na_get_size,
    .GetPropertyData = na_get_data,
    .SetPropertyData = na_set_data,
    .StartIO = na_start_io,
    .StopIO = na_stop_io,
    .GetZeroTimeStamp = na_zero_time_stamp,
    .WillDoIOOperation = na_will_do,
    .BeginIOOperation = na_io_phase,
    .DoIOOperation = na_do_io,
    .EndIOOperation = na_io_phase,
};

/* CFPlugIn factory, named in Info.plist under CFPlugInFactories. */
__attribute__((visibility("default"))) void *MalumNullAudio_Create(CFAllocatorRef allocator, CFUUIDRef type);

void *MalumNullAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    na_add_ref(NA_DRIVER);
    return NA_DRIVER;
}
