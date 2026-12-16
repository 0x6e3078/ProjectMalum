/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * IOAudioFamily subclassing (`RavynBCM2712HDMIAudio` / `RavynBCM2712HDMIAudioEngine`) for
 * CoreAudio stereo LPCM output over BCM2712 HDMI.
 */

#include "hdmi_audio_bcm2712.hpp"
#include "hdmi_audio_format.hpp"
#include "vma2_kpi.hpp"

namespace ravyn {

// Kernel.framework IOAudioTypes.h, with Darwin ARM64 alignment.
struct _IOAudioStreamFormat {
    uint32_t channels, format, representation;
    uint8_t depth, width, alignment, byte_order, mixable;
    uint32_t driver_tag;
};
struct _IOAudioSampleRate {
    uint32_t whole, fraction;
};
static_assert(sizeof(_IOAudioStreamFormat) == 24 && offsetof(_IOAudioStreamFormat, driver_tag) == 20);
static_assert(sizeof(_IOAudioSampleRate) == 8);

} // namespace ravyn

namespace ravyn::hdmi_audio {
namespace {

using AudioFormat = _IOAudioStreamFormat;
using SampleRate = _IOAudioSampleRate;
struct FormatExtension;
using AudioDevice = IOAudioDevice;
using AudioEngine = IOAudioEngine;
using AudioEngineUserClient = IOAudioEngineUserClient;
using AudioStream = IOAudioStream;

constexpr uint32_t kLinearPcm = 0x6c70636d;     // 'lpcm'
constexpr uint32_t kSignedInt = 0x73696e74;     // 'sint'
constexpr uint32_t kHdmiTransport = 0x68646d69; // 'hdmi'
constexpr uint32_t kDirectionOutput = 0;
constexpr AudioFormat kFormat{kChannels, kLinearPcm, kSignedInt, 16, 16, 1, 1, 1, 0};
constexpr uint32_t kPcmBytes = kRingFrames * kChannels * sizeof(int16_t);
constexpr uint32_t kPcmAllocation = (kPcmBytes + kHostPageSize - 1) & ~(kHostPageSize - 1);
constexpr uint32_t kDeviceSize = 0xe0;
constexpr uint32_t kEngineSize = 0x118;
constexpr uint32_t kStreamSize = 0x150;
constexpr char kAudioFamily[] = "com.apple.iokit.IOAudioFamily";
// IOKit/IOReturn.h defines Offline as 0x2d7. Keep the existing shared
// alias out of this callback, since 0x2d9 means NotAttached.
constexpr IOReturn kPlaybackOffline = static_cast<IOReturn>(0xe00002d7u);
constexpr IOReturn kNoResources = static_cast<IOReturn>(0xe00002beu);
constexpr uint32_t kEngineStopped = 0;
constexpr uint32_t kTimerOnWorkLoop = 0xff; // kIOTimerEventSourceOptionsPriorityWorkLoop
constexpr uint32_t kWatchdogIntervalMs = 4;
constexpr uint64_t kStallIntervalNs = 64000000;

CustomMetaClass g_device_meta{}, g_engine_meta{};
AudioDevice *g_device;
AudioStream *g_stream;
IOBufferMemoryDescriptor *g_pcm_desc;
int16_t *g_pcm;
uint64_t *g_device_vtable, *g_engine_vtable;
uint32_t g_running, g_frame;
uint32_t g_rate_hz;
uint32_t g_last_polled_frame;
uint64_t g_last_progress, g_stall_interval;
IOTimerEventSource *g_watchdog;
bool g_timer_armed, g_restart_after_fault;

template <typename Object> void release(Object *object) noexcept {
    if (object) kpi_OSObject_release(reinterpret_cast<const OSObject *>(object));
}

OSObject *no_factory(const OSMetaClass *) noexcept {
    return nullptr;
}
const OSMetaClass *device_meta(AudioDevice *) noexcept {
    return g_device_meta.as_meta();
}
const OSMetaClass *engine_meta(AudioEngine *) noexcept {
    return g_engine_meta.as_meta();
}

void destroy_device(AudioDevice *device) noexcept {
    kpi_IOAudioDevice_dtor(device);
    kpi_IOFreeData(device, kDeviceSize);
}

void destroy_engine(AudioEngine *engine) noexcept {
    kpi_IOAudioEngine_dtor(engine);
    kpi_IOFreeData(engine, kEngineSize);
}

void release_watchdog(AudioEngine *engine) noexcept {
    if (!g_watchdog) return;
    kpi_IOTimerEventSource_cancelTimeout(g_watchdog);
    auto *loop = kpi_IOAudioEngine_getWorkLoop(engine);
    (void)kpi_IOWorkLoop_removeEventSource(loop, reinterpret_cast<IOEventSource *>(g_watchdog));
    release(g_watchdog);
    g_watchdog = nullptr;
    g_timer_armed = false;
}

void stop_service(AudioEngine *engine, IOService *provider) noexcept {
    release_watchdog(engine);
    kpi_IOAudioEngine_stop(engine, provider);
}

void free_engine(AudioEngine *engine) noexcept {
    release_watchdog(engine);
    // Let IOAudioFamily release the IOAudioStream before discarding its PCM buffer.
    kpi_IOAudioEngine_free(engine);
    g_stream = nullptr;
    g_pcm = nullptr;
    release(g_pcm_desc);
    g_pcm_desc = nullptr;
}

bool format_supported(const AudioFormat &format) noexcept {
    return format.channels == kFormat.channels && format.format == kFormat.format &&
           format.representation == kFormat.representation && format.depth == kFormat.depth &&
           format.width == kFormat.width && format.alignment == kFormat.alignment &&
           format.byte_order == kFormat.byte_order && format.mixable == kFormat.mixable;
}

IOReturn format_changed(AudioEngine *, AudioStream *, const AudioFormat *format,
                        const SampleRate *rate) noexcept {
    if ((format && !format_supported(*format)) ||
        (rate && (rate->fraction != 0 || !supported_rate(sink_rates(), rate->whole) || rate->whole == 0)))
        return kIOReturnUnsupported;
    if (rate && rate->whole != g_rate_hz) {
        // IOAudioFamily pauses the engine before changing its sample rate.
        if (g_timer_armed) return kIOReturnBusy;
        g_rate_hz = rate->whole;
    }
    return kIOReturnSuccess;
}

IOReturn format_changed_extended(AudioEngine *engine, AudioStream *stream, const AudioFormat *format,
                                 const FormatExtension *, const SampleRate *rate) noexcept {
    return format_changed(engine, stream, format, rate);
}

bool valid_buffer(void *pcm, uint32_t first, uint32_t count, const AudioFormat *format,
                  AudioStream *stream) noexcept {
    return pcm == g_pcm && stream == g_stream && format && format_supported(*format) && first < kRingFrames &&
           count <= kRingFrames - first;
}

IOReturn clip(AudioEngine *, const void *mix, void *pcm, uint32_t first, uint32_t count,
              const AudioFormat *format, AudioStream *stream) noexcept {
    if (!mix || !valid_buffer(pcm, first, count, format, stream)) return kIOReturnBadArgument;
    const auto *bits = static_cast<const uint8_t *>(mix);
    auto *samples = static_cast<int16_t *>(pcm);
    for (uint32_t frame = first; frame < first + count; ++frame) {
        const uint32_t sample = frame * kChannels;
        uint32_t left_bits, right_bits;
        mem_copy(&left_bits, bits + sample * sizeof(uint32_t), sizeof(left_bits));
        mem_copy(&right_bits, bits + (sample + 1) * sizeof(uint32_t), sizeof(right_bits));
        const int16_t left = pcm16(left_bits), right = pcm16(right_bits);
        samples[sample] = left;
        samples[sample + 1] = right;
        write_frame(frame, left, right);
    }
    write_barrier();
    return kIOReturnSuccess;
}

IOReturn erase(AudioEngine *engine, const void *mix, void *pcm, uint32_t first, uint32_t count,
               const AudioFormat *format, AudioStream *stream) noexcept {
    if (!valid_buffer(pcm, first, count, format, stream)) return kIOReturnBadArgument;
    const IOReturn ret = kpi_IOAudioEngine_eraseOutputSamples(engine, mix, pcm, first, count, format, stream);
    if (ret != kIOReturnSuccess) return ret;
    for (uint32_t frame = first; frame < first + count; ++frame)
        write_frame(frame, 0, 0);
    write_barrier();
    return kIOReturnSuccess;
}

void stop_failed_stream(AudioEngine *engine, const char *why, bool hdmi_active) noexcept {
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
    g_restart_after_fault = true;
    log_transport_state(hdmi_active);
    klog("[RAVYN-AUDIO] watchdog: %s, last frame=%u\n", why, g_last_polled_frame);
    // On the engine's work loop, use IOAudioFamily's stop path. It cancels
    // this timer via performAudioEngineStop, then updates state and notifies HAL.
    const IOReturn ret = kpi_IOAudioEngine_stopAudioEngine(engine);
    klog("[RAVYN-AUDIO] watchdog stopAudioEngine rc=0x%08x engine=%u\n", ret,
         kpi_IOAudioEngine_getState(engine));
}

void timer_tick(OSObject *target, IOTimerEventSource *timer) noexcept {
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) == 0) return;
    auto *engine = reinterpret_cast<AudioEngine *>(target);
    const uint64_t now = kpi_mach_absolute_time();
    uint32_t frame = g_last_polled_frame;
    const bool present = link_ok() && link_clock_unchanged();
    const bool advanced = present && dma_frame(frame) && frame != g_last_polled_frame;
    if (advanced) {
        g_last_progress = now;
        if (frame < g_last_polled_frame) {
            uint64_t elapsed = 0;
            kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(frame) * 1000000000ULL / g_rate_hz,
                                            &elapsed);
            uint64_t timestamp = now >= elapsed ? now - elapsed : now;
            kpi_IOAudioEngine_takeTimeStamp(engine, true, &timestamp);
        }
        g_last_polled_frame = frame;
        __atomic_store_n(&g_frame, frame, __ATOMIC_RELAXED);
    }
    if (!present || now - g_last_progress >= g_stall_interval) {
        stop_failed_stream(engine, present ? "DMA position stalled" : "HDMI link changed", present);
        return;
    }
    if (kpi_IOTimerEventSource_setTimeoutMS(timer, kWatchdogIntervalMs) != kIOReturnSuccess) {
        stop_failed_stream(engine, "could not rearm watchdog", present);
    }
}

uint32_t current_frame(AudioEngine *) noexcept {
    uint32_t frame;
    if (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE) != 0 && dma_frame(frame)) return frame;
    return __atomic_load_n(&g_frame, __ATOMIC_RELAXED);
}

bool high_res_intervals(AudioEngine *) noexcept {
    return false;
}

IOReturn start_client(AudioEngine *engine, AudioEngineUserClient *client) noexcept {
    const uint32_t state = kpi_IOAudioEngine_getState(engine);
    const uint32_t power = kpi_IOAudioDevice_getPowerState(g_device);
    const uint32_t pending = kpi_IOAudioDevice_getPendingPowerState(g_device);
    klog("[RAVYN-AUDIO] startClient: engine=%u power=%u pending=%u\n", state, power, pending);
    const IOReturn rc = kpi_IOAudioEngine_startClient(engine, client);
    klog("[RAVYN-AUDIO] startClient rc=0x%08x\n", rc);
    return rc;
}

IOReturn increment_active_clients(AudioEngine *engine) noexcept {
    if (g_restart_after_fault && kpi_IOAudioEngine_getState(engine) != kEngineStopped)
        return kPlaybackOffline;
    IOReturn ret = kpi_IOAudioEngine_incrementActiveUserClients(engine);
    if (ret != kIOReturnSuccess || !g_restart_after_fault) return ret;
    // If any earlier clients are still online, the native increment does
    // not start a stopped engine. Restart here and roll back this client on failure.
    ret = kpi_IOAudioEngine_startAudioEngine(engine);
    if (ret != kIOReturnSuccess) (void)kpi_IOAudioEngine_decrementActiveUserClients(engine);
    return ret;
}

IOReturn start_engine(AudioEngine *engine) noexcept {
    klog("[RAVYN-AUDIO] performAudioEngineStart: PCM=%u Hz timer=%u\n", g_rate_hz, g_timer_armed ? 1u : 0u);
    if (g_timer_armed) return kIOReturnBusy;
    if (!g_watchdog) {
        auto *loop = kpi_IOAudioEngine_getWorkLoop(engine);
        if (!loop) return kNoResources;
        auto *timer =
            kpi_IOTimerEventSource_create(kTimerOnWorkLoop, reinterpret_cast<OSObject *>(engine), timer_tick);
        if (!timer) return kIOReturnNoMemory;
        const IOReturn ret = kpi_IOWorkLoop_addEventSource(loop, reinterpret_cast<IOEventSource *>(timer));
        if (ret != kIOReturnSuccess) {
            release(timer);
            return ret;
        }
        g_watchdog = timer;
    }
    g_last_polled_frame = 0;
    __atomic_store_n(&g_frame, 0, __ATOMIC_RELAXED);
    mem_zero(g_pcm, kPcmBytes);
    if (!start(g_rate_hz)) return kPlaybackOffline;
    kpi_IOAudioEngine_takeTimeStamp(engine, false, nullptr);
    g_last_progress = kpi_mach_absolute_time();
    kpi_nanoseconds_to_absolutetime(kStallIntervalNs, &g_stall_interval);
    const IOReturn ret = kpi_IOTimerEventSource_setTimeoutMS(g_watchdog, kWatchdogIntervalMs);
    if (ret != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] start rejected: could not arm DMA watchdog rc=0x%08x\n", ret);
        (void)stop();
        return ret;
    }
    g_timer_armed = true;
    g_restart_after_fault = false;
    __atomic_store_n(&g_running, 1, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

IOReturn stop_engine(AudioEngine *) noexcept {
    __atomic_store_n(&g_running, 0, __ATOMIC_RELEASE);
    if (g_timer_armed) {
        kpi_IOTimerEventSource_cancelTimeout(g_watchdog);
        g_timer_armed = false;
    }
    return stop() ? kIOReturnSuccess : kIOReturnIOError;
}

bool engine_init_hardware(AudioEngine *engine, IOService *provider) noexcept {
    if (!kpi_IOAudioEngine_initHardware(engine, provider)) return false;
    const uint8_t rates = sink_rates();
    const PcmRate *initial = supported_rate(rates, 0);
    if (!initial) return false;
    g_rate_hz = initial->hz;
    const SampleRate sample_rate{g_rate_hz, 0};
    kpi_IOAudioEngine_setDescription(engine, sink_name());
    kpi_IOAudioEngine_setSampleRate(engine, &sample_rate);
    kpi_IOAudioEngine_setNumSampleFramesPerBuffer(engine, kRingFrames);
    // Give CoreAudio enough lead to stay ahead of the DMA read pointer and FIFO.
    kpi_IOAudioEngine_setSampleOffset(engine, kBlockFrames);
    g_pcm_desc = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kPcmAllocation, kHostPageSize);
    if (!g_pcm_desc) return false;
    g_pcm = static_cast<int16_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_pcm_desc));
    if (!g_pcm) return false;
    mem_zero(g_pcm, kPcmAllocation);
    auto *stream = kpi_IOAudioStream_alloc(&kpi_gMetaClass_IOAudioStream);
    if (!stream) return false;
    bool ok =
        kpi_IOAudioStream_initWithAudioEngine(stream, engine, kDirectionOutput, 1, sink_name(), nullptr);
    if (ok) {
        kpi_IOAudioStream_setSampleBuffer(stream, g_pcm, kPcmBytes);
        for (const auto &rate : kPcmRates) {
            if ((rate.cta_bit & rates) == 0) continue;
            const SampleRate available{rate.hz, 0};
            kpi_IOAudioStream_addAvailableFormat(stream, &kFormat, &available, &available, nullptr, 0);
        }
        ok = kpi_IOAudioStream_setFormat(stream, &kFormat, false) == kIOReturnSuccess &&
             kpi_IOAudioEngine_addAudioStream(engine, stream) == kIOReturnSuccess;
    }
    if (ok) g_stream = stream;
    release(stream);
    return ok;
}

bool device_init_hardware(AudioDevice *device, IOService *provider) noexcept {
    if (!kpi_IOAudioDevice_initHardware(device, provider)) return false;
    kpi_IOAudioDevice_setDeviceName(device, sink_name());
    kpi_IOAudioDevice_setManufacturerName(device, "Broadcom");
    kpi_IOAudioDevice_setDeviceModelName(device, controller_compatible());
    kpi_IOAudioDevice_setDeviceTransportType(device, kHdmiTransport);
    auto *engine = static_cast<AudioEngine *>(kpi_IOMallocData(kEngineSize));
    if (!engine) return false;
    mem_zero(engine, kEngineSize);
    kpi_IOAudioEngine_ctor(engine, g_engine_meta.as_meta());
    install_vptr(engine, g_engine_vtable);
    kpi_OSMetaClass_instanceConstructed(g_engine_meta.as_meta());
    const bool ok = kpi_IOAudioEngine_init(engine, nullptr) &&
                    kpi_IOAudioDevice_activateAudioEngine(device, engine) == kIOReturnSuccess;
    release(engine);
    return ok;
}

bool make_classes() noexcept {
    klog("[RAVYN-AUDIO] IOAudioFamily before load: device=0x%x engine=0x%x stream=0x%x\n",
         kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice),
         kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine),
         kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream));
    // The kernel collection contains the classes even before the kext initializes them.
    const int load_rc = kpi_OSKextLoadKextWithIdentifier(kAudioFamily);
    const uint32_t device_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice);
    const uint32_t engine_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine);
    const uint32_t stream_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream);
    klog("[RAVYN-AUDIO] IOAudioFamily load rc=0x%x: device=0x%x engine=0x%x stream=0x%x\n", load_rc,
         device_size, engine_size, stream_size);
    if (load_rc != 0 || device_size != kDeviceSize || engine_size != kEngineSize ||
        stream_size != kStreamSize)
        return false;
    // Register the injected subclasses against their initialized parent kext.
    void *mod = kpi_OSMetaClass_preModLoad(kAudioFamily);
    if (!mod) {
        klog("[RAVYN-AUDIO] IOAudioFamily preModLoad failed\n");
        return false;
    }
    const bool classes =
        g_device_meta.init("RavynBCM2712HDMIAudio", &kpi_gMetaClass_IOAudioDevice, kDeviceSize, no_factory) &&
        g_engine_meta.init("RavynBCM2712HDMIAudioEngine", &kpi_gMetaClass_IOAudioEngine, kEngineSize,
                           no_factory);
    const int post_rc = kpi_OSMetaClass_postModLoad(mod);
    klog("[RAVYN-AUDIO] IOAudioFamily postModLoad rc=0x%x subclasses=%u\n", post_rc, classes ? 1u : 0u);
    if (post_rc != 0 || !classes) return false;
    g_device_vtable = clone_vtable(kpi_vtable_IOAudioDevice, kpi::kVtableSlotsIOAudioDevice);
    g_engine_vtable = clone_vtable(kpi_vtable_IOAudioEngine, kpi::kVtableSlotsIOAudioEngine);
    if (!g_device_vtable || !g_engine_vtable) {
        klog("[RAVYN-AUDIO] IOAudioFamily vtable allocation failed\n");
        return false;
    }
    set_vslot(g_device_vtable, kpi::kSlotDtorD0, destroy_device);
    set_vslot(g_device_vtable, kpi::kSlotGetMetaClass, device_meta);
    set_vslot(g_device_vtable, kpi::kSlotAudioDeviceInitHardware, device_init_hardware);
    set_vslot(g_engine_vtable, kpi::kSlotDtorD0, destroy_engine);
    set_vslot(g_engine_vtable, kpi::kSlotFree, free_engine);
    set_vslot(g_engine_vtable, kpi::kSlotStop, stop_service);
    set_vslot(g_engine_vtable, kpi::kSlotGetMetaClass, engine_meta);
    set_vslot(g_engine_vtable, kpi::kSlotAudioEngineInitHardware, engine_init_hardware);
    set_vslot(g_engine_vtable, kpi::kSlotAudioCurrentFrame, current_frame);
    set_vslot(g_engine_vtable, kpi::kSlotAudioHiRes, high_res_intervals);
    set_vslot(g_engine_vtable, kpi::kSlotAudioStartEngine, start_engine);
    set_vslot(g_engine_vtable, kpi::kSlotAudioStartClient, start_client);
    set_vslot(g_engine_vtable, kpi::kSlotAudioIncrementClients, increment_active_clients);
    set_vslot(g_engine_vtable, kpi::kSlotAudioStopEngine, stop_engine);
    set_vslot(g_engine_vtable, kpi::kSlotAudioFormat, format_changed);
    set_vslot(g_engine_vtable, kpi::kSlotAudioFormatExtended, format_changed_extended);
    set_vslot(g_engine_vtable, kpi::kSlotAudioClip, clip);
    set_vslot(g_engine_vtable, kpi::kSlotAudioErase, erase);
    return true;
}

} // namespace

bool register_device() noexcept {
    static bool attempted = false;
    if (!enabled() || __atomic_exchange_n(&attempted, true, __ATOMIC_ACQ_REL)) return false;
    if (!prepare()) {
        klog("[RAVYN-AUDIO] HDMI probe unavailable (boot sink, packet RAM or DMA channel)\n");
        return false;
    }
    const char *hardware = controller_compatible();
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) {
        klog("[RAVYN-AUDIO] IOResources unavailable\n");
        return false;
    }
    if (!make_classes()) {
        klog("[RAVYN-AUDIO] IOAudioFamily metaclasses unavailable\n");
        return false;
    }
    auto *device = static_cast<AudioDevice *>(kpi_IOMallocData(kDeviceSize));
    if (!device) return false;
    mem_zero(device, kDeviceSize);
    kpi_IOAudioDevice_ctor(device, g_device_meta.as_meta());
    install_vptr(device, g_device_vtable);
    kpi_OSMetaClass_instanceConstructed(g_device_meta.as_meta());
    auto *service = reinterpret_cast<IOService *>(device);
    if (!kpi_IOAudioDevice_init(device, nullptr) || !kpi_IOService_attach(service, resources)) {
        klog("[RAVYN-AUDIO] IOAudioDevice init or attach failed\n");
        release(device);
        return false;
    }
    kpi_IORegistryEntry_setName(service, "RavynBCM2712HDMIAudio", nullptr);
    kpi_IORegistryEntry_setPropStr(service, "compatible", hardware);
    g_device = device;
    if (!kpi_IOAudioDevice_start(device, resources)) {
        kpi_IOService_detach(service, resources);
        g_device = nullptr;
        release(device);
        klog("[RAVYN-AUDIO] IOAudioFamily engine start failed\n");
        return false;
    }
    kpi_IOService_registerService(service, 0);
    klog("[RAVYN-AUDIO] %s: IOAudioFamily stereo output for '%s' registered\n", hardware, sink_name());
    return true;
}

} // namespace ravyn::hdmi_audio
