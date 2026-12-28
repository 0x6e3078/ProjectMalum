// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* BCM2712 HDMI audio hardware side: DVP clock gate, MAI, ACR, InfoFrame packet RAM, DMA40
 * channel, IEC 60958 sample ring, sink/link state machine, and the five public interface
 * functions (spec sections 3-12, 14, 15). Pure computations live in hdmi_audio_calc.hpp. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_bcm2712.hpp"
#include "hdmi_audio_calc.hpp"
#include "hdmi_audio_internal.hpp"
#include "firmware_fdt.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::hdmi_audio {

namespace {

/* ------------------------------------------------------------------ */
/* Driver state. The sinks are static, they are filled before anything   */
/* can be allocated; the rest is allocated by hw_prepare(), because the  */
/* kext's writable data segment is nearly full.                         */
/* ------------------------------------------------------------------ */

/* One per HDMI connector. Written under the sink writer lock while the state word is not ready (spec
 * 12.3); readers take the state word before and after using the rest. */
struct sink_slot {
    uint32_t state;     /* atomic sink state word (spec 12.3) */
    uint32_t rate_mask; /* over all formats we can send */
    calc::lpcm_caps caps;
    uint32_t edid_len;  /* identity of the monitor: EDID length and hash */
    uint64_t edid_hash; /* (the kext's writable data is nearly full, so no copy) */
    char monitor[kMonitorNameMax];
};

sink_slot g_sinks[2] = {};
uint32_t g_preferred_port = calc::kNoPort; /* first sink that takes audio */
uint32_t g_hvs_version = 0x53u;
uint32_t g_sink_writer = 0u; /* atomic: held by capture_boot_sink / sink_ready */

/* Publication of the IOAudioDevice: by register_device(), or by the first audio sink after it. */
uint32_t g_hw_claimed = 0u; /* atomic: hw_prepare() succeeded */
uint32_t g_published = 0u;  /* atomic: one engine_register_device() call per boot */

struct mmio_blocks {
    MmioRegion dvp; /* spec 4.1: DVP clock & reset */
    MmioRegion hd;  /* spec 4.1: HD / MAI shared block */
    MmioRegion dma; /* spec 5.7: DMA40 controller */
};

struct port_blocks {
    MmioRegion hdmi;   /* spec 4.1: HDMI core */
    MmioRegion phy;    /* spec 5.5: HDMI TX PHY */
    MmioRegion rm;     /* spec 5.6: rate manager */
    MmioRegion packet; /* spec 5.4: packet RAM */
};

struct hw_state {
    mmio_blocks mmio = {};
    port_blocks ports[2] = {};
    platform::UncachedDmaRegion ring = {};
    bool prepared = false;
    bool dma_stuck = false;
    bool quiesced = false; /* halt/restart in progress (atomic) */
    bool owned = false;    /* MAI + DMA ownership while a stream runs */
    uint32_t port = 0;     /* connector of the running (or last) stream */
    bool route_ok[2] = {};
    calc::dma_route route[2] = {};
    uint64_t ring_phys = 0;
    uint64_t cb_phys = 0; /* cyclic block; the one-shot resume block follows it */
    uint32_t max_channels = 0;
    calc::pcm_format format = {};
    /* Stream-start snapshots (spec 11.3, 12.3): live values are compared against these on
     * every start checkpoint and watchdog tick. */
    uint32_t snap_state = 0;
    uint32_t snap_rm_offset = 0;
    uint32_t snap_vcodiv = 0;
    bool snap_dvp_ungated = false; /* the driver itself opened the DVP audio clock gate */
    bool snap_infoframe_taken = false;
    bool snap_infoframe_was_enabled = false;
    bool mai_touched = false;   /* MAI programmed by the current stream */
    bool mai_abandoned[2] = {}; /* left running when its link went away: ours to reset */
    uint32_t saved_infoframe_words[kPacketSlotWords] = {};
    uint64_t forward_by = 0; /* Mach time at which the current start stops waiting for the packet slot */
    uint64_t undo_by = 0;    /* the same for undoing a start or a stream */
    hw_stream_info info = {};
};

hw_state *g_hw = nullptr;

port_blocks &regs() noexcept {
    return g_hw->ports[g_hw->port];
}

/* Spec 5.3/9.1: DMA40 channel 10 register access via the controller mapping. */
uint32_t dma_rd(uint32_t off) noexcept {
    return g_hw->mmio.dma.rd32(kDmaChannel10Offset + off);
}
void dma_wr(uint32_t off, uint32_t val) noexcept {
    g_hw->mmio.dma.wr32(kDmaChannel10Offset + off, val);
}

/* Spec 4.1/5.2: every HDMI_MAI_* access goes through the active port's MAI window.
 * calc::mai_reg_addr returns the full physical address (block base + window offset + the
 * register's 5.2 offset); the hd MmioRegion is mapped at the block base, so the region
 * offset is the address minus the block base. */
uint32_t mai_rd(uint32_t reg) noexcept {
    return g_hw->mmio.hd.rd32(static_cast<uint32_t>(calc::mai_reg_addr(g_hw->port, reg) - kHdMaiBase));
}
void mai_wr(uint32_t reg, uint32_t val) noexcept {
    g_hw->mmio.hd.wr32(static_cast<uint32_t>(calc::mai_reg_addr(g_hw->port, reg) - kHdMaiBase), val);
}

/* Spec 9.2: a DMA40 channel is idle iff CB == 0 and (CS & (ACTIVE|TRANSACTIONS|ERR)) == 0. */
bool dma_idle() noexcept {
    const uint32_t cb = dma_rd(kDmaCb);
    const uint32_t cs = dma_rd(kDmaCs);
    return cb == 0u && (cs & (kDmaCsActive | kDmaCsTransactions | kDmaCsErr)) == 0u;
}

uint32_t sink_word(uint32_t p) noexcept {
    return __atomic_load_n(&g_sinks[p].state, __ATOMIC_ACQUIRE);
}

/* Spec 12.2 condition 2: the HDMI data-island scheduler is actively running. */
bool hdmi_active() noexcept {
    return regs().hdmi.valid() && (regs().hdmi.rd32(kHdmiSchedulerControl) & kHdmiSchedulerHdmiActive) != 0u;
}

/* Spec 11.3 / 12.3: same sink generation and, only while that holds, unchanged clock registers. The state
 * word goes first: once the display driver has invalidated the link it may be reprogramming the port. */
bool link_and_clock_unchanged() noexcept {
    return sink_word(g_hw->port) == g_hw->snap_state && calc::sink_word_ready(g_hw->snap_state) &&
           regs().rm.rd32(kRmOffset) == g_hw->snap_rm_offset &&
           regs().phy.rd32(kPhyVcoClkDiv) == g_hw->snap_vcodiv;
}

/* Ask for packet slot 4 to be transmitted or not. */
void slot_transmit(bool on) noexcept {
    const uint32_t cfg = regs().hdmi.rd32(kHdmiRamPacketConfig);
    regs().hdmi.wr32(kHdmiRamPacketConfig, on ? cfg | kAudioInfoFrameSlotBit : cfg & ~kAudioInfoFrameSlotBit);
}

/* Spec 8.3: wait until the hardware does what slot_transmit() asked for. Ends at the deadline, and at once
 * when the display driver takes the link away: its registers are off limits from then on. */
bool wait_slot(bool on, uint64_t deadline) noexcept {
    while (sink_word(g_hw->port) == g_hw->snap_state) {
        const bool sending = (regs().hdmi.rd32(kHdmiRamPacketStatus) & kAudioInfoFrameSlotBit) != 0u;
        if (sending == on) return true;
        if (kpi_mach_absolute_time() >= deadline) break;
        kpi_IOSleep(1u);
    }
    return false;
}

volatile uint32_t *slot_words() noexcept {
    return reinterpret_cast<volatile uint32_t *>(regs().packet.raw() +
                                                 kAudioInfoFrameSlot * kPacketSlotStride);
}

/* Spec 6.5 step 5 / 6.1: re-gate the DVP audio clock when the driver itself opened it. */
void restore_dvp_gate() noexcept {
    if (!g_hw->snap_dvp_ungated) return;
    g_hw->snap_dvp_ungated = false;
    const uint32_t bit = (g_hw->port == 1u) ? kDvpGateHdmi1Bit : kDvpGateHdmi0Bit;
    g_hw->mmio.dvp.wr32(kDvpMiscConfigOffset, g_hw->mmio.dvp.rd32(kDvpMiscConfigOffset) | (1u << bit));
}

/* The connector to play on, given both state words, or calc::kNoPort. */
uint32_t choose_port(const uint32_t (&word)[2]) noexcept {
    return calc::pick_port(__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE),
                           g_hw->route_ok[0] ? word[0] : 0u, g_hw->route_ok[1] ? word[1] : 0u);
}

uint32_t mai_ctl_run() noexcept {
    return kMaiCtlRun | static_cast<uint32_t>(g_hw->format.channels) << kMaiCtlChnumShift;
}

/* Spec 6.5 step 2: MAI back to reset with ENABLE clear, FIFO flushed, sticky flags cleared. */
void mai_reset_and_flush() noexcept {
    mai_wr(kMaiCtl, kMaiCtlReset | kMaiCtlFlush | kMaiCtlDlate | kMaiCtlErrorf | kMaiCtlErrore);
    mai_wr(kMaiCtl, 0u);
}

/* Spec 9.4: stop DMA40 channel 10. Hard ordering: pause (clear ACTIVE) before draining TRANSACTIONS;
 * drain (or bounded expiry) before DEBUG.RESET. PROT reads back as 0 and END/INT are write-one-to-clear,
 * so the pause writes the known configuration instead of the value read. Busy-waits only. Returns false
 * when the channel stays busy. */
bool dma_halt() noexcept {
    dma_wr(kDmaCs, kDmaCsProt | g_hw->route[g_hw->port].cs_flags);
    for (uint32_t i = 0; i < calc::kDmaDrainPolls; ++i) {
        if ((dma_rd(kDmaCs) & kDmaCsTransactions) == 0u) break;
        kpi_IODelay(calc::kDmaPollUs);
    }
    dma_wr(kDmaDebug, kDmaDebugReset); /* clear the internal DMA state machine, zero CB */
    for (uint32_t i = 0; i < calc::kDmaIdlePolls; ++i) {
        if (dma_idle()) return true;
        kpi_IODelay(calc::kDmaPollUs);
    }
    /* Spec 9.4 stuck-channel invariant: refuse future starts, never free the ring. */
    g_hw->dma_stuck = true;
    klog("[MALUM-AUDIO] DMA40 channel 10 stuck on stop (CS=0x%08x CB=0x%08x DEBUG=0x%08x); "
         "sample ring stays pinned for the rest of the boot\n",
         dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
    return false;
}

/* Undo what a start (complete or not) did to the port, after the DMA stopped (spec 6.5): stop sending the
 * InfoFrame, reset the MAI, stop ACR, and only then hand the packet slot and the clock gate back. Only the
 * link the stream was started on may be touched. Once it is gone the display driver owns the port and
 * reprograms it; the rest is skipped, and the MAI is marked so that the next start on this port resets it. */
void release_port() noexcept {
    bool live = link_and_clock_unchanged() && hdmi_active();
    bool parked = false;
    if (live && g_hw->snap_infoframe_taken) {
        slot_transmit(false);
        parked = wait_slot(false, g_hw->undo_by);
        live = link_and_clock_unchanged();
    }
    if (live && g_hw->mai_touched) {
        mai_reset_and_flush();
        regs().hdmi.wr32(kHdmiCrpCfg, kHdmiCrpDisable);
        live = link_and_clock_unchanged();
    }
    if (live && g_hw->snap_infoframe_taken) {
        if (parked) {
            volatile uint32_t *slot = slot_words();
            for (uint32_t w = 0; w < kPacketSlotWords; ++w)
                slot[w] = g_hw->saved_infoframe_words[w];
            if (g_hw->snap_infoframe_was_enabled) slot_transmit(true);
            klog("[MALUM-AUDIO] port %u: boot InfoFrame put back\n", g_hw->port);
        } else {
            klog("[MALUM-AUDIO] port %u: packet slot still busy, boot InfoFrame not put back (cfg %x, stat "
                 "%x)\n",
                 g_hw->port, regs().hdmi.rd32(kHdmiRamPacketConfig), regs().hdmi.rd32(kHdmiRamPacketStatus));
        }
    }
    if (live)
        restore_dvp_gate();
    else if (g_hw->mai_touched)
        g_hw->mai_abandoned[g_hw->port] = true;
    g_hw->snap_infoframe_taken = false;
    g_hw->snap_dvp_ungated = false;
    g_hw->mai_touched = false;
}

/* The way out of a start that has begun to change the port. */
int32_t undo_start() noexcept {
    release_port();
    return kOfflineReturn;
}

void sink_writer_enter() noexcept {
    while (__atomic_exchange_n(&g_sink_writer, 1u, __ATOMIC_ACQUIRE) != 0u)
        kpi_IOSleep(1u);
}

void sink_writer_exit() noexcept {
    __atomic_store_n(&g_sink_writer, 0u, __ATOMIC_RELEASE);
}

/* Record the sink on a port and mark it ready with a new generation, or not ready when it takes no audio.
 * Returns true when the port can play now. */
bool adopt_sink(uint32_t p, const uint8_t *edid, size_t length, uint32_t hvs_version,
                const char *monitor) noexcept {
    if (p >= 2u || !edid) return false;
    if (hvs_version != 0x53u && hvs_version != 0x54u) {
        klog("[MALUM-AUDIO] sink rejected: unsupported HVS revision 0x%x on port %u\n", hvs_version, p);
        return false;
    }
    sink_slot &sink = g_sinks[p];
    sink_writer_enter();
    g_hvs_version = hvs_version;
    const uint32_t cur = sink_word(p);
    const uint64_t hash = calc::edid_hash(edid, length);
    const bool same = length != 0u && length == sink.edid_len && hash == sink.edid_hash;
    if (same && (sink.rate_mask == 0u || calc::sink_word_ready(cur))) {
        sink_writer_exit(); /* nothing new: still silent, or still playing */
        return sink.rate_mask != 0u;
    }
    if (!same) {
        /* another monitor: take the port offline before its description changes */
        (void)__atomic_fetch_or(&sink.state, kSinkInvalidated, __ATOMIC_ACQ_REL);
        sink.caps = calc::parse_edid_lpcm(edid, length);
        uint32_t extra = 0u;
        if (kpi_PE_parse_boot_argn("malum_hdmi_audio_test_sad", &extra, static_cast<int>(sizeof(extra))) &&
            extra != 0u) {
            calc::add_test_descriptor(sink.caps, extra);
            klog("[MALUM-AUDIO] TEST: descriptor %06x added to what the monitor lists\n", extra);
        }
        sink.rate_mask = calc::usable_rates(sink.caps, hw_unproven());
        sink.edid_len = static_cast<uint32_t>(length);
        sink.edid_hash = hash;
        if (monitor && monitor[0] != '\0') {
            size_t i = 0;
            for (; i + 1u < kMonitorNameMax && monitor[i] != '\0'; ++i)
                sink.monitor[i] = monitor[i];
            sink.monitor[i] = '\0';
        } else {
            (void)calc::edid_monitor_name(edid, length, sink.monitor, sizeof(sink.monitor));
        }
    }
    const uint32_t mask = sink.rate_mask;
    uint32_t next = cur;
    if (mask != 0u) {
        if (__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE) == calc::kNoPort)
            __atomic_store_n(&g_preferred_port, p, __ATOMIC_RELEASE);
        next = calc::sink_word_next_ready(cur);
        /* publish the description before the state word; also orders against g_hw_claimed */
        __atomic_store_n(&sink.state, next, __ATOMIC_SEQ_CST);
    }
    sink_writer_exit();
    if (mask != 0u)
        klog("[MALUM-AUDIO] sink on port %u: \"%s\" HVS 0x%x rate mask 0x%02x generation %u (%s EDID)\n", p,
             sink.monitor[0] ? sink.monitor : "HDMI", hvs_version, mask, next >> kSinkGenerationShift,
             same ? "same" : "new");
    else
        klog("[MALUM-AUDIO] sink on port %u takes no LPCM we can send (EDID %u bytes): no audio there\n", p,
             static_cast<uint32_t>(length));
    return mask != 0u;
}

/* Publish the IOAudioDevice once per boot, as soon as the hardware is claimed and a sink takes audio. */
bool publish_device_once() noexcept {
    if (__atomic_load_n(&g_hw_claimed, __ATOMIC_SEQ_CST) == 0u || !hw_link_ready()) return false;
    if (__atomic_exchange_n(&g_published, 1u, __ATOMIC_ACQ_REL) != 0u) return false;
    return engine_register_device(
        calc::fdt_hdmi_compatible(__atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE)));
}

/* IOAudioFamily loads and starts on a thread of its own: the caller is the display's hot-plug thread. */
void publish_thread(void *arg) noexcept {
    (void)arg;
    if (!publish_device_once()) klog("[MALUM-AUDIO] device not published for the connected sink\n");
    kpi_IOExitThread();
}

} // namespace

/* ------------------------------------------------------------------ */
/* Spec 3.1: enabled().                                                 */
/* ------------------------------------------------------------------ */

bool enabled() noexcept {
    int platform_gate = 0;
    /* The platform gate every driver in this kext checks. */
    kpi_PE_parse_boot_argn("malum_pi5", &platform_gate, static_cast<int>(sizeof(platform_gate)));
    int audio_gate = 0;
    kpi_PE_parse_boot_argn("malum_hdmi_audio", &audio_gate, static_cast<int>(sizeof(audio_gate)));
    return platform_gate == 1 && audio_gate == 1;
}

/* ------------------------------------------------------------------ */
/* Spec 3.2: capture_boot_sink().                                       */
/* ------------------------------------------------------------------ */

void capture_boot_sink(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version,
                       const char *monitor) noexcept {
    if (!enabled()) return;
    if (adopt_sink(port, edid, length, hvs_version, monitor))
        __atomic_store_n(&g_preferred_port, port, __ATOMIC_RELEASE);
    else
        klog("[MALUM-AUDIO] boot sink on port %u not used for audio\n", port);
}

/* ------------------------------------------------------------------ */
/* Spec 3.3: invalidate_link().                                         */
/* ------------------------------------------------------------------ */

void invalidate_link(uint32_t port) noexcept {
    if (port >= 2u) return;
    const uint32_t old = __atomic_fetch_or(&g_sinks[port].state, kSinkInvalidated, __ATOMIC_ACQ_REL);
    if (calc::sink_word_ready(old))
        klog("[MALUM-AUDIO] HDMI link on port %u invalidated (state word 0x%08x)\n", port, old);
}

/* ------------------------------------------------------------------ */
/* Spec 3.4: sink_ready() (reconnect).                                  */
/* ------------------------------------------------------------------ */

void sink_ready(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version) noexcept {
    if (!enabled() || !adopt_sink(port, edid, length, hvs_version, nullptr)) return;
    if (__atomic_load_n(&g_hw_claimed, __ATOMIC_SEQ_CST) == 0u ||
        __atomic_load_n(&g_published, __ATOMIC_ACQUIRE) != 0u)
        return;
    if (!kpi_IOCreateThread(publish_thread, nullptr))
        klog("[MALUM-AUDIO] no thread to publish the audio device\n");
}

namespace {

/* Spec 5.8 / 9.5: control block inputs for a port. The FDT dmas cell transfer attributes map into the
 * control block, never into CS: bit 24 -> SRCI SIZE_128, bit 25 -> DESTI SIZE_128, bit 27 clear -> TI
 * WAIT_RESP = 1, bit 30 -> BURST_LENGTH = 3 in both SRCI and DESTI. The destination is the port's
 * HDMI_MAI_DATA FIFO; its address includes the window (spec 5.2). */
calc::cb_geometry port_geometry(uint32_t p) noexcept {
    const calc::dma_route &route = g_hw->route[p];
    calc::cb_geometry geom = {};
    geom.ring_phys = g_hw->ring_phys;
    geom.ring_bytes = hw_ring_bytes();
    geom.cb_phys = g_hw->cb_phys;
    geom.fifo_phys = calc::mai_reg_addr(p, kMaiData);
    geom.dreq = calc::resolve_dreq(p, g_hvs_version, route.dreq);
    geom.wait_resp = !route.no_wait_resp;
    geom.wide_source = route.wide_source;
    geom.wide_dest = route.wide_dest;
    geom.burst = route.burst;
    return geom;
}

void write_cb(uint32_t index, const calc::cb_words &w) noexcept {
    auto *cb = reinterpret_cast<volatile uint32_t *>(g_hw->ring.uncached_va +
                                                     (g_hw->cb_phys - g_hw->ring_phys) + index * kCbSize);
    cb[0] = w.ti;
    cb[1] = w.src;
    cb[2] = w.srci;
    cb[3] = w.dest;
    cb[4] = w.desti;
    cb[5] = w.len;
    cb[6] = w.next_cb;
    cb[7] = w.reserved;
}

} // namespace

/* ------------------------------------------------------------------ */
/* Hardware preparation (spec 3.5, 4.2, 5.x, 9.1, 10.1).                */
/* ------------------------------------------------------------------ */

bool hw_prepare() noexcept {
    auto *state = static_cast<hw_state *>(kpi_IOMallocData(sizeof(hw_state)));
    if (!state) {
        klog("[MALUM-AUDIO] setup: no memory for the driver state\n");
        return false;
    }
    mem_zero(state, sizeof(hw_state));                /* every member's initial value is zero */
    __atomic_store_n(&g_hw, state, __ATOMIC_RELEASE); /* kept for the rest of the boot */

    /* --- Spec 4.2 step 0: read /chosen "firmware-fdt" (16-byte OSData). --- */
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree("/chosen");
    if (!chosen) {
        klog("[MALUM-AUDIO] prepare failed: no /chosen BSD registry entry for the device tree\n");
        return false;
    }
    OSObject *prop = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    /* IORegistryEntry / OSObject are only forward-declared in vma2_kpi.hpp, so the release
     * takes the raw pointer re-expressed as its OSObject base (single inheritance, no offset). */
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!prop) {
        klog("[MALUM-AUDIO] prepare failed: /chosen has no \"firmware-fdt\" property\n");
        return false;
    }
    const void *prop_bytes = kpi_OSData_getBytesNoCopy(prop);
    const unsigned int prop_len = kpi_OSData_getLength(prop);
    uint64_t fdt_pa = 0u, fdt_len = 0u;
    if (prop_bytes && prop_len >= 16u) {
        mem_copy(&fdt_pa, prop_bytes, 8u);
        mem_copy(&fdt_len, static_cast<const uint8_t *>(prop_bytes) + 8u, 8u);
    }
    kpi_OSObject_release(prop);
    if (!firmware::range_valid(fdt_pa, fdt_len)) {
        klog("[MALUM-AUDIO] prepare failed: firmware FDT range invalid (pa 0x%llx len %llu)\n",
             static_cast<uint64_t>(fdt_pa), static_cast<uint64_t>(fdt_len));
        return false;
    }

    /* Map page-aligned to kHostPageSize and copy word-by-word with a load barrier
     * (spec 2.2 / 4.2), so the Tree parser works on a coherent plain-RAM copy. */
    const uint64_t fdt_page = fdt_pa & ~static_cast<uint64_t>(kHostPageSize - 1u);
    const uint64_t fdt_off = fdt_pa - fdt_page;
    const uint64_t map_len =
        (fdt_off + fdt_len + kHostPageSize - 1u) & ~static_cast<uint64_t>(kHostPageSize - 1u);
    const uintptr_t fdt_va = kpi_ml_io_map(fdt_page, map_len);
    if (fdt_va == 0u) {
        klog("[MALUM-AUDIO] prepare failed: cannot map firmware FDT at 0x%llx\n", fdt_pa);
        return false;
    }
    auto *fdt_copy = static_cast<uint8_t *>(kpi_IOMallocData(static_cast<size_t>(fdt_len) + 8u));
    if (!fdt_copy) {
        klog("[MALUM-AUDIO] prepare failed: cannot allocate FDT copy buffer\n");
        return false;
    }
    mem_zero(fdt_copy, static_cast<size_t>(fdt_len) + 8u);
    const volatile uint8_t *fdt_src = reinterpret_cast<const volatile uint8_t *>(fdt_va + fdt_off);
    uint64_t fi = 0;
    for (; fi + 4u <= fdt_len; fi += 4u) {
        const uint32_t word = *reinterpret_cast<const volatile uint32_t *>(fdt_src + fi);
        platform::dsb_ld();
        *reinterpret_cast<uint32_t *>(fdt_copy + fi) = word;
    }
    for (; fi < fdt_len; ++fi) /* ragged tail: at most 3 bytes */
        fdt_copy[fi] = fdt_src[fi];

    /* --- Spec 4.2: FDT DMA40 route discovery (pure parse). --- */
    firmware::Tree tree(fdt_copy, static_cast<uint32_t>(fdt_len));
    for (uint32_t p = 0; p < 2u; ++p)
        g_hw->route_ok[p] = calc::parse_dma_route(tree, p, g_hw->route[p]);
    kpi_IOFreeData(fdt_copy, static_cast<size_t>(fdt_len) + 8u);
    if (!g_hw->route_ok[0] && !g_hw->route_ok[1]) {
        klog("[MALUM-AUDIO] prepare failed: FDT DMA40 route discovery failed for both ports "
             "(controller, hdmi node, dmas cell or channel mask)\n");
        return false;
    }

    /* --- Spec 4.1: map every register bank, both ports: a sink may turn up on either later. --- */
    if (!g_hw->mmio.dvp.map(kDvpClockBase, 0x10u) || !g_hw->mmio.hd.map(kHdMaiBase, 0x100u) ||
        !g_hw->mmio.dma.map(kDma40Base, 0x600u) || !g_hw->ports[0].hdmi.map(kHdmiCoreBase0, 0x300u) ||
        !g_hw->ports[0].phy.map(kHdmiPhyBase0, 0x300u) || !g_hw->ports[0].rm.map(kHdmiRmBase0, 0x80u) ||
        !g_hw->ports[0].packet.map(kPacketRamBase0, 0x200u) ||
        !g_hw->ports[1].hdmi.map(kHdmiCoreBase1, 0x300u) || !g_hw->ports[1].phy.map(kHdmiPhyBase1, 0x300u) ||
        !g_hw->ports[1].rm.map(kHdmiRmBase1, 0x80u) || !g_hw->ports[1].packet.map(kPacketRamBase1, 0x200u)) {
        klog("[MALUM-AUDIO] prepare failed: MMIO mapping failed (dvp/hd/hdmi/phy/rm/packet/dma)\n");
        return false;
    }

    /* --- Spec 9.1/9.2: channel 10 must be idle before claiming it. --- */
    const uint32_t cs = dma_rd(kDmaCs);
    const uint32_t cb = dma_rd(kDmaCb);
    if (!dma_idle()) {
        klog(
            "[MALUM-AUDIO] setup: DMA channel %u already belongs to someone (cs %08x, cb %08x, debug %08x)\n",
            kDmaChannel, cs, cb, dma_rd(kDmaDebug));
        return false;
    }

    /* --- Spec 10.1: allocate the pinned DMA region: sample ring for the most channels we send, or at least
     * for stereo, followed by the cyclic and the one-shot 32-byte control blocks, 16 KiB host page aligned. */
    g_hw->max_channels = calc::kMaxChannels;
    while (!g_hw->ring.alloc(ring_bytes_for(g_hw->max_channels) + 2u * kCbSize, kHostPageSize)) {
        klog("[MALUM-AUDIO] no memory for a DMA ring of %u channels\n", g_hw->max_channels);
        if (g_hw->max_channels == 2u) return false;
        g_hw->max_channels = 2u;
    }
    g_hw->ring_phys = g_hw->ring.phys;
    g_hw->cb_phys = g_hw->ring.phys + ring_bytes_for(g_hw->max_channels);
    g_hw->format.channels = static_cast<uint8_t>(g_hw->max_channels); /* for the check of the geometry */
    for (uint32_t p = 0; p < 2u; ++p) {
        calc::cb_words words = {};
        if (g_hw->route_ok[p] && !calc::build_cb(port_geometry(p), words)) {
            klog("[MALUM-AUDIO] port %u unusable: DMA control block geometry invalid (ring 0x%llx dreq %u)\n",
                 p, static_cast<uint64_t>(g_hw->ring_phys), g_hw->route[p].dreq);
            g_hw->route_ok[p] = false;
        }
    }
    if (!g_hw->route_ok[0] && !g_hw->route_ok[1]) {
        g_hw->ring.release();
        return false;
    }

    /* --- Spec 7.3: boot-arg threshold override. --- */
    uint32_t thr = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_thr", &thr, static_cast<int>(sizeof(thr)));
    if (thr != 0u)
        klog("[MALUM-AUDIO] boot-arg override malum_hdmi_audio_thr=0x%08x will be written to "
             "HDMI_MAI_THR\n",
             thr);

    g_hw->prepared = true;
    klog("[MALUM-AUDIO] prepare ok: DREQ HDMI0 %u (%s) HDMI1 %u (%s) ring phys 0x%llx\n", g_hw->route[0].dreq,
         g_hw->route_ok[0] ? "ok" : "no route", g_hw->route[1].dreq, g_hw->route_ok[1] ? "ok" : "no route",
         static_cast<uint64_t>(g_hw->ring_phys));
    return true;
}

/* ------------------------------------------------------------------ */
/* Spec 6.2 / 8.4 / 9.3 / 10.3 / 11: stream start.                      */
/* ------------------------------------------------------------------ */

namespace {

/* One attempt. Until the clock gate is touched it only reads; from there on every exit goes through
 * undo_start(). */
int32_t start_transport(uint32_t rate_hz, resume_frame_fn resume, void *ctx) noexcept {
    if (hw_unusable()) {
        klog("[MALUM-AUDIO] cannot start: %s\n",
             g_hw->dma_stuck ? "the DMA channel never came to rest after an earlier stop"
                             : "the machine is going down");
        return kOfflineReturn;
    }
    if (__atomic_load_n(&g_hw->owned, __ATOMIC_ACQUIRE)) {
        klog("[MALUM-AUDIO] cannot start: port %u is playing already\n", g_hw->port);
        return kOfflineReturn;
    }
    /* The sink comes first: without a live link the display driver may have the port's clocks off, and
     * no register of it is read. */
    const uint32_t word[2] = {sink_word(0u), sink_word(1u)};
    const uint32_t chosen = choose_port(word);
    if (chosen == calc::kNoPort) {
        klog("[MALUM-AUDIO] cannot start: no monitor that takes audio (port states %x and %x)\n", word[0],
             word[1]);
        return kOfflineReturn;
    }
    g_hw->port = chosen;
    g_hw->snap_state = word[chosen];
    g_hw->snap_infoframe_taken = false;
    g_hw->snap_dvp_ungated = false;
    g_hw->mai_touched = false;
    const uint32_t channels = g_hw->format.channels;
    const uint32_t rate_mask = calc::format_rates(g_sinks[chosen].caps, g_hw->format, hw_unproven());

    /* Everything the decisions below rest on, read in one go and logged (spec 14.6). */
    const uint32_t hotplug = regs().hdmi.rd32(kHdmiHotplug);
    const uint32_t sched = regs().hdmi.rd32(kHdmiSchedulerControl);
    const uint32_t ram_cfg = regs().hdmi.rd32(kHdmiRamPacketConfig);
    const uint32_t ram_status = regs().hdmi.rd32(kHdmiRamPacketStatus);
    const uint32_t refclk = regs().phy.rd32(kPhyPllRefclk);
    const uint32_t post_kdiv = regs().phy.rd32(kPhyPostKdiv);
    const uint32_t vcoclk = regs().phy.rd32(kPhyVcoClkDiv);
    const uint32_t pll_cfg = regs().phy.rd32(kPhyPllCfg);
    const uint32_t word_sel = regs().phy.rd32(kPhyTmdsWordSel);
    const uint32_t rm_control = regs().rm.rd32(kRmControl);
    const uint32_t rm_offset = regs().rm.rd32(kRmOffset);
    const uint32_t rm_format = regs().rm.rd32(kRmFormat);
    /* What the re-validation points and the watchdog compare the live registers with (spec 11.3, 12.3). */
    g_hw->snap_rm_offset = rm_offset;
    g_hw->snap_vcodiv = vcoclk;
    if (!link_and_clock_unchanged()) {
        klog(
            "[MALUM-AUDIO] cannot start: port %u changed while its clock was being read (state %x, now %x)\n",
            chosen, word[chosen], sink_word(chosen));
        return kOfflineReturn;
    }
    calc::phy_rm_readback rb = {refclk, post_kdiv, vcoclk, rm_offset};
    const uint64_t tmds_hz = calc::recover_tmds_hz(rb);
    klog("[MALUM-AUDIO] port %u at %llu Hz TMDS, %u ch %u bit %u Hz wanted, monitor rates for that %02x | "
         "sched %x, hpd %x, packets %x/%x\n",
         chosen, tmds_hz, channels, g_hw->format.bits, rate_hz, rate_mask, sched, hotplug, ram_cfg,
         ram_status);
    klog("[MALUM-AUDIO] port %u clock tree: rm %x %x %x | phy ref %x, vco %x, kdiv %x, cfg %x, word %x\n",
         chosen, rm_offset, rm_control, rm_format, refclk, vcoclk, post_kdiv, pll_cfg, word_sel);

    const calc::rate_info *ri = calc::find_rate(rate_hz);
    if (!ri || !calc::rate_in_mask(rate_mask, rate_hz)) {
        klog("[MALUM-AUDIO] cannot start: the monitor does not take %u Hz (its rates: %02x)\n", rate_hz,
             rate_mask);
        return kOfflineReturn;
    }
    /* Spec 9.2: idle is checked at every start, not only when the channel is claimed. */
    if (!dma_idle()) {
        klog("[MALUM-AUDIO] cannot start: DMA channel %u is not at rest (cs %08x, cb %08x, debug %08x)\n",
             kDmaChannel, dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
        return kOfflineReturn;
    }
    if ((sched & kHdmiSchedulerHdmiActive) == 0u) {
        klog("[MALUM-AUDIO] cannot start: port %u sends no HDMI packets (sched %x)\n", chosen, sched);
        return kOfflineReturn;
    }
    if (tmds_hz == 0u) {
        klog("[MALUM-AUDIO] cannot start: no TMDS clock from ref %x, kdiv %x, vco %x, rm %x\n", refclk,
             post_kdiv, vcoclk, rm_offset);
        return kOfflineReturn;
    }

    if (!calc::format_fits(g_sinks[chosen].caps, tmds_hz, channels, rate_hz)) {
        klog("[MALUM-AUDIO] cannot start: this display mode has no room for %u channels at %u Hz\n", channels,
             rate_hz);
        return kOfflineReturn;
    }

    /* Spec 6.1: open the DVP audio clock gate, recording whether the driver opened it. */
    const uint32_t gate_bit = (g_hw->port == 1u) ? kDvpGateHdmi1Bit : kDvpGateHdmi0Bit;
    const uint32_t misc = g_hw->mmio.dvp.rd32(kDvpMiscConfigOffset);
    if ((misc >> gate_bit) & 1u) {
        g_hw->mmio.dvp.wr32(kDvpMiscConfigOffset, misc & ~(1u << gate_bit));
        g_hw->snap_dvp_ungated = true;
    }

    /* Spec 6.2: an enabled MAI is somebody else's, unless our own last stream on this port lost its link and
     * had to leave it running. That one is reset, and the mark goes only when the reset is seen to work. */
    const uint32_t mai_ctl = mai_rd(kMaiCtl);
    if ((mai_ctl & kMaiCtlEnable) != 0u) {
        if (!g_hw->mai_abandoned[g_hw->port]) {
            klog("[MALUM-AUDIO] cannot start: something else runs the MAI of port %u (ctl %08x)\n", chosen,
                 mai_ctl);
            return undo_start();
        }
        mai_reset_and_flush();
        const uint32_t after = mai_rd(kMaiCtl);
        if ((after & kMaiCtlEnable) != 0u) {
            klog("[MALUM-AUDIO] cannot start: the MAI of port %u keeps running after a reset (ctl %08x, was "
                 "%08x)\n",
                 chosen, after, mai_ctl);
            return undo_start();
        }
        ++g_hw->info.mai_recovered;
        klog("[MALUM-AUDIO] port %u: MAI left running by the lost link reset (ctl %08x, was %08x)\n", chosen,
             after, mai_ctl);
    }
    g_hw->mai_abandoned[g_hw->port] = false;

    /* Spec 8.4: take packet slot 4 over from the boot firmware. */
    if ((ram_cfg & (1u << kHdmiRamPacketEnableBit)) == 0u) {
        klog("[MALUM-AUDIO] cannot start: port %u has its packet RAM off (cfg %x)\n", chosen, ram_cfg);
        return undo_start();
    }
    g_hw->snap_infoframe_was_enabled = (ram_cfg & kAudioInfoFrameSlotBit) != 0u;
    slot_transmit(false);
    const bool parked = wait_slot(false, g_hw->forward_by);
    if (!link_and_clock_unchanged()) {
        klog(
            "[MALUM-AUDIO] start dropped: port %u changed while its packet slot was being emptied (state %x, "
            "now %x)\n",
            chosen, g_hw->snap_state, sink_word(chosen));
        return undo_start();
    }
    if (!parked) {
        if (g_hw->snap_infoframe_was_enabled) slot_transmit(true);
        klog(
            "[MALUM-AUDIO] cannot start: port %u goes on sending packet slot %u (cfg %x, stat %x, on before: "
            "%s)\n",
            chosen, kAudioInfoFrameSlot, regs().hdmi.rd32(kHdmiRamPacketConfig),
            regs().hdmi.rd32(kHdmiRamPacketStatus), g_hw->snap_infoframe_was_enabled ? "yes" : "no");
        return undo_start();
    }
    volatile uint32_t *slot = slot_words();
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        g_hw->saved_infoframe_words[w] = slot[w];
    g_hw->snap_infoframe_taken = true;
    klog("[MALUM-AUDIO] port %u: packet slot %u is ours, the firmware had it %s\n", chosen,
         kAudioInfoFrameSlot, g_hw->snap_infoframe_was_enabled ? "on" : "off");

    /* Spec 6.2 items 2-10: program MAI, HDMI input, packet config and ACR. The format, divider and
     * thresholds are in place before ENABLE. */
    g_hw->mai_touched = true;
    mai_reset_and_flush();
    mai_wr(kMaiSmp, calc::smp_register_value(rate_hz));
    /* Spec 5.2/6.2/6.4: AUDIO_FORMAT = 2 (LPCM) in bits [23:16], the MAI rate code in
     * bits [15:8]. */
    mai_wr(kMaiFmt, calc::fmt_register_value(rate_hz));
    uint32_t thr = hw_thr_override();
    if (thr == 0u) thr = hw_thr_default_word(g_hvs_version == 0x54u);
    mai_wr(kMaiThr, thr);
    mai_wr(kMaiCtl, mai_ctl_run());
    /* Spec 19.F: one bit and one nibble per channel, the channels in the order of the ring. */
    const uint32_t mask = (1u << channels) - 1u;
    regs().hdmi.wr32(kHdmiMaiConfig, kHdmiMaiConfigBitReverse | kHdmiMaiConfigFormatReverse | mask);
    regs().hdmi.wr32(kHdmiMaiChannelMap, 0x76543210u & (0xFFFFFFFFu >> (32u - 4u * channels)));
    regs().hdmi.wr32(kHdmiAudioPacketConfig,
                     kHdmiZeroFlat | kHdmiZeroInactive | (8u << kHdmiBFrameIdentifierShift) | mask);
    /* Spec 11.4: ACR N and CTS. Both CTS slots hold the same integer CTS so whichever
     * alternating slot the hardware selects produces the exact value (spec 6.2 item 10). */
    const uint32_t acr_n = calc::pick_acr_n(tmds_hz, rate_hz, ri->hdmi_n);
    const uint64_t cts = calc::acr_cts(tmds_hz, rate_hz, acr_n);
    regs().hdmi.wr32(kHdmiCts0, static_cast<uint32_t>(cts & 0xFFFFFULL));
    regs().hdmi.wr32(kHdmiCts1, static_cast<uint32_t>(cts & 0xFFFFFULL));
    regs().hdmi.wr32(kHdmiCrpCfg, (acr_n & 0xFFFFFULL) | kHdmiCrpExternalCts);

    /* Spec 8.3 / 19.D: write the LPCM Audio InfoFrame and arm slot 4. */
    uint32_t words[kPacketSlotWords];
    calc::infoframe_packet_words(words, channels);
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        slot[w] = words[w];
    for (uint32_t w = 0; w < kPacketSlotWords; ++w)
        if (slot[w] != words[w]) ++g_hw->info.infoframe_bad;
    slot_transmit(true);
    const bool sending = wait_slot(true, g_hw->forward_by);

    /* The one-off control block depends on the time of the kick; the cyclic one can be ready before the last
     * look at the link. */
    const calc::cb_geometry geom = port_geometry(g_hw->port);
    if (geom.dreq != g_hw->route[g_hw->port].dreq) {
        klog("[MALUM-AUDIO] HDMI%u BCM2712 D0 silicon overriding C0 FDT DREQ %u -> %u\n", g_hw->port,
             g_hw->route[g_hw->port].dreq, geom.dreq);
    }
    calc::cb_words words_cb = {};
    (void)calc::build_cb(geom, words_cb); /* validated in hw_prepare */
    write_cb(0u, words_cb);

    /* Spec 12.3: the last look at link, clock and state word. */
    if (!link_and_clock_unchanged() || hw_unusable()) {
        klog("[MALUM-AUDIO] start dropped: port %u changed just before the DMA was to run (state %x, now "
             "%x)\n",
             chosen, g_hw->snap_state, sink_word(chosen));
        return undo_start();
    }
    if (!sending) {
        klog("[MALUM-AUDIO] cannot start: port %u does not send our InfoFrame (cfg %x, stat %x)\n", chosen,
             regs().hdmi.rd32(kHdmiRamPacketConfig), regs().hdmi.rd32(kHdmiRamPacketStatus));
        return undo_start();
    }

    /* Spec 9.3: kick DMA40 channel 10, at frame 0 with the cyclic block or at the timeline's current frame
     * with the one-shot block that links to it. */
    const uint32_t first = resume ? calc::align_resume_frame(resume(ctx), kRingFrames) : 0u;
    uint64_t kick_cb = g_hw->cb_phys;
    if (first != 0u && calc::build_resume_cb(geom, first, words_cb, channels * 4u)) {
        write_cb(1u, words_cb);
        kick_cb += kCbSize;
    }
    platform::dsb_sy();
    dma_wr(kDmaCb, static_cast<uint32_t>(kick_cb >> 5));
    dma_wr(kDmaCs, kDmaCsActive | kDmaCsProt | g_hw->route[g_hw->port].cs_flags);
    const uint64_t kick_time = kpi_mach_absolute_time();
    bool active = false;
    for (uint32_t i = 0; i < calc::kDmaStartPolls; ++i) {
        const uint32_t cs_now = dma_rd(kDmaCs);
        if ((cs_now & (kDmaCsActive | kDmaCsErr)) == kDmaCsActive) {
            active = (cs_now & kDmaCsErr) == 0u;
            break;
        }
        if ((cs_now & kDmaCsErr) != 0u) break;
        kpi_IODelay(calc::kDmaPollUs);
    }
    if (!active) {
        klog("[MALUM-AUDIO] cannot start: DMA channel %u did not take off (cs %08x, cb %08x, debug %08x)\n",
             kDmaChannel, dma_rd(kDmaCs), dma_rd(kDmaCb), dma_rd(kDmaDebug));
        (void)dma_halt(); /* spec 9.3 step 4 */
        return undo_start();
    }

    g_hw->info.port = g_hw->port;
    g_hw->info.acr_n = acr_n;
    g_hw->info.acr_cts = static_cast<uint32_t>(cts);
    g_hw->info.tmds_hz = tmds_hz;
    g_hw->info.kick_time = kick_time;
    __atomic_store_n(&g_hw->owned, true, __ATOMIC_RELEASE);
    klog("[MALUM-AUDIO] stream started: port %u DMA channel %u PCM %u Hz TMDS %llu Hz N %u CTS %llu frame "
         "%u\n",
         g_hw->port, kDmaChannel, rate_hz, tmds_hz, acr_n, cts, first);
    return kIOReturnSuccess;
}

} // namespace

/* Runs on the engine's work loop, which also hands out the loop timestamps: the attempt has to be over,
 * undone if need be, within calc::kStartLimitMs (spec 13.4). */
int32_t hw_start_stream(uint32_t rate_hz, resume_frame_fn resume, void *ctx) noexcept {
    if (!g_hw || !g_hw->prepared) {
        klog("[MALUM-AUDIO] cannot start: the hardware was never set up\n");
        return kOfflineReturn;
    }
    const uint64_t begin = kpi_mach_absolute_time();
    g_hw->forward_by = begin + mach_ms(calc::kStartForwardMs);
    g_hw->undo_by = begin + mach_ms(calc::kStartUndoMs);
    const int32_t rc = start_transport(rate_hz, resume, ctx);
    uint64_t took_ns = 0;
    kpi_absolutetime_to_nanoseconds(kpi_mach_absolute_time() - begin, &took_ns);
    g_hw->info.start_us = static_cast<uint32_t>(took_ns / 1000u);
    if (g_hw->info.start_us > g_hw->info.start_max_us) g_hw->info.start_max_us = g_hw->info.start_us;
    if (g_hw->info.start_us > calc::kStartLimitMs * 1000u)
        klog("[MALUM-AUDIO] a start took %u us, more than the %u ms it may\n", g_hw->info.start_us,
             calc::kStartLimitMs);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Spec 6.5 / 8.4 / 9.4: stream stop.                                   */
/* ------------------------------------------------------------------ */

int32_t hw_stop_stream() noexcept {
    if (!g_hw || !__atomic_exchange_n(&g_hw->owned, false, __ATOMIC_ACQ_REL)) return kIOReturnSuccess;
    g_hw->undo_by = kpi_mach_absolute_time() + mach_ms(calc::kStopUndoMs);
    const bool idle = dma_halt();
    release_port();
    return idle ? kIOReturnSuccess : kIOReturnIOError;
}

/* Halt/restart: PSCI does not stop the DMA40, which would keep reading the ring while the next kernel
 * loads over it. Runs in the shutdown path, so no sleeping and no InfoFrame handshake. */
void quiesce() noexcept {
    if (!__atomic_load_n(&g_hw, __ATOMIC_ACQUIRE) || !g_hw->prepared) return;
    __atomic_store_n(&g_hw->quiesced, true, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&g_hw->owned, false, __ATOMIC_ACQ_REL)) return;
    const bool idle = dma_halt();
    if (link_and_clock_unchanged()) mai_reset_and_flush();
    klog("[MALUM-AUDIO] stopped for halt/restart (DMA %s)\n", idle ? "idle" : "stuck");
}

/* ------------------------------------------------------------------ */
/* Spec 10.4: playback position from the live DMA40 source pointer.     */
/* ------------------------------------------------------------------ */

bool hw_dma_frame_index(uint32_t &frame, uint64_t &source_addr, uint32_t &len_rem) noexcept {
    if (!g_hw || !g_hw->prepared) return false;
    const uint32_t cs = dma_rd(kDmaCs);
    if ((cs & (kDmaCsActive | kDmaCsErr)) != kDmaCsActive)
        return false; /* channel not running: position unavailable */
    const uint32_t src_lo = dma_rd(kDmaSrc);
    const uint32_t srci = dma_rd(kDmaSrci);
    const uint64_t addr = static_cast<uint64_t>(src_lo) | ((static_cast<uint64_t>(srci & 0xFFu)) << 32);
    source_addr = addr; /* raw 40-bit source address A, retained for diagnostics (spec 10.4 step 2) */
    len_rem = dma_rd(kDmaLen) & 0x3FFFFFFFu; /* live remaining byte count (spec 10.4 step 2) */
    const uint64_t end = g_hw->ring_phys + hw_ring_bytes();
    if (addr < g_hw->ring_phys || addr > end) return false; /* out of ring: position unavailable */
    const uint32_t k = static_cast<uint32_t>(addr - g_hw->ring_phys) / (4u * g_hw->format.channels);
    frame = k == kRingFrames ? kRingFrames - 1u : k; /* end-of-descriptor clamp (spec 10.4 step 5) */
    return true;
}

/* ------------------------------------------------------------------ */
/* Spec 10.3: write IEC 60958 silence frames into the DMA ring.         */
/* ------------------------------------------------------------------ */

void hw_ring_write_silence(uint32_t first, uint32_t count, uint8_t fs_code) noexcept {
    if (!g_hw->ring.valid()) return;
    volatile uint64_t *ring = hw_ring_base();
    uint32_t last = first + count;
    if (last > kRingFrames) last = kRingFrames;
    const uint32_t pairs = g_hw->format.channels / 2u;
    for (uint32_t f = first; f < last; ++f) {
        const uint32_t w0 = calc::subframe_word(0, f, 0u, fs_code, g_hw->format.bits);
        const uint64_t w1 =
            calc::subframe_word(0, f, 1u, fs_code, g_hw->format.bits); /* the same for all others */
        for (uint32_t p = 0u; p < pairs; ++p)
            ring[f * pairs + p] = (w1 << 32) | (p == 0u ? w0 : w1);
    }
}

/* ------------------------------------------------------------------ */
/* Accessors used by the engine (internal header).                      */
/* ------------------------------------------------------------------ */

uint32_t hw_max_channels() noexcept {
    return g_hw->max_channels;
}

void hw_set_format(const calc::pcm_format &f) noexcept {
    g_hw->format = f;
}

uint32_t hw_ring_bytes() noexcept {
    return ring_bytes_for(g_hw->format.channels);
}

bool hw_format_fits(uint32_t channels, uint32_t rate_hz) noexcept {
    const uint32_t word[2] = {sink_word(0u), sink_word(1u)};
    const uint32_t p = choose_port(word);
    if (p == calc::kNoPort) return true;
    const port_blocks &r = g_hw->ports[p];
    const calc::phy_rm_readback rb = {r.phy.rd32(kPhyPllRefclk), r.phy.rd32(kPhyPostKdiv),
                                      r.phy.rd32(kPhyVcoClkDiv), r.rm.rd32(kRmOffset)};
    const uint64_t tmds_hz = calc::recover_tmds_hz(rb);
    return tmds_hz == 0u || sink_word(p) != word[p] ||
           calc::format_fits(g_sinks[p].caps, tmds_hz, channels, rate_hz);
}

uint32_t hw_unproven() noexcept {
    uint32_t v = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_unproven", &v, static_cast<int>(sizeof(v)));
    return v;
}

bool hw_link_ready() noexcept {
    return calc::sink_word_ready(sink_word(0u)) || calc::sink_word_ready(sink_word(1u));
}

bool hw_unusable() noexcept {
    return !g_hw || g_hw->dma_stuck || __atomic_load_n(&g_hw->quiesced, __ATOMIC_ACQUIRE);
}

bool hw_stream_link_ok() noexcept {
    return link_and_clock_unchanged();
}

uint64_t hw_sink_key() noexcept {
    return static_cast<uint64_t>(sink_word(0u)) | (static_cast<uint64_t>(sink_word(1u)) << 32);
}

uint32_t hw_take_mai_errors() noexcept {
    if (!link_and_clock_unchanged()) return 0u;
    const uint32_t flags = mai_rd(kMaiCtl) & (kMaiCtlErrorf | kMaiCtlErrore | kMaiCtlDlate);
    if (flags != 0u) {
        mai_wr(kMaiCtl, mai_ctl_run() | flags); /* write-one-to-clear */
        /* whether that is harmless on a running MAI is only known for a stopped one: keep count */
        if ((mai_rd(kMaiCtl) & kMaiCtlSetup) != mai_ctl_run()) ++g_hw->info.ctl_changed;
    }
    return flags;
}

hw_stream_info hw_get_stream_info() noexcept {
    return g_hw->info;
}

/* Spec 14.9: watchdog fault / transport dump. Raw hex for every DMA40 and MAI/packet
 * register, plus a named flag decode of CS and HDMI_MAI_CTL alongside their raw values
 * (spec 14 item 9). */
void hw_dump_transport(const char *reason, uint32_t last_frame) noexcept {
    klog("[MALUM-AUDIO] HDMI transport lost at frame %u: %s\n", last_frame, reason);
    if (g_hw->mmio.dma.valid()) {
        const uint32_t cs = dma_rd(kDmaCs);
        klog("[MALUM-AUDIO] DMA40 ch10: CS=0x%08x CB=0x%08x DEBUG=0x%08x TI=0x%08x SRC=0x%08x "
             "SRCI=0x%08x DEST=0x%08x DESTI=0x%08x LEN=0x%08x NEXT_CB=0x%08x\n",
             cs, dma_rd(kDmaCb), dma_rd(kDmaDebug), dma_rd(kDmaTi), dma_rd(kDmaSrc), dma_rd(kDmaSrci),
             dma_rd(kDmaDest), dma_rd(kDmaDesti), dma_rd(kDmaLen), dma_rd(kDmaNextCb));
        klog("[MALUM-AUDIO] DMA40 ch10 CS decode: ACTIVE=%u END=%u INT=%u DREQ=%u RD_PAUSED=%u "
             "WR_PAUSED=%u DREQ_PAUSED=%u WAITING_FOR_WRITES=%u ERR=%u QOS=%u PANIC_QOS=%u "
             "TRANSACTIONS=%u WAIT_FOR_WRITES=%u DISDEBUG=%u\n",
             (cs >> 0) & 1u, (cs >> 1) & 1u, (cs >> 2) & 1u, (cs >> 3) & 1u, (cs >> 4) & 1u, (cs >> 5) & 1u,
             (cs >> 6) & 1u, (cs >> 7) & 1u, (cs >> 10) & 1u, (cs >> 16) & 0xFu, (cs >> 20) & 0xFu,
             (cs >> 25) & 1u, (cs >> 28) & 1u, (cs >> 29) & 1u);
    }
    if (link_and_clock_unchanged() && hdmi_active()) {
        const uint32_t ctl = mai_rd(kMaiCtl);
        klog("[MALUM-AUDIO] MAI/packet: CTL=0x%08x THR=0x%08x FMT=0x%08x SMP=0x%08x "
             "RAM_PACKET_STATUS=0x%08x\n",
             ctl, mai_rd(kMaiThr), mai_rd(kMaiFmt), mai_rd(kMaiSmp), regs().hdmi.rd32(kHdmiRamPacketStatus));
        klog("[MALUM-AUDIO] MAI/packet CTL decode: RESET=%u ERRORF=%u ERRORE=%u ENABLE=%u "
             "CHNUM=%u PAREN=%u EMPTY=%u FULL=%u WHOLSMP=%u CHALIGN=%u BUSY=%u DLATE=%u\n",
             (ctl >> 0) & 1u, (ctl >> 1) & 1u, (ctl >> 2) & 1u, (ctl >> 3) & 1u, (ctl >> 4) & 0xFu,
             (ctl >> 8) & 1u, (ctl >> 10) & 1u, (ctl >> 11) & 1u, (ctl >> 12) & 1u, (ctl >> 13) & 1u,
             (ctl >> 14) & 1u, (ctl >> 15) & 1u);
    }
}

volatile uint64_t *hw_ring_base() noexcept {
    return g_hw->ring.valid() ? reinterpret_cast<volatile uint64_t *>(g_hw->ring.uncached_va) : nullptr;
}

/* The device keeps the name of the sink it was published for. */
static const sink_slot &first_sink() noexcept {
    const uint32_t p = __atomic_load_n(&g_preferred_port, __ATOMIC_ACQUIRE);
    return g_sinks[p < 2u ? p : 0u];
}

const char *hw_sink_name() noexcept {
    return first_sink().monitor[0] != '\0' ? first_sink().monitor : "HDMI";
}

const calc::lpcm_caps &hw_sink_caps() noexcept {
    const uint32_t p = choose_port({sink_word(0u), sink_word(1u)});
    return p == calc::kNoPort ? first_sink().caps : g_sinks[p].caps;
}

uint32_t hw_thr_override() noexcept {
    uint32_t thr = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_thr", &thr, static_cast<int>(sizeof(thr)));
    return thr;
}

bool hw_read_wire_state(hw_wire_state &out) noexcept {
    out = {};
    if (!g_hw || !__atomic_load_n(&g_hw->owned, __ATOMIC_ACQUIRE) || !link_and_clock_unchanged())
        return false;
    const MmioRegion &hdmi = regs().hdmi;
    out.mai_ctl = mai_rd(kMaiCtl);
    out.mai_fmt = mai_rd(kMaiFmt);
    out.mai_smp = mai_rd(kMaiSmp);
    out.mai_thr = mai_rd(kMaiThr);
    out.mai_config = hdmi.rd32(kHdmiMaiConfig);
    out.channel_map = hdmi.rd32(kHdmiMaiChannelMap);
    out.packet_config = hdmi.rd32(kHdmiAudioPacketConfig);
    out.crp_cfg = hdmi.rd32(kHdmiCrpCfg);
    out.cts = hdmi.rd32(kHdmiCts0);
    out.ram_config = hdmi.rd32(kHdmiRamPacketConfig);
    out.ram_status = hdmi.rd32(kHdmiRamPacketStatus);
    return true;
}

uint64_t hw_ring_phys() noexcept {
    return g_hw->ring_phys;
}

/* Spec 10.4: the probe's burst-derived byte floor, 2 x B_burst with
 * B_burst = (1 + BURST_LENGTH) x B_beat decoded from the live control block DMA40
 * actually uses — BURST_LENGTH = SRCI[11:8] (3 = 4-beat burst when the Pi DT dmas cell
 * sets the multi-beat flag, 0 = 1-beat otherwise), B_beat = 16 bytes when SRCI[14:13]
 * = 2 (SIZE_128), else 4 bytes (SIZE_32). calc::probe_floor_bytes does the arithmetic:
 * 128 bytes in the Pi DT configuration (BURST_LENGTH = 3 + SIZE_128), 32 bytes when
 * BURST_LENGTH = 0 + SIZE_128. Only called from the engine's probe while a stream is
 * active, i.e. always after hw_prepare() succeeded; the !valid() guard covers the
 * theoretical pre-prepare call with the smallest floor (1 beat, SIZE_32). */
uint32_t hw_probe_floor_bytes() noexcept {
    if (!g_hw->ring.valid()) return 2u * 1u * 4u;
    const volatile uint32_t *cb_mem = reinterpret_cast<const volatile uint32_t *>(
        g_hw->ring.uncached_va + (g_hw->cb_phys - g_hw->ring_phys));
    const uint32_t srci = cb_mem[2];                                    /* CB word 2 = SRCI */
    const uint32_t burst_length = (srci >> 8) & 0xFu;                   /* SRCI[11:8] */
    const uint32_t beat_bytes = ((srci >> 13) & 0x3u) == 2u ? 16u : 4u; /* SRCI[14:13] */
    return static_cast<uint32_t>(calc::probe_floor_bytes(burst_length, beat_bytes));
}

/* Spec 7.2: default thresholds derived from first principles (calc::thr_default; full
 * justification in NOTES.md "Round-8 fixes"): PANICLOW=8 (~21 us panic buffer at 192 kHz),
 * PANICHIGH=16, DREQLOW=24, DREQHIGH=28 = 32 - B with B = 4 (the Pi DT multi-beat burst
 * flag), so an in-flight 4-word burst always completes below the 32-entry FIFO ceiling.
 * Pack them into the stepping-specific field layout of HDMI_MAI_THR (spec 7.1): C0 uses
 * 6-bit fields at shifts 0/8/16/24, D0 uses 7-bit fields at shifts 0/7/15/23. */
uint32_t hw_thr_default_word(bool d0) noexcept {
    return calc::thr_pack(calc::thr_default(), d0);
}

/* ------------------------------------------------------------------ */
/* Spec 3.5: register_device().                                         */
/* ------------------------------------------------------------------ */

bool register_device() noexcept {
    static uint32_t once = 0u;
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_ACQUIRE) != 0u) return false; /* one-shot (spec 3.5) */
    if (!enabled()) return false;
    if (!hw_prepare()) return false;
    __atomic_store_n(&g_hw_claimed, 1u, __ATOMIC_SEQ_CST);
    if (!hw_link_ready()) {
        klog("[MALUM-AUDIO] no sink that takes audio yet: the device appears when one is connected\n");
        return false;
    }
    return publish_device_once();
}

} // namespace malum::hdmi_audio