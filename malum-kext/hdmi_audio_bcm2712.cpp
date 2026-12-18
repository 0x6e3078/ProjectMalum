/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * BCM2712 HDMI0/HDMI1 MAI audio transport, Audio InfoFrame slot management, and DMA40 channel 10
 * ring playback. Default OFF; enable with boot-arg `malum_hdmi_audio=1`.
 */

#include "hdmi_audio_bcm2712.hpp"

#include "firmware_fdt.hpp"
#include "hdmi_audio_format.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::hdmi_audio {
namespace {

// BCM2712 audio register banks for the two HDMI controllers.
struct PortRegisters {
    uint64_t hdmi, phy, rate_manager, packets;
    uint32_t mai_offset, clock_gate;
};
constexpr PortRegisters kPorts[] = {
    {0x107c701400ULL, 0x107c701d00ULL, 0x107c702000ULL, 0x107c703800ULL, 0x10, 1u << 3},
    {0x107c706400ULL, 0x107c706d00ULL, 0x107c707000ULL, 0x107c708800ULL, 0x30, 1u << 4},
};
constexpr uint64_t kHdAudio = 0x107c720000ULL;
constexpr uint64_t kDvpClock = 0x107c700000ULL;
constexpr uint64_t kDma10 = 0x1000010a00ULL;
constexpr uint32_t kDvpGateReg = 0x08;
constexpr uint32_t kMaiCtl = 0x00, kMaiThr = 0x04, kMaiFmt = 0x08, kMaiData = 0x0c, kMaiSmp = 0x10;
constexpr uint32_t kChannelMap = 0xa4, kMaiConfig = 0xa8, kAudioPacket = 0xc0;
constexpr uint32_t kPacketConfig = 0xc4, kPacketStatus = 0xcc, kCrp = 0xd0;
constexpr uint32_t kCts0 = 0xd4, kCts1 = 0xd8, kScheduler = 0xe8;
constexpr uint32_t kHotplug = 0x1c8;
constexpr uint32_t kPhyRef = 0x1c, kPhyPost = 0x28, kPhyVco = 0x2c;
constexpr uint32_t kPhyPllCfg = 0x44, kPhyWordSel = 0x54;
constexpr uint32_t kRmControl = 0x00, kRmOffset = 0x18, kRmFormat = 0x1c;
constexpr uint32_t kMaiEnable = 1u << 3;
constexpr uint32_t kMaiFlush = 1u << 9;
constexpr uint32_t kMaiReset = 1u;
constexpr uint32_t kMaiErrors = (1u << 15) | (1u << 2) | (1u << 1);
constexpr uint32_t kPacketEnable = 1u << 16;
constexpr uint32_t kAudioSlot = 4;
constexpr uint32_t kAudioSlotMask = 1u << kAudioSlot;
constexpr uint32_t kPacketStride = 0x24;
constexpr uint32_t kAudioSlotOffset = kAudioSlot * kPacketStride;
static_assert(sizeof(AudioInfoFrame) == kPacketStride);

constexpr uint32_t kDmaCs = 0x00, kDmaCb = 0x04, kDmaDebug = 0x0c;
constexpr uint32_t kDmaTi = 0x10, kDmaSrc = 0x14, kDmaSrcInfo = 0x18;
constexpr uint32_t kDmaLen = 0x24, kDmaNext = 0x28;
constexpr uint32_t kDmaActive = 1u, kDmaError = 1u << 10;
constexpr uint32_t kDmaOutstanding = 1u << 25, kDmaReset = 1u << 23;
constexpr uint32_t kDmaProtection = 3u << 8;
constexpr uint32_t kDmaRequestCsFlags = (0xffu << 16) | (3u << 28);

MmioRegion g_hdmi, g_mai, g_packet, g_clock, g_dma, g_phy, g_rm;
// Pinned for the boot. In particular, a failed DMA reset can never release an active ring.
platform::UncachedDmaRegion g_buffer;
uint32_t g_hvs_version;
uint32_t g_sink_state;
uint32_t g_sink_port;
uint32_t g_dma_config;
const char *g_controller_compatible;
uint8_t g_boot_edid[256];
size_t g_boot_edid_length;
char g_sink_name[32];
uint8_t g_sink_rates, g_iec_rate = 2;
uint32_t g_running_rm, g_running_vco, g_running_sink_state;
AudioInfoFrame g_previous_audio_info;
bool g_previous_audio_info_enabled;
constexpr uint32_t kSinkReady = 1u;
constexpr uint32_t kSinkInvalidated = 2u;
constexpr uint32_t kSinkFlags = kSinkReady | kSinkInvalidated;
constexpr uint32_t kSinkGenerationStep = kSinkFlags + 1u;
bool g_owned, g_ungated, g_dma_stuck;

bool sink_ready(uint32_t state) noexcept {
    return (state & kSinkFlags) == kSinkReady;
}

bool same_stream_link() noexcept {
    return __atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE) == g_running_sink_state;
}

bool idle_dma() noexcept {
    return g_dma.rd32(kDmaCb) == 0 && (g_dma.rd32(kDmaCs) & (kDmaActive | kDmaOutstanding | kDmaError)) == 0;
}

bool wait_bits(const MmioRegion &reg, uint32_t offset, uint32_t mask, uint32_t expected, unsigned tries,
               unsigned delay_us) noexcept {
    for (unsigned i = 0; i < tries; ++i) {
        if ((reg.rd32(offset) & mask) == expected) return true;
        if (delay_us >= 1000)
            kpi_IOSleep(delay_us / 1000);
        else
            kpi_IODelay(delay_us);
    }
    return false;
}

const char *read_fdt_hdmi_audio_route(uint32_t port, uint32_t &dma_request) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree("/chosen");
    if (!chosen) return nullptr;
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) return nullptr;

    uint64_t pa = 0, size = 0;
    bool prop_ok = false;
    if (kpi_OSMetaClassBase_metaCast(prop, "OSData")) {
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(prop));
        if (bytes && kpi_OSData_getLength(prop) == 16u) {
            mem_copy(&pa, bytes, sizeof(pa));
            mem_copy(&size, bytes + 8, sizeof(size));
            prop_ok = true;
        }
    }
    kpi_OSObject_release(prop);
    if (!prop_ok || !firmware::range_valid(pa, size)) return nullptr;

    const uint64_t page_base = pa & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uint64_t offset = pa - page_base;
    const uint64_t map_len =
        (offset + size + kHostPageSize - 1u) & ~(static_cast<uint64_t>(kHostPageSize) - 1u);
    const uintptr_t va = kpi_ml_io_map(page_base, map_len);
    if (!va) return nullptr;

    const uint32_t words = static_cast<uint32_t>((size + 3u) / 4u);
    const size_t copy_bytes = static_cast<size_t>(words) * 4u;
    auto *copy = static_cast<uint8_t *>(kpi_IOMallocData(copy_bytes));
    if (!copy) return nullptr;

    const auto *src = reinterpret_cast<const volatile uint32_t *>(va + offset);
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t w = src[i];
        mem_copy(copy + 4u * i, &w, 4u);
    }
    platform::dsb_ld();

    const HdmiAudioRoute route =
        discover_hdmi_audio_route(firmware::Tree(copy, static_cast<uint32_t>(size)), port);
    kpi_IOFreeData(copy, copy_bytes);
    if (!route.valid) return nullptr;
    dma_request = route.dma_request;
    return route.compatible;
}

void enable_audio_clock() noexcept {
    const uint32_t gate = g_clock.rd32(kDvpGateReg);
    const uint32_t mask = kPorts[g_sink_port].clock_gate;
    g_ungated = (gate & mask) != 0; // Active low
    if (g_ungated) g_clock.wr32(kDvpGateReg, gate & ~mask);
}

void restore_audio_clock() noexcept {
    if (g_ungated && same_stream_link() && link_ok()) {
        g_clock.wr32(kDvpGateReg, g_clock.rd32(kDvpGateReg) | kPorts[g_sink_port].clock_gate);
    }
    g_ungated = false;
}

void set_audio_slot_enabled(bool enabled) noexcept {
    const uint32_t config = g_hdmi.rd32(kPacketConfig);
    g_hdmi.wr32(kPacketConfig, enabled ? config | kAudioSlotMask : config & ~kAudioSlotMask);
}

bool park_audio_slot() noexcept {
    set_audio_slot_enabled(false);
    return wait_bits(g_hdmi, kPacketStatus, kAudioSlotMask, 0, 100, 1000);
}

void write_audio_info_frame(const AudioInfoFrame &info) noexcept {
    for (unsigned i = 0; i < sizeof(info.words) / sizeof(info.words[0]); ++i) {
        g_packet.wr32(kAudioSlotOffset + i * sizeof(uint32_t), info.words[i]);
    }
}

bool take_audio_slot() noexcept {
    // Firmware can leave a boot Audio InfoFrame armed while the MAI and DMA are idle.
    const uint32_t config = g_hdmi.rd32(kPacketConfig);
    if ((config & kPacketEnable) == 0) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u packet RAM disabled during audio takeover\n", g_sink_port);
        return false;
    }
    g_previous_audio_info_enabled = (config & kAudioSlotMask) != 0;
    const bool parked = park_audio_slot();
    if (!link_ok() || !link_clock_unchanged()) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u link or clock changed during audio takeover\n",
             g_sink_port);
        return false;
    }
    if (!parked) {
        if (g_previous_audio_info_enabled) set_audio_slot_enabled(true);
        klog("[RAVYN-AUDIO] start rejected: audio InfoFrame slot did not go idle, status=0x%08x\n",
             g_hdmi.rd32(kPacketStatus));
        return false;
    }
    for (unsigned i = 0; i < sizeof(g_previous_audio_info.words) / sizeof(uint32_t); ++i) {
        g_previous_audio_info.words[i] = g_packet.rd32(kAudioSlotOffset + i * sizeof(uint32_t));
    }
    klog("[RAVYN-AUDIO] HDMI%u audio InfoFrame slot acquired, firmware enabled=%u\n", g_sink_port,
         g_previous_audio_info_enabled ? 1u : 0u);
    return true;
}

void restore_audio_info_frame() noexcept {
    if (!link_clock_unchanged()) return;
    if (!park_audio_slot()) {
        klog("[RAVYN-AUDIO] firmware audio InfoFrame restore timed out, status=0x%08x\n",
             g_hdmi.rd32(kPacketStatus));
        return;
    }
    if (!link_ok() || !link_clock_unchanged()) return;
    write_audio_info_frame(g_previous_audio_info);
    if (g_previous_audio_info_enabled) set_audio_slot_enabled(true);
    klog("[RAVYN-AUDIO] HDMI%u firmware audio InfoFrame restored, enabled=%u\n", g_sink_port,
         g_previous_audio_info_enabled ? 1u : 0u);
}

bool enable_audio_info_frame() noexcept {
    if (!wait_bits(g_hdmi, kPacketStatus, kAudioSlotMask, 0, 100, 1000)) {
        klog("[RAVYN-AUDIO] start rejected: audio InfoFrame slot did not go idle, status=0x%08x\n",
             g_hdmi.rd32(kPacketStatus));
        return false;
    }
    write_audio_info_frame(stereo_info_frame());
    set_audio_slot_enabled(true);
    if (!wait_bits(g_hdmi, kPacketStatus, kAudioSlotMask, kAudioSlotMask, 100, 1000)) {
        klog("[RAVYN-AUDIO] start rejected: audio InfoFrame did not start, config=0x%08x status=0x%08x\n",
             g_hdmi.rd32(kPacketConfig), g_hdmi.rd32(kPacketStatus));
        return false;
    }
    return true;
}

uint32_t mai_thresholds() noexcept {
    if (g_hvs_version == 0x54) return (0x10u << 23) | (0x10u << 15) | (0x1cu << 7) | 0x1cu;
    return (0x10u << 24) | (0x10u << 16) | (0x1cu << 8) | 0x1cu;
}

void configure_mai(const PcmRate &rate, uint32_t cts) noexcept {
    g_mai.wr32(kMaiSmp, rate.mai_divider);
    g_mai.wr32(kMaiCtl, kMaiReset | kMaiFlush | kMaiErrors);
    g_mai.wr32(kMaiCtl, (kChannels << 4) | (1u << 12) | (1u << 13) | kMaiEnable);
    g_mai.wr32(kMaiFmt, (2u << 16) | (static_cast<uint32_t>(rate.mai_code) << 8));
    g_mai.wr32(kMaiThr, mai_thresholds());
    g_hdmi.wr32(kMaiConfig, (1u << 27) | (1u << 26) | 3u); // Reverse bit and format, stereo mask
    g_hdmi.wr32(kChannelMap, 0x10);                        // Left and right in lanes 0 and 1
    g_hdmi.wr32(kAudioPacket, (1u << 29) | (1u << 24) | (8u << 10) | 3u);
    g_hdmi.wr32(kCrp, (1u << 24) | rate.n);
    g_hdmi.wr32(kCts0, cts);
    g_hdmi.wr32(kCts1, cts);
}

} // namespace

bool enabled() noexcept {
    int pi = 0, audio = 0;
    return kpi_PE_parse_boot_argn("ravyn_pi5", &pi, sizeof(pi)) && pi == 1 &&
           kpi_PE_parse_boot_argn("malum_hdmi_audio", &audio, sizeof(audio)) && audio == 1;
}

void capture_boot_sink(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version,
                       const char *monitor) noexcept {
    if (!enabled() || port >= sizeof(kPorts) / sizeof(kPorts[0]) || !edid || length > sizeof(g_boot_edid))
        return;
    const uint8_t rates = edid_lpcm_rates(edid, length);
    if ((hvs_version != 0x53 && hvs_version != 0x54) || rates == 0) {
        klog("[RAVYN-AUDIO] HDMI%u EDID/capability or HVS revision (0x%02x) unsupported\n", port,
             hvs_version);
        return;
    }
    g_sink_port = port;
    g_hvs_version = hvs_version;
    g_sink_rates = rates;
    mem_copy(g_boot_edid, edid, length);
    g_boot_edid_length = length;
    mem_zero(g_sink_name, sizeof(g_sink_name));
    if (monitor) {
        for (size_t i = 0; i + 1 < sizeof(g_sink_name) && monitor[i]; ++i)
            g_sink_name[i] = monitor[i];
    }
    __atomic_store_n(&g_sink_state, kSinkReady, __ATOMIC_RELEASE);
}

const char *sink_name() noexcept {
    return g_sink_name[0] ? g_sink_name : "HDMI";
}
const char *controller_compatible() noexcept {
    return g_controller_compatible;
}
uint8_t sink_rates() noexcept {
    return g_sink_rates;
}

void invalidate_link() noexcept {
    const uint32_t previous = __atomic_fetch_or(&g_sink_state, kSinkInvalidated, __ATOMIC_RELEASE);
    if (sink_ready(previous))
        klog("[RAVYN-AUDIO] display hot-plug invalidated the HDMI%u link\n", g_sink_port);
}

void reconnect_sink(uint32_t port, const uint8_t *edid, size_t length) noexcept {
    uint32_t previous = __atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE);
    if ((previous & kSinkReady) == 0) return; // No audio sink was captured at boot.
    bool same_edid = port == g_sink_port && edid != nullptr && length == g_boot_edid_length;
    for (size_t i = 0; same_edid && i < length; ++i)
        same_edid = edid[i] == g_boot_edid[i];
    if (!same_edid) {
        invalidate_link();
        return;
    }
    if (sink_ready(previous)) return;
    const uint32_t generation = (previous & ~kSinkFlags) + kSinkGenerationStep;
    if (__atomic_compare_exchange_n(&g_sink_state, &previous, generation | kSinkReady, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        klog("[RAVYN-AUDIO] HDMI%u reconnected with the same EDID\n", g_sink_port);
    }
}

/* Sink presence comes from the display hot-plug thread (EDID over DDC), which calls
 * invalidate_link()/reconnect_sink(). The HDMI core HPD bit (kHotplug) reads 0 under native KMS
 * with a monitor attached, so it is logged but not required; the scheduler's HDMI-active bit is. */
bool link_ok() noexcept {
    return sink_ready(__atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE)) && (g_hdmi.rd32(kScheduler) & 2) != 0;
}

bool link_clock_unchanged() noexcept {
    return same_stream_link() && g_rm.rd32(kRmOffset) == g_running_rm && g_phy.rd32(kPhyVco) == g_running_vco;
}

bool prepare() noexcept {
    if (!sink_ready(__atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE))) {
        klog("[RAVYN-AUDIO] no HDMI sink captured at boot\n");
        return false;
    }
    uint32_t dma_request = 0;
    g_controller_compatible = read_fdt_hdmi_audio_route(g_sink_port, dma_request);
    if (!g_controller_compatible) {
        klog("[RAVYN-AUDIO] HDMI%u DMA40 route unavailable in firmware device tree\n", g_sink_port);
        return false;
    }
    const PortRegisters &port = kPorts[g_sink_port];
    const char *why = nullptr;
    if (!g_hdmi.map(port.hdmi, 0x200) || !g_mai.map(kHdAudio + port.mai_offset, kMaiSmp + sizeof(uint32_t)) ||
        !g_packet.map(port.packets, (kAudioSlot + 1) * kPacketStride) || !g_clock.map(kDvpClock, 0x0c) ||
        !g_dma.map(kDma10, 0x100) || !g_phy.map(port.phy, kPhyWordSel + sizeof(uint32_t)) ||
        !g_rm.map(port.rate_manager, kRmFormat + sizeof(uint32_t)))
        why = "MMIO map";
    else if (!link_ok())
        why = "link (sink state, hot-plug or scheduler)";
    else if (!idle_dma())
        why = "DMA10 busy";
    else if ((g_hdmi.rd32(kPacketConfig) & kPacketEnable) == 0)
        why = "packet RAM disabled";
    else if (!g_buffer.alloc(kDmaBytes + sizeof(DmaControlBlock), kHostPageSize))
        why = "DMA buffer alloc";
    if (why) {
        klog("[RAVYN-AUDIO] HDMI%u prepare failed: %s (sink=0x%x hotplug=0x%x scheduler=0x%x packet=0x%x)\n",
             g_sink_port, why, __atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE),
             g_hdmi.valid() ? g_hdmi.rd32(kHotplug) : 0xdeadu,
             g_hdmi.valid() ? g_hdmi.rd32(kScheduler) : 0xdeadu,
             g_hdmi.valid() ? g_hdmi.rd32(kPacketConfig) : 0xdeadu);
        return false;
    }
    DmaControlBlock block{};
    const uint64_t fifo = kHdAudio + port.mai_offset + kMaiData;
    const uint32_t dreq = dma_request & 31u;
    if (!dma_block(g_buffer.phys, g_buffer.phys + kDmaBytes, fifo, dreq, block)) {
        g_buffer.release();
        return false;
    }
    g_dma_config = kDmaProtection | (dma_request & kDmaRequestCsFlags);
    klog("[RAVYN-AUDIO] HDMI%u %s: DMA10 DREQ=%u FIFO=0x%llx\n", g_sink_port, g_controller_compatible, dreq,
         static_cast<unsigned long long>(fifo));
    mem_copy(reinterpret_cast<void *>(g_buffer.uncached_va + kDmaBytes), &block, sizeof(block));
    for (uint32_t i = 0; i < kRingFrames; ++i)
        write_frame(i, 0, 0);
    write_barrier();
    return true;
}

bool start(uint32_t rate_hz) noexcept {
    const uint32_t sink_state = __atomic_load_n(&g_sink_state, __ATOMIC_ACQUIRE);
    if (g_owned || g_dma_stuck || !g_buffer.valid()) {
        klog("[RAVYN-AUDIO] start rejected: owned=%u dma_stuck=%u ring=%u\n", g_owned ? 1u : 0u,
             g_dma_stuck ? 1u : 0u, g_buffer.valid() ? 1u : 0u);
        return false;
    }
    if (!sink_ready(sink_state)) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u sink state=0x%x\n", g_sink_port, sink_state);
        return false;
    }
    const uint32_t hpd = g_hdmi.rd32(kHotplug);
    const uint32_t sched = g_hdmi.rd32(kScheduler);
    if ((sched & 2u) == 0) {
        klog("[RAVYN-AUDIO] start rejected: inactive HDMI%u link, HPD=0x%08x SCHED=0x%08x\n", g_sink_port,
             hpd, sched);
        return false;
    }

    // Sample the active transmitter before the packet and DMA ownership checks.
    const uint32_t config = g_hdmi.rd32(kPacketConfig);
    const uint32_t packet_status = g_hdmi.rd32(kPacketStatus);
    const uint32_t rm_ctl = g_rm.rd32(kRmControl);
    const uint32_t rm = g_rm.rd32(kRmOffset);
    const uint32_t rm_format = g_rm.rd32(kRmFormat);
    const uint32_t ref = g_phy.rd32(kPhyRef);
    const uint32_t post = g_phy.rd32(kPhyPost);
    const uint32_t vco = g_phy.rd32(kPhyVco);
    const uint32_t pll_cfg = g_phy.rd32(kPhyPllCfg);
    const uint32_t word_sel = g_phy.rd32(kPhyWordSel);
    const uint32_t tmds = tmds_clock(rm, vco, ref, post);
    klog("[RAVYN-AUDIO] start PCM=%u EDID-rates=0x%02x HPD=0x%08x SCHED=0x%08x PACKET_CFG=0x%08x "
         "PACKET_STATUS=0x%08x\n",
         rate_hz, g_sink_rates, hpd, sched, config, packet_status);
    klog("[RAVYN-AUDIO] VC6 PLL REF=0x%08x POST=0x%08x VCO=0x%08x CFG=0x%08x WORD_SEL=0x%08x\n", ref, post,
         vco, pll_cfg, word_sel);
    klog("[RAVYN-AUDIO] VC6 RM CONTROL=0x%08x OFFSET=0x%08x FORMAT=0x%08x TMDS=%u Hz\n", rm_ctl, rm,
         rm_format, tmds);

    if (!idle_dma()) {
        klog("[RAVYN-AUDIO] start rejected: DMA10 busy or faulted, CS=0x%08x CB=0x%08x DEBUG=0x%08x\n",
             g_dma.rd32(kDmaCs), g_dma.rd32(kDmaCb), g_dma.rd32(kDmaDebug));
        return false;
    }
    if ((config & kPacketEnable) == 0) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u packet RAM disabled\n", g_sink_port);
        return false;
    }
    const PcmRate *rate = supported_rate(g_sink_rates, rate_hz);
    if (!rate) {
        klog("[RAVYN-AUDIO] start rejected: PCM rate %u Hz unavailable\n", rate_hz);
        return false;
    }
    if (!tmds) {
        klog("[RAVYN-AUDIO] start rejected: unsupported HDMI%u PHY register values\n", g_sink_port);
        return false;
    }
    g_running_sink_state = sink_state;
    g_running_rm = rm;
    g_running_vco = vco;
    if (!link_ok() || !link_clock_unchanged()) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u link or clock changed during probe\n", g_sink_port);
        return false;
    }
    enable_audio_clock();
    const uint32_t mai = g_mai.rd32(kMaiCtl);
    if ((mai & kMaiEnable) != 0) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u MAI already enabled, CTL=0x%08x\n", g_sink_port, mai);
        restore_audio_clock();
        return false;
    }
    if (!take_audio_slot()) {
        restore_audio_clock();
        return false;
    }
    g_owned = true;
    __atomic_store_n(&g_iec_rate, rate->iec_code, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < kRingFrames; ++i)
        write_frame(i, 0, 0);
    write_barrier();
    if (!link_ok() || !link_clock_unchanged()) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u link or clock changed before MAI setup\n", g_sink_port);
        (void)stop();
        return false;
    }
    configure_mai(*rate, audio_cts(tmds, *rate));
    if (!enable_audio_info_frame()) {
        (void)stop();
        return false;
    }
    if (!link_ok() || !link_clock_unchanged()) {
        klog("[RAVYN-AUDIO] start rejected: HDMI%u link or clock changed before DMA\n", g_sink_port);
        (void)stop();
        return false;
    }
    g_dma.wr32(kDmaCb, static_cast<uint32_t>((g_buffer.phys + kDmaBytes) >> 5));
    g_dma.wr32(kDmaCs, g_dma_config | kDmaActive);
    if (!wait_bits(g_dma, kDmaCs, kDmaError | kDmaActive, kDmaActive, 100, 10)) {
        klog("[RAVYN-AUDIO] start rejected: DMA10 did not start, CS=0x%08x CB=0x%08x DEBUG=0x%08x\n",
             g_dma.rd32(kDmaCs), g_dma.rd32(kDmaCb), g_dma.rd32(kDmaDebug));
        (void)stop();
        return false;
    }
    klog("[RAVYN-AUDIO] HDMI%u DMA channel 10 started, PCM=%u Hz TMDS=%u Hz\n", g_sink_port, rate_hz, tmds);
    return true;
}

bool stop() noexcept {
    if (!g_owned) return !g_dma_stuck;
    if (g_dma.rd32(kDmaCb) != 0 || !idle_dma()) {
        g_dma.wr32(kDmaCs, g_dma_config);
        (void)wait_bits(g_dma, kDmaCs, kDmaOutstanding, 0, 100, 10);
        g_dma.wr32(kDmaCs, kDmaProtection);
        g_dma.wr32(kDmaDebug, g_dma.rd32(kDmaDebug) | kDmaReset);
        const bool cb_cleared = wait_bits(g_dma, kDmaCb, ~0u, 0, 100, 10);
        g_dma_stuck = !cb_cleared || !idle_dma();
    }
    if (same_stream_link() && link_ok()) {
        set_audio_slot_enabled(false);
        g_mai.wr32(kMaiCtl, kMaiReset | kMaiFlush | kMaiErrors);
        g_hdmi.wr32(kCrp, 1u << 25); // Disable audio clock regeneration packets
        restore_audio_info_frame();
    }
    restore_audio_clock();
    g_owned = false;
    if (g_dma_stuck) klog("[RAVYN-AUDIO] DMA stop failed, keeping ring pinned\n");
    return !g_dma_stuck;
}

bool dma_frame(uint32_t &frame) noexcept {
    if ((g_dma.rd32(kDmaCs) & (kDmaActive | kDmaError)) != kDmaActive) return false;
    const uint64_t pos = g_dma.rd32(kDmaSrc) | (static_cast<uint64_t>(g_dma.rd32(kDmaSrcInfo) & 0xff) << 32);
    if (pos < g_buffer.phys || pos > g_buffer.phys + kDmaBytes) return false;
    // An end-of-descriptor read before reload still belongs to the old loop.
    const uint64_t index = (pos - g_buffer.phys) / (kChannels * sizeof(uint32_t));
    frame = index == kRingFrames ? kRingFrames - 1 : static_cast<uint32_t>(index);
    return true;
}

void log_transport_state(bool hdmi_active) noexcept {
    const uint32_t cs = g_dma.rd32(kDmaCs);
    const uint32_t cb = g_dma.rd32(kDmaCb);
    const uint32_t debug = g_dma.rd32(kDmaDebug);
    const uint32_t ti = g_dma.rd32(kDmaTi);
    const uint32_t src = g_dma.rd32(kDmaSrc);
    const uint32_t srci = g_dma.rd32(kDmaSrcInfo);
    const uint32_t length = g_dma.rd32(kDmaLen);
    const uint32_t next = g_dma.rd32(kDmaNext);
    const bool read_mai = hdmi_active && link_ok();
    const uint32_t ctl = read_mai ? g_mai.rd32(kMaiCtl) : 0;
    const uint32_t threshold = read_mai ? g_mai.rd32(kMaiThr) : 0;
    const uint32_t format = read_mai ? g_mai.rd32(kMaiFmt) : 0;
    const uint32_t divider = read_mai ? g_mai.rd32(kMaiSmp) : 0;
    const uint32_t packets = read_mai ? g_hdmi.rd32(kPacketStatus) : 0;
    klog("[RAVYN-AUDIO] DMA10 fault CS=%08x CB=%08x DEBUG=%08x TI=%08x SRC=%08x SRCI=%08x LEN=%08x "
         "NEXT=%08x\n",
         cs, cb, debug, ti, src, srci, length, next);
    if (!read_mai) return;
    klog("[RAVYN-AUDIO] HDMI%u fault MAI_CTL=%08x THR=%08x FMT=%08x SMP=%08x PACKET_STATUS=%08x\n",
         g_sink_port, ctl, threshold, format, divider, packets);
}

void write_frame(uint32_t frame, int16_t left, int16_t right) noexcept {
    auto *ring = reinterpret_cast<volatile uint32_t *>(g_buffer.uncached_va);
    const uint8_t iec_rate = __atomic_load_n(&g_iec_rate, __ATOMIC_RELAXED);
    ring[frame * kChannels] = subframe(left, frame, 0, iec_rate);
    ring[frame * kChannels + 1] = subframe(right, frame, 1, iec_rate);
}

void write_barrier() noexcept {
    platform::dsb_sy();
}

} // namespace ravyn::hdmi_audio
