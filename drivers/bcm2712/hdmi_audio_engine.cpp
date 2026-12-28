// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* IOAudioFamily device and engine for BCM2712 HDMI audio (spec section 13), built on the
 * KPI bindings and vtable slot constants from include/vma2_kpi.hpp and
 * include/vma2_kpi_slots.hpp. Hardware side lives in hdmi_audio_hw.cpp. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_bcm2712.hpp"
#include "hdmi_audio_calc.hpp"
#include "hdmi_audio_internal.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace malum::hdmi_audio {

/* FDT-verified HDMI controller compatible string for the IORegistry "compatible" property
 * and the IOAudioDevice model name (spec 13.1); set by engine_register_device(). */
const char *g_compat_str = nullptr;

namespace {

/* ------------------------------------------------------------------ */
/* Section 13.2: Darwin ARM64 XNU struct layouts (ABI-matched copies;   */
/* the KPI layer only forward-declares these opaque structs).           */
/* ------------------------------------------------------------------ */

struct audio_sample_rate {
    uint32_t whole_hz; /* offset 0: whole Hz */
    uint32_t fraction; /* offset 4: fractional part */
};

struct audio_stream_format {
    uint32_t channel_count;          /* offset 0 */
    uint32_t sample_format;          /* offset 4: 'lpcm' */
    uint32_t numeric_representation; /* offset 8: 'sint' */
    uint8_t bit_depth;               /* offset 12 */
    uint8_t bit_width;               /* offset 13 */
    uint8_t alignment;               /* offset 14: low-aligned */
    uint8_t byte_order;              /* offset 15: little-endian */
    uint8_t is_mixable;              /* offset 16 */
    uint8_t padding[3];              /* offsets 17-19 */
    uint32_t driver_tag;             /* offset 20 */
};

inline constexpr uint32_t kLpcmFourCc = 0x6C70636Du;          /* 'lpcm' (spec 13.1) */
inline constexpr uint32_t kSintFourCc = 0x73696E74u;          /* 'sint' (spec 13.1) */
inline constexpr uint32_t kHdmiTransportFourCc = 0x68646D69u; /* 'hdmi' (spec 13.1) */

/* How macOS describes one of calc::kPcmFormats (spec 13.1). */
constexpr audio_stream_format stream_format(const calc::pcm_format &f) noexcept {
    return {
        /* channel_count */ f.channels,
        /* sample_format */ kLpcmFourCc,
        /* numeric_representation */ kSintFourCc,
        /* bit_depth */ f.bits,
        /* bit_width */ f.container,
        /* alignment */ 1u,
        /* byte_order */ 1u,
        /* is_mixable */ 1u,
        /* padding */ {0u, 0u, 0u},
        /* driver_tag */ 0u,
    };
}

constexpr bool formats_match(const audio_stream_format &a, const audio_stream_format &b) noexcept {
    return a.channel_count == b.channel_count && a.sample_format == b.sample_format &&
           a.numeric_representation == b.numeric_representation && a.bit_depth == b.bit_depth &&
           a.bit_width == b.bit_width && a.alignment == b.alignment && a.byte_order == b.byte_order &&
           a.is_mixable == b.is_mixable && a.driver_tag == b.driver_tag;
}

/* What eng_clip() relies on. */
static_assert([] {
    for (const calc::pcm_format &f : calc::kPcmFormats)
        if ((f.channels & 1u) || f.channels > calc::kMaxChannels || f.bits > 24u ||
            f.container != (f.bits > 16u ? 32u : 16u))
            return false;
    return true;
}());

/* ------------------------------------------------------------------ */
/* Engine control block. IOAudioEngine instances are fixed-size (0x118  */
/* bytes, spec 2.3), so driver state lives in a separate allocation.    */
/* Driver-persistent: allocated once by engine_register_device() and    */
/* never freed, so it stays valid on every failure path (spec 3.5).     */
/* ------------------------------------------------------------------ */

struct engine_state {
    void *device_obj = nullptr;                   /* the IOAudioDevice instance */
    void *engine_obj = nullptr;                   /* the IOAudioEngine instance */
    IOBufferMemoryDescriptor *pcm_desc = nullptr; /* CoreAudio PCM buffer descriptor */
    void *pcm_va = nullptr;                       /* PCM buffer virtual address */
    uint32_t pcm_bytes = 0u;                      /* its size, enough for every format offered */
    uint32_t channels = 0u;                       /* the most any format offered has */
    IOAudioStream *stream = nullptr;              /* the single output IOAudioStream */
    uint32_t sample_rate_hz = 48000u;             /* configured sample rate */
    uint32_t format = 0u;                         /* index into calc::kPcmFormats */
    uint32_t rates[calc::kPcmFormatCount] = {};   /* CTA-861 rate bits offered per format */
    IOTimerEventSource *timer = nullptr;          /* watchdog timer event source, kept across starts */
    bool running = false;                         /* between startEngine and stopEngine (work loop only) */
    bool active = false;                          /* atomic: stream actively running */
    bool post_fault_restart = false;              /* watchdog faulted while clients remained (13.6) */

    /* Spec 13.4 step 4 loop tracking. L is published by the watchdog (its exclusive
     * owner) with __ATOMIC_RELEASE and read lock-free by kSlotAudioCurrentFrame with
     * __ATOMIC_ACQUIRE, so a concurrent caller never sees a small wrapped L paired
     * with the previous loop count. */
    uint32_t last_polled_frame = 0; /* L: last accepted frame position (atomic) */
    uint64_t t_L = 0;               /* timestamp of the last accepted position */
    uint64_t t_prev = 0;            /* previous loop timestamp; t_start is the first */
    uint64_t t_stream_start = 0;    /* t_0: stream-start timestamp */
    /* Spec 13.4 step 4/5 raw-motion tracking (revision 7): t_move is the timestamp of the
     * last observed raw DMA motion and the stall-timer reference; (a_prev, len_prev) is
     * the previous readable tick's raw (A, L_rem) snapshot, valid once raw_snap_valid.
     * A rejected reading while (A, L_rem) is changing is never a DMA stall — the two
     * fault classes separate here. */
    uint64_t t_move = 0;
    uint64_t a_prev = 0;
    uint32_t len_prev = 0;
    bool raw_snap_valid = false;
    uint32_t consecutive_rejects = 0; /* position-source fault trigger 1 counter */
    uint64_t consumed_frames = 0;     /* U: unwrapped consumed-frame count */
    uint64_t counted_wraps = 0;       /* wraps delivered to IOAudioFamily */
    uint32_t rejected_steps = 0;      /* rejected backward steps (normal + late tick) */
    uint32_t max_backward = 0;        /* largest backward distance b = N - d seen */
    uint32_t backward_log_count = 0;  /* per-stream individual backward-step log state */
    uint32_t late_ticks = 0;          /* late-tick diagnostic counter (13.4) */
    uint32_t late_log_count = 0;      /* per-stream individual late-tick log state */

    /* Spec 13.4 trigger 2 point 1 / spec 14 item 14 summary item 3: the first-tick
     * deliberate-delay raw-rate probe. Runs exactly once per stream start, on the
     * first readable watchdog tick; first_tick_probe_done stays false while
     * the DMA is unreadable so a later tick retries the one-shot. */
    bool first_tick_probe_done = false;

    /* Spec 13.9: single atomic gain-and-mute word — bits [16:0] the unmuted Q0.16
     * gain (0..65536), bit [31] the mute bit. Value-change handlers store with
     * RELEASE; the clip override loads once per call with ACQUIRE, so no clip call
     * ever sees a torn gain/mute combination. Initial state: calc::kStartVolume, unmuted. */
    uint32_t gain_mute_word = 0u;
    uint32_t volume_log_count = 0; /* per-control bounded change-log state (14 item 13) */
    uint32_t mute_log_count = 0;

    /* Round 9: where the position comes from. With the HDMI transport up it is the DMA. Without it (no
     * link, mode change, transport fault) the same loop tracking is fed from a software clock running on
     * from (soft_frame, soft_time), the samples go nowhere, and apps notice nothing. */
    bool hw_up = false; /* atomic */
    uint32_t soft_frame = 0;
    uint64_t soft_time = 0;
    uint64_t t_hw_up = 0;       /* when the transport last came up */
    uint64_t retry_at = 0;      /* next attempt to bring it up; 0 = not until the sink changes */
    uint64_t formats_key = 0;   /* hw_sink_key() the offered formats were last checked for */
    uint64_t formats_at = 0;    /* when to check them again; 0 = nothing to do */
    uint32_t formats_tries = 0; /* pauses that failed since formats_key changed */
    uint64_t retry_key = 0;     /* hw_sink_key() the retry schedule belongs to */
    uint32_t retry_count = 0;
    const char *last_fault = nullptr;

    /* Published as registry properties once a second while running, and at start and stop. */
    uint64_t t_publish = 0;
    uint32_t starts = 0;
    uint32_t transport_starts = 0;
    uint32_t transport_drops = 0;
    uint32_t fifo_error_checks = 0; /* one-second checks that found a MAI FIFO error */
    uint32_t fifo_error_flags = 0;  /* every flag seen */
    /* Written by the clip path only. */
    calc::clip_stats clips = {};
    uint32_t applied_gain = 0u; /* gain at the end of the last clip call */
    uint64_t dither_state = 0u;
    uint64_t sent_hash = 0u; /* calc::sent_hash() over the exact writes of this run, as read from the ring */
    uint64_t sent_frames = 0u;   /* frames in it, all but the silent ones */
    uint32_t exact_writes = 0u;  /* clip calls passed on bit for bit */
    uint32_t dither_writes = 0u; /* clip calls that had to be rounded */
    uint32_t ring_mismatch = 0u; /* frames that read back from the ring differently */

    uint64_t stall_mach = 0; /* stall threshold in Mach absolute time */
};

engine_state *g_eng = nullptr;

/* Metaclass / vtable storage (spec 2.3). */
CustomMetaClass g_dev_meta = {};
CustomMetaClass g_eng_meta = {};
uint64_t *g_dev_vtable = nullptr;
uint64_t *g_eng_vtable = nullptr;

/* Section 2.3 step 3: factory callbacks return nullptr; the driver allocates instances
 * directly with kpi_IOMallocData(). */
OSObject *null_alloc_factory(const OSMetaClass *) noexcept {
    return nullptr;
}

engine_state *state_for(void *self) noexcept {
    if (!g_eng) return nullptr;
    if (self == g_eng->engine_obj || self == g_eng->device_obj) return g_eng;
    return nullptr;
}

uint8_t current_fs_code(const engine_state *es) noexcept {
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    return ri ? ri->iec_fs_code : 0x2u; /* 48 kHz fallback */
}

/* ------------------------------------------------------------------ */
/* Watchdog (spec 13.4).                                                */
/* ------------------------------------------------------------------ */

bool hw_is_up(const engine_state *es) noexcept {
    return __atomic_load_n(&es->hw_up, __ATOMIC_ACQUIRE);
}

/* How far ahead of the DMA CoreAudio has to write. malum_hdmi_audio_offset=<frames> replaces the default. */
uint32_t sample_offset(uint32_t rate_hz) noexcept {
    uint32_t wanted = 0u;
    kpi_PE_parse_boot_argn("malum_hdmi_audio_offset", &wanted, static_cast<int>(sizeof(wanted)));
    return calc::pick_offset(wanted, calc::offset_for_rate(kSampleOffsetFrames, rate_hz), kRingFrames);
}

/* Counters for tests and bug reports: `ioreg -r -c MalumHdmiAudioEngine -l`. Runs of 32-bit fields go out by
 * table, which takes a third of the code of one call each; the order is that of the fields. */
using counter_key = char[28];
constexpr counter_key kInfoKeys[] = {"MalumAudioStartUs", "MalumAudioStartMaxUs", "MalumAudioMaiRecovered",
                                     "MalumAudioCtlChanged", "MalumAudioInfoFrameBad"};
constexpr counter_key kWireKeys[] = {
    "MalumAudioRegMaiCtl",    "MalumAudioRegMaiFmt",     "MalumAudioRegMaiSmp",       "MalumAudioRegMaiThr",
    "MalumAudioRegMaiConfig", "MalumAudioRegChannelMap", "MalumAudioRegPacketConfig", "MalumAudioRegCrpCfg",
    "MalumAudioRegCts",       "MalumAudioRegRamConfig",  "MalumAudioRegRamStatus"};
constexpr counter_key kRunKeys[] = {"MalumAudioStarts", "MalumAudioTransportStarts",
                                    "MalumAudioTransportDrops", "MalumAudioFifoErrorSeconds",
                                    "MalumAudioFifoErrorFlags"};
constexpr counter_key kClipKeys[] = {
    "MalumAudioClipCalls",     "MalumAudioUnderruns",     "MalumAudioUnderrunsSteady",
    "MalumAudioMaxLateFrames", "MalumAudioMinLeadFrames", "MalumAudioFirstClipMs",
    "MalumAudioFirstLateMs",   "MalumAudioLastLateMs",    "MalumAudioFirstLateCall"};
constexpr counter_key kLeadKeys[calc::kLeadBins] = {
    "MalumAudioLead0",   "MalumAudioLead64",  "MalumAudioLead128",  "MalumAudioLead256",
    "MalumAudioLead512", "MalumAudioLead768", "MalumAudioLead1024", "MalumAudioLead2048"};
constexpr counter_key kWriteKeys[] = {"MalumAudioExactWrites", "MalumAudioDitherWrites",
                                      "MalumAudioRingMismatch"};

/* in the order of `single` in publish_counters() */
constexpr counter_key kSingleKeys[] = {"MalumAudioSinkState", "MalumAudioPort",     "MalumAudioTmdsHz",
                                       "MalumAudioAcrN",      "MalumAudioAcrCts",   "MalumAudioRate",
                                       "MalumAudioBits",      "MalumAudioChannels", "MalumAudioRunNs",
                                       "MalumAudioFrames",    "MalumAudioLoops",    "MalumAudioRejectedSteps",
                                       "MalumAudioLateTicks", "MalumAudioSentHash", "MalumAudioSentFrames",
                                       "MalumAudioOffset",    "MalumAudioGainQ16",  "MalumAudioMuted"};

template <size_t N> constexpr bool keys_match(const counter_key (&)[N], size_t bytes) noexcept {
    return bytes == N * sizeof(uint32_t);
}
static_assert(keys_match(kInfoKeys,
                         offsetof(hw_stream_info, infoframe_bad) + 4u - offsetof(hw_stream_info, start_us)));
static_assert(keys_match(kWireKeys, sizeof(hw_wire_state)));
static_assert(keys_match(kClipKeys, offsetof(calc::clip_stats, began_ms)));
static_assert(keys_match(kRunKeys,
                         offsetof(engine_state, fifo_error_flags) + 4u - offsetof(engine_state, starts)));
static_assert(keys_match(kWriteKeys,
                         offsetof(engine_state, ring_mismatch) + 4u - offsetof(engine_state, exact_writes)));

void put(void *self, const char *key, uint64_t v) noexcept {
    (void)kpi_IORegistryEntry_setPropU64(self, key, v, 64u);
}

template <size_t N> void put_run(void *self, const counter_key (&keys)[N], const uint32_t &first) noexcept {
    for (size_t i = 0; i < N; ++i)
        put(self, keys[i], __atomic_load_n(&first + i, __ATOMIC_RELAXED));
}

void publish_counters(engine_state *es) noexcept {
    void *self = es->engine_obj;
    if (!self) return;
    const hw_stream_info info = hw_get_stream_info();
    const uint32_t gain = __atomic_load_n(&es->gain_mute_word, __ATOMIC_ACQUIRE);
    uint64_t elapsed_ns = 0;
    if (es->running)
        kpi_absolutetime_to_nanoseconds(kpi_mach_absolute_time() - es->t_stream_start, &elapsed_ns);
    (void)kpi_IORegistryEntry_setPropStr(self, "MalumAudioTransport",
                                         !es->running   ? "stopped"
                                         : hw_is_up(es) ? "hdmi"
                                                        : "clock");
    (void)kpi_IORegistryEntry_setPropStr(self, "MalumAudioLastFault",
                                         es->last_fault ? es->last_fault : "none");
    const uint64_t single[] = {hw_sink_key(),
                               info.port,
                               info.tmds_hz,
                               info.acr_n,
                               info.acr_cts,
                               es->sample_rate_hz,
                               calc::kPcmFormats[es->format].bits,
                               calc::kPcmFormats[es->format].channels,
                               elapsed_ns,
                               es->consumed_frames,
                               es->counted_wraps,
                               es->rejected_steps,
                               es->late_ticks,
                               __atomic_load_n(&es->sent_hash, __ATOMIC_RELAXED),
                               __atomic_load_n(&es->sent_frames, __ATOMIC_RELAXED),
                               sample_offset(es->sample_rate_hz),
                               gain & 0x1FFFFu,
                               gain >> 31};
    static_assert(sizeof(single) / sizeof(single[0]) == sizeof(kSingleKeys) / sizeof(kSingleKeys[0]));
    for (size_t i = 0; i < sizeof(single) / sizeof(single[0]); ++i)
        put(self, kSingleKeys[i], single[i]);
    put_run(self, kInfoKeys, info.start_us);
    put_run(self, kRunKeys, es->starts);
    put_run(self, kClipKeys, es->clips.calls);
    put_run(self, kLeadKeys, es->clips.bins[0]);
    put_run(self, kWriteKeys, es->exact_writes);
    if (hw_wire_state wire; hw_read_wire_state(wire)) put_run(self, kWireKeys, wire.mai_ctl);
}

/* Give up on the engine itself. Only for a watchdog that cannot run any more: everything that goes wrong
 * with the HDMI side is handled by transport_down(). */
void fault_stop(engine_state *es, const char *reason) noexcept {
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE);
    es->post_fault_restart = true;
    es->last_fault = reason;
    const int32_t rc = kpi_IOAudioEngine_stopAudioEngine(es->engine_obj);
    klog("[MALUM-AUDIO] fault stop: %s: stopAudioEngine returned 0x%x, engine state %u\n", reason, rc,
         kpi_IOAudioEngine_getState(es->engine_obj));
}

/* Software-clock position now; also what a transport joining the timeline starts at. */
uint32_t soft_position(void *ctx) noexcept {
    const auto *es = static_cast<const engine_state *>(ctx);
    uint64_t dt_ns = 0;
    kpi_absolutetime_to_nanoseconds(kpi_mach_absolute_time() - es->soft_time, &dt_ns);
    return calc::soft_frame(es->soft_frame, dt_ns, es->sample_rate_hz, kRingFrames);
}

/* When to try the HDMI side again after a failure (calc::retry_delay_ms). */
void schedule_retry(engine_state *es) noexcept {
    const uint32_t delay = calc::retry_delay_ms(es->retry_count);
    es->retry_at = delay ? kpi_mach_absolute_time() + mach_ms(delay) : 0u;
    if (delay == 0u)
        klog("[MALUM-AUDIO] HDMI given up after %u retries: silent until the monitor changes or playback "
             "starts anew\n",
             es->retry_count);
}

/* Drop the HDMI transport and carry on from the last accepted position on the software clock. CoreAudio
 * sees loops of the same length as before, so apps keep playing (silently) through an unplug or a mode
 * change instead of getting an error. Faults with the link up are retried a few times. */
void transport_down(engine_state *es, const char *reason) noexcept {
    __atomic_store_n(&es->hw_up, false, __ATOMIC_RELEASE);
    es->soft_frame = es->last_polled_frame;
    es->soft_time = es->t_L;
    es->last_fault = reason;
    ++es->transport_drops;
    hw_dump_transport(reason, es->last_polled_frame); /* spec 14.9 DMA/MAI dump */
    (void)hw_stop_stream();
    const uint64_t now = kpi_mach_absolute_time();
    if (now - es->t_hw_up >= mach_ms(kTransportStableMs)) es->retry_count = 0u;
    es->retry_key = hw_sink_key();
    klog("[MALUM-AUDIO] HDMI transport down (%s): continuing on the software clock\n", reason);
    schedule_retry(es);
}

/* A fresh transport: nothing measured about the previous one applies. */
void transport_reset_tracking(engine_state *es) noexcept {
    es->raw_snap_valid = false;
    es->a_prev = 0u;
    es->len_prev = 0u;
    es->consecutive_rejects = 0u;
    es->first_tick_probe_done = false;
    es->t_move = kpi_mach_absolute_time();
}

bool transport_up(engine_state *es, bool join) noexcept {
    es->retry_key = hw_sink_key();
    if (hw_start_stream(es->sample_rate_hz, join ? soft_position : nullptr, es) != kIOReturnSuccess) {
        schedule_retry(es);
        return false;
    }
    transport_reset_tracking(es);
    es->t_hw_up = es->t_move;
    ++es->transport_starts;
    __atomic_store_n(&es->hw_up, true, __ATOMIC_RELEASE);
    return true;
}

/* While on the software clock: join a sink that came (back) after it had time to settle, and retry after
 * a fault on the schedule of calc::retry_delay_ms(). */
void transport_poll(engine_state *es) noexcept {
    if (hw_unusable()) return;
    const uint64_t now = kpi_mach_absolute_time();
    const uint64_t key = hw_sink_key();
    if (key != es->retry_key) {
        es->retry_key = key;
        es->retry_count = 0u;
        es->retry_at = now + mach_ms(kSinkSettleMs);
        return;
    }
    if (es->retry_at == 0u || now < es->retry_at || !hw_link_ready()) return;
    ++es->retry_count;
    if (transport_up(es, true)) klog("[MALUM-AUDIO] HDMI transport joined the running stream\n");
}

/* Act on a position-source fault detected on this tick (spec 13.4): log it and drop the transport; the
 * stream carries on from the software clock and the retry schedule decides when to try again. */
void raise_position_fault(engine_state *es, const char *reason, uint32_t rejects, uint64_t db, uint64_t dt_ns,
                          uint64_t rate) noexcept {
    klog("[MALUM-AUDIO] position-source fault: %s: R_raw=%llu fps (probe dB=%llu bytes over "
         "%llu ns; %u consecutive rejects)\n",
         reason, rate, db, dt_ns, rejects);
    transport_down(es, reason);
}

/* Deliver exactly one loop-wrap timestamp for a wrap at position offset `m_frames`
 * frames before t_now (spec 13.4 step 4): back-calculate the nanoseconds, convert to
 * Mach absolute time, clamp strictly increasing / never in the future
 * (calc::clamp_wrap_timestamp), then hand it to IOAudioFamily with the loop-count
 * increment enabled. Must run BEFORE the watchdog publishes the new wrapped L so a
 * concurrent getCurrentSampleFrame caller never sees the small wrapped L paired with
 * the previous loop count (spec 13.3 ownership rule). */
void emit_wrap_timestamp(engine_state *es, uint64_t t_now, uint64_t m_frames) noexcept {
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    const uint32_t fs = ri ? ri->hz : 48000u;
    const uint64_t dt_ns = calc::frames_to_nanoseconds(m_frames, fs);
    uint64_t dt_mach = 0;
    kpi_nanoseconds_to_absolutetime(dt_ns, &dt_mach);
    const uint64_t t_raw = (t_now >= dt_mach) ? (t_now - dt_mach) : 0u;
    /* No const: takeTimeStamp's timestamp parameter is a non-const out-pointer the
     * engine writes the loop timestamp back through. */
    uint64_t t_wrap = calc::clamp_wrap_timestamp(es->t_prev, t_now, t_raw);
    es->t_prev = t_wrap;
    ++es->counted_wraps;
    kpi_IOAudioEngine_takeTimeStamp(es->engine_obj, true, &t_wrap);
}

/* Spec 10.4 / 13.4 trigger 2: deliberate-delay non-aliasing raw-rate probe. Takes two
 * raw-address readings (t1, A1) / (t2, A2) separated by a deliberate kpi_mach_absolute_time()
 * spin of T_probe = 750 µs (the Mach equivalent of 750,000 ns via
 * kpi_nanoseconds_to_absolutetime), so a correctly paced stream advances by several 64-byte
 * source bursts inside the window instead of one, and back-to-back MMIO reads cannot catch
 * a single burst on a healthy stream. Computes the single-wrap byte advance dB and the
 * implied frame rate R_raw from the ACTUALLY MEASURED interval t2 - t1 (never the assumed
 * 750,000 ns), and returns true when the probe measures a runaway: dB strictly exceeding
 * the burst-derived floor 2 x B_burst (hw_probe_floor_bytes: 128 bytes with
 * BURST_LENGTH = 3 + SIZE_128) AND R_raw > 4 x fs (unpaced DMA40 runs at 20x-1000x fs).
 * Returns false — no measurement, no fault — when either read is invalid or the DMA is
 * not active without error. */
bool probe_runaway(engine_state *es, uint64_t *out_db, uint64_t *out_dt_ns, uint64_t *out_rate) noexcept {
    *out_db = 0u;
    *out_dt_ns = 0u;
    *out_rate = 0u;
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    const uint32_t fs = ri ? ri->hz : 48000u;
    uint32_t k1 = 0, k2 = 0, len1 = 0, len2 = 0;
    uint64_t a1 = 0, a2 = 0;
    const uint64_t t1 = kpi_mach_absolute_time();
    if (!hw_dma_frame_index(k1, a1, len1)) return false;
    /* Deliberate spin (spec 10.4 step 2): burn the Mach equivalent of T_probe = 750 µs
     * before the second reading. The loop reads the free-running Mach counter until the
     * elapsed interval meets or exceeds the target; 64-bit subtraction makes it
     * wraparound-safe. */
    uint64_t spin_mach = 0;
    kpi_nanoseconds_to_absolutetime(kProbeSpinNs, &spin_mach);
    uint64_t t_spin = t1;
    while (t_spin - t1 < spin_mach)
        t_spin = kpi_mach_absolute_time();
    const uint64_t t2 = kpi_mach_absolute_time();
    if (!hw_dma_frame_index(k2, a2, len2)) return false;
    const uint32_t frame_bytes = hw_ring_bytes() / kRingFrames;
    *out_db = calc::probe_delta_bytes(a1, a2, hw_ring_bytes());
    kpi_absolutetime_to_nanoseconds(t2 - t1, out_dt_ns); /* the measured, not ideal, interval */
    *out_rate = calc::raw_rate_frames_per_s(*out_db, *out_dt_ns, frame_bytes);
    return calc::probe_runaway(*out_db, *out_dt_ns, fs, hw_probe_floor_bytes(), kProbeRateFactor,
                               frame_bytes);
}

/* One poll of the stream: advances the loop tracking from the DMA position, or from the software clock
 * while the HDMI transport is down. */
void track_position(engine_state *es) noexcept {
    /* Spec 13.4 step 3: link still ready, same sink generation, unchanged clock registers. */
    if (hw_is_up(es) && !hw_stream_link_ok()) transport_down(es, "link lost or clock changed");
    if (!hw_is_up(es)) transport_poll(es);
    const bool hw = hw_is_up(es);

    /* Spec 13.4 trigger 2, point 1: the first watchdog tick of every stream start runs
     * the deliberate-delay T_probe = 750 µs probe exactly once, when the DMA is active
     * and readable. The probe itself returns no measurement (all outputs zero, dt_ns = 0)
     * when either read is invalid, so first_tick_probe_done stays false and a later
     * tick retries the one-shot until a measurement exists. A runaway measured here
     * does NOT stop the tick — the detection goes through the position-source fault
     * check below, after this tick's reading has been classified, so the log line
     * carries the consecutive-reject count at detection (spec 16.9 seq 5).
     * probe_measured marks the per-tick "a probe already measured" state so the
     * reject-path triggers below never spin twice on the same tick. */
    bool probe_measured = false;
    bool first_tick_runaway = false;
    uint64_t pos_db = 0, pos_dt = 0, pos_rate = 0;
    if (hw && !es->first_tick_probe_done) {
        const bool run = probe_runaway(es, &pos_db, &pos_dt, &pos_rate);
        if (pos_dt > 0u) { /* a valid measurement happened */
            probe_measured = true;
            es->first_tick_probe_done = true;
            first_tick_runaway = run;
        }
    }

    uint32_t k = 0;
    uint64_t a = 0;       /* raw 40-bit DMA source address A (spec 10.4 step 2) */
    uint32_t len_rem = 0; /* live remaining byte count L_rem (spec 10.4 step 2) */
    /* Taken right before the position, after the probe above has burned its 750 us: loop timestamps are
     * calculated back from this pair. */
    const uint64_t t_now = kpi_mach_absolute_time();
    if (!hw) k = soft_position(es);
    if (!hw || hw_dma_frame_index(k, a, len_rem)) {
        /* Spec 13.4 step 4 raw-motion tracking (stall separation): reset t_move on any
         * (A, L_rem) change, regardless of whether k is accepted or rejected by the
         * forward-distance filter below — a reading rejected as an apparent backward
         * step while (A, L_rem) is changing is never a DMA stall. The first readable
         * tick of a stream only records the snapshot; it advances t_move when the
         * channel is not parked at the ring head with the full remaining count. */
        const bool first = !es->raw_snap_valid;
        const bool moved = !hw || calc::raw_moved(a, len_rem, first, es->a_prev, es->len_prev, hw_ring_phys(),
                                                  hw_ring_bytes());
        if (first) {
            es->a_prev = a;
            es->len_prev = len_rem;
            es->raw_snap_valid = true;
            if (moved) es->t_move = t_now;
        } else if (moved) {
            es->a_prev = a;
            es->len_prev = len_rem;
            es->t_move = t_now;
        }

        const uint32_t L = es->last_polled_frame;
        constexpr uint32_t N = kRingFrames;
        /* Elapsed time since the last accepted position -> nominal expected frame
         * advance E (spec 13.4 step 4; overflow-safe split inside the calc). */
        uint64_t dt_ns = 0;
        kpi_absolutetime_to_nanoseconds(t_now - es->t_L, &dt_ns);
        const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
        const uint32_t fs = ri ? ri->hz : 48000u;
        const uint64_t E = calc::expected_frames(dt_ns, fs);

        if (E < (N >> 1)) {
            /* Normal tick: forward-distance wrap detection (spec 13.4 step 4). */
            const calc::normal_tick_class cls = calc::classify_normal_tick(L, k, N);
            switch (cls) {
            case calc::normal_tick_class::no_progress:
                /* d = 0: do not update L, t_L, U, t_move or the consecutive-rejected
                 * counter; the stall timer keeps advancing. */
                break;
            case calc::normal_tick_class::progress:
            case calc::normal_tick_class::wrap: {
                es->t_L = t_now;
                es->consecutive_rejects = 0u; /* accepted reading: reset the fault counter */
                if (cls == calc::normal_tick_class::wrap) {
                    /* Ring wrap (k < L): exactly one wrap timestamp, back-calculated
                     * from m = k and delivered BEFORE publishing the new L. */
                    emit_wrap_timestamp(es, t_now, k);
                }
                es->consumed_frames += calc::forward_distance(L, k, N); /* U += d */
                __atomic_store_n(&es->last_polled_frame, k, __ATOMIC_RELEASE);
                break;
            }
            case calc::normal_tick_class::reject: {
                /* Apparent backward step (d >= N/2): noise or a read racing a
                 * control-block reload — neither wrap nor progress. L, t_L and U are
                 * untouched (t_move was already updated above if (A, L_rem) moved). */
                ++es->rejected_steps;
                ++es->consecutive_rejects; /* position-source fault trigger 1 counter */
                const uint32_t b = N - calc::forward_distance(L, k, N); /* 1..6144 */
                if (b > es->max_backward) es->max_backward = b;
                if (es->backward_log_count < kBackwardStepLogCap) {
                    es->backward_log_count++;
                    klog("[MALUM-AUDIO] backward step rejected: A=0x%010llx k=%u L=%u b=%u\n", a, k, L, b);
                }
                break;
            }
            }
        } else {
            /* Late tick (E >= N/2): elapsed-time disambiguation (spec 13.4 step 4).
             * Forward distance alone cannot separate a genuine advance of >= N/2
             * frames (or full revolutions) from an apparent backward step. */
            ++es->late_ticks;
            const uint32_t d = calc::forward_distance(L, k, N);
            if (d == 0u) {
                /* d = 0: no progress. A genuinely stalled channel always reads k = L,
                 * so refusing to infer wraps here guarantees it can never invent one.
                 * Neither L nor any counter is touched. */
            } else {
                const uint64_t q = calc::late_tick_revolutions(E, d, N);
                const uint64_t a_adv = q * N + d; /* unwrapped candidate advance */
                const bool accepted = calc::late_tick_accept(a_adv, E, N);
                uint64_t w = 0u; /* wraps delivered; only computed when accepted (16.9) */
                if (accepted) {
                    w = q + ((k < L) ? 1u : 0u); /* exact wrap count */
                    for (uint64_t i = 1u; i <= w; ++i)
                        emit_wrap_timestamp(es, t_now, (w - i) * N + k); /* oldest first */
                    es->consumed_frames += a_adv;                        /* U += A_adv */
                    es->t_L = t_now;
                    es->consecutive_rejects = 0u; /* accepted reading: reset the fault counter */
                    __atomic_store_n(&es->last_polled_frame, k, __ATOMIC_RELEASE);
                } else {
                    /* |A_adv - E| > N/4: reject without inventing wraps or advancing
                     * L; the stall timer keeps running. */
                    ++es->rejected_steps;
                    ++es->consecutive_rejects; /* position-source fault trigger 1 counter */
                }
                if (es->late_log_count < kLateTickLogCap) {
                    es->late_log_count++;
                    klog("[MALUM-AUDIO] late tick: dt_ns=%llu E=%llu L=%u k=%u w=%llu %s\n", dt_ns, E, L, k,
                         w, accepted ? "accepted" : "rejected");
                }
            }
        }

        /* Position-source fault check (spec 13.4, distinct fault class from a DMA
         * stall): trigger 1 = the consecutive-rejected-reading counter reaches
         * kConsecutiveRejectFault (5 ≈ 50 ms at the 10 ms poll period); trigger 2 =
         * the deliberate-delay 750 µs probe — run here on the first rejected reading
         * and at the fault trigger, unless a probe already measured on this very tick
         * (the first-tick probe above, spec 13.4 "if not already measured on the same
         * tick") — measuring more than the burst-derived floor 2 x B_burst
         * (hw_probe_floor_bytes) at R_raw > 4 x fs. The first-tick probe's own runaway
         * detection (first_tick_runaway) is handled here too, AFTER this tick's reading
         * has been classified, so the recorded detection carries the consecutive-reject
         * count at detection (spec 16.9 seq 5 row 1).
         * The transport is down after that and this tick has nothing left to do. */
        const char *pos_reason = nullptr;
        if (first_tick_runaway) {
            pos_reason = "first-tick probe measured a runaway DMA rate";
        } else if (hw && !probe_measured &&
                   (es->consecutive_rejects >= kConsecutiveRejectFault || es->consecutive_rejects == 1u)) {
            const bool run = probe_runaway(es, &pos_db, &pos_dt, &pos_rate);
            if (run || es->consecutive_rejects >= kConsecutiveRejectFault)
                pos_reason = "moving DMA with implausible or runaway readings";
        }
        if (pos_reason) {
            raise_position_fault(es, pos_reason, es->consecutive_rejects, pos_db, pos_dt, pos_rate);
            return;
        }
    }

    /* Spec 13.4 step 5: stall handling. The stall timer runs from t_move, the last raw
     * DMA motion: a fault fires when (A, L_rem) stayed completely unchanged — or the
     * DMA position was unreadable because (CS & (ACTIVE | ERR)) != ACTIVE — for the
     * whole stall threshold. A moving-but-aliased channel resets t_move every tick and
     * can never false-stall; it faults as a position-source fault instead. */
    if (hw && (t_now - es->t_move) >= es->stall_mach)
        transport_down(es, "DMA channel stalled past the stall threshold");
}

/* Tell IOAudioFamily every format and rate in es->rates (spec 13.1): what Audio MIDI Setup shows. */
uint32_t add_formats(const engine_state *es) noexcept {
    uint32_t count = 0u;
    for (uint32_t n = 0; n < calc::kPcmFormatCount; ++n) {
        const audio_stream_format f = stream_format(calc::kPcmFormats[n]);
        for (const calc::rate_info &r : calc::kRates) {
            if (!((es->rates[n] >> r.cta_bit) & 1u)) continue;
            const audio_sample_rate hz = {r.hz, 0u};
            kpi_IOAudioStream_addAvailableFormat(
                es->stream, reinterpret_cast<const _IOAudioStreamFormat *>(&f),
                reinterpret_cast<const _IOAudioSampleRate *>(&hz),
                reinterpret_cast<const _IOAudioSampleRate *>(&hz), nullptr, 0u);
            ++count;
        }
    }
    return count;
}

/* What the monitor lists and its video mode has room for, per format, up to the channels there is a buffer
 * for. */
void offered_rates(const engine_state *es, uint32_t (&rates)[calc::kPcmFormatCount]) noexcept {
    for (uint32_t n = 0; n < calc::kPcmFormatCount; ++n) {
        const calc::pcm_format &f = calc::kPcmFormats[n];
        rates[n] = f.channels <= es->channels ? calc::format_rates(hw_sink_caps(), f, hw_unproven()) : 0u;
        for (const calc::rate_info &r : calc::kRates) /* the EDID does not know the mode it is used in */
            if (((rates[n] >> r.cta_bit) & 1u) && !hw_format_fits(f.channels, r.hz))
                rates[n] &= ~(1u << r.cta_bit);
    }
}

/* After a mode change or with another monitor, once the link has settled: offer what fits now. If that no
 * longer has the format in use, the stream pauses and goes on in calc::keep_format()'s choice; without that
 * it would run on in silence. Runs on the work loop, before transport_poll() joins the new link. */
void refresh_formats(engine_state *es) noexcept {
    const uint64_t now = kpi_mach_absolute_time();
    const uint64_t key = hw_sink_key();
    if (key != es->formats_key) {
        es->formats_key = key;
        es->formats_at = now + mach_ms(kSinkSettleMs);
        es->formats_tries = 0u;
        return;
    }
    if (es->formats_at == 0u || now < es->formats_at || hw_unusable() || !hw_link_ready()) return;
    uint32_t rates[calc::kPcmFormatCount];
    offered_rates(es, rates);
    if (hw_sink_key() != key) return; /* changed meanwhile: the next tick starts over */
    es->formats_at = 0u;
    const calc::format_choice next = calc::keep_format(rates, es->format, es->sample_rate_hz);
    bool same = true;
    for (uint32_t n = 0; n < calc::kPcmFormatCount; ++n)
        same = same && rates[n] == es->rates[n];
    if (same || next.hz == 0u) return;

    const bool change = next.format != es->format || next.hz != es->sample_rate_hz;
    const bool resume = change && es->running;
    if (resume) {
        const int32_t rc = kpi_IOAudioEngine_pauseAudioEngine(es->engine_obj);
        if (es->running) {
            const uint32_t delay = calc::retry_delay_ms(es->formats_tries++);
            if (delay != 0u) es->formats_at = now + mach_ms(delay);
            klog("[MALUM-AUDIO] formats not updated: the engine did not pause (0x%x), next try in %u ms\n",
                 rc, delay);
            return;
        }
    }
    kpi_IOAudioEngine_beginConfigurationChange(es->engine_obj);
    for (uint32_t n = 0; n < calc::kPcmFormatCount; ++n)
        es->rates[n] = rates[n];
    kpi_IOAudioStream_clearAvailableFormats(es->stream);
    const uint32_t count = add_formats(es);
    if (change) {
        es->format = next.format;
        es->sample_rate_hz = next.hz;
        const audio_stream_format f = stream_format(calc::kPcmFormats[next.format]);
        const audio_sample_rate hz = {next.hz, 0u};
        kpi_IOAudioEngine_setSampleOffset(es->engine_obj, sample_offset(next.hz));
        (void)kpi_IOAudioStream_hardwareFormatChanged(es->stream,
                                                      reinterpret_cast<const _IOAudioStreamFormat *>(&f));
        (void)kpi_IOAudioEngine_hardwareSampleRateChanged(es->engine_obj,
                                                          reinterpret_cast<const _IOAudioSampleRate *>(&hz));
    }
    kpi_IOAudioEngine_completeConfigurationChange(es->engine_obj);
    const int32_t rc = resume ? kpi_IOAudioEngine_resumeAudioEngine(es->engine_obj) : kIOReturnSuccess;
    klog(
        "[MALUM-AUDIO] new video mode or monitor: %u formats offered, %s %u channels, %u bit, %u Hz (0x%x)\n",
        count, change ? "changed to" : "still", calc::kPcmFormats[es->format].channels,
        calc::kPcmFormats[es->format].bits, es->sample_rate_hz, rc);
    publish_counters(es);
}

/* Without a stream the timer only looks for a new mode. */
void arm_idle_tick(engine_state *es) noexcept {
    if (es->timer) (void)kpi_IOTimerEventSource_setTimeoutMS(es->timer, kPublishPeriodMs);
}

void watchdog_tick(engine_state *es) noexcept {
    refresh_formats(es);
    if (!__atomic_load_n(&es->active, __ATOMIC_ACQUIRE)) {
        arm_idle_tick(es);
        return;
    }
    track_position(es);

    const uint64_t now = kpi_mach_absolute_time();
    if (now - es->t_publish >= mach_ms(kPublishPeriodMs)) {
        es->t_publish = now;
        if (hw_is_up(es)) {
            const uint32_t flags = hw_take_mai_errors();
            es->fifo_error_flags |= flags;
            if (flags != 0u) ++es->fifo_error_checks;
        }
        publish_counters(es);
    }

    /* Spec 13.4 step 6: re-arm. */
    if (kpi_IOTimerEventSource_setTimeoutMS(es->timer, kWatchdogPollMs) != kIOReturnSuccess)
        fault_stop(es, "watchdog timer rearm failure");
}

void watchdog_trampoline(OSObject *owner, IOTimerEventSource *timer) noexcept {
    (void)owner;
    (void)timer;
    if (g_eng) watchdog_tick(g_eng);
}

/* The timer outlives a stop: stopping may run inside the timer's own action, where it cannot be freed. */
void drop_tick_timer(engine_state *es) noexcept {
    if (!es->timer) return;
    kpi_IOTimerEventSource_cancelTimeout(es->timer);
    if (IOWorkLoop *wl = kpi_IOAudioEngine_getWorkLoop(es->engine_obj))
        kpi_IOWorkLoop_removeEventSource(wl, reinterpret_cast<IOEventSource *>(es->timer));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(es->timer));
    es->timer = nullptr;
}

/* Spec 13.4 step 2: lazily create the watchdog timer on the engine work loop. */
int32_t ensure_watchdog(engine_state *es) noexcept {
    if (es->timer) return kIOReturnSuccess;
    IOWorkLoop *wl = kpi_IOAudioEngine_getWorkLoop(es->engine_obj);
    if (!wl) {
        klog("[MALUM-AUDIO] startEngine: no work loop on the engine\n");
        return kNoResourcesReturn; /* 0xe00002be kIOReturnNoResources */
    }
    IOTimerEventSource *timer =
        kpi_IOTimerEventSource_create(0xFFu /* kIOTimerEventSourceOptionsPriorityWorkLoop */,
                                      reinterpret_cast<OSObject *>(es->engine_obj), watchdog_trampoline);
    if (!timer) {
        klog("[MALUM-AUDIO] startEngine: watchdog timer creation failed\n");
        return kIOReturnNoMemory;
    }
    if (kpi_IOWorkLoop_addEventSource(wl, reinterpret_cast<IOEventSource *>(timer)) != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] startEngine: failed to add the watchdog timer to the work loop\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        return kNoResourcesReturn;
    }
    es->timer = timer;
    return kIOReturnSuccess;
}

/* ------------------------------------------------------------------ */
/* IOAudioDevice subclass vtable slots (spec 13.3).                     */
/* ------------------------------------------------------------------ */

void dev_dtor(void *self) noexcept {
    kpi_IOAudioDevice_dtor(self);
    kpi_IOFreeData(self, 0xe0u); /* macOS 27 ARM64 IOAudioDevice instance size (spec 2.3) */
}

const OSMetaClass *dev_get_meta(void *self) noexcept {
    (void)self;
    return g_dev_meta.as_meta();
}

bool dev_init_hardware(void *self, IOService *provider) noexcept {
    if (!kpi_IOAudioDevice_initHardware(self, provider)) return false;
    kpi_IOAudioDevice_setDeviceName(self, hw_sink_name());
    kpi_IOAudioDevice_setManufacturerName(self, "Broadcom");
    kpi_IOAudioDevice_setDeviceModelName(self, g_compat_str ? g_compat_str : "brcm,bcm2712-hdmi");
    kpi_IOAudioDevice_setDeviceTransportType(self, kHdmiTransportFourCc);

    /* Construct the IOAudioEngine subclass instance (spec 2.3 step 5). */
    void *engine = kpi_IOMallocData(0x118u);
    if (!engine) {
        klog("[MALUM-AUDIO] engine construction failed: no memory for the 0x118-byte instance\n");
        return false;
    }
    mem_zero(engine, 0x118u);
    kpi_IOAudioEngine_ctor(engine, g_eng_meta.as_meta());
    install_vptr(engine, g_eng_vtable);
    kpi_OSMetaClass_instanceConstructed(g_eng_meta.as_meta());
    klog("[MALUM-AUDIO] IOAudioEngine instance constructed\n");

    /* Spec 2.3 step 6 / 13.3 step 4: the mandatory init before the engine reaches any
     * other IOKit call. The C2 base ctor does not allocate the IORegistryEntry registry
     * table, leaving the pointer at offset 0x10 null; activateAudioEngine attaches the
     * engine via IOService::attach -> IORegistryEntry::attachToParent, which loads that
     * pointer and dereferences +0x8, so skipping init faults at FAR 0x8 (the round-4
     * panic). On failure: log, drop the creation reference, return false. */
    if (!kpi_IOAudioEngine_init(engine, nullptr)) {
        klog("[MALUM-AUDIO] engine init failed: dropping the creation reference\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(engine));
        return false;
    }

    /* Spec 13.3 step 5: make the engine's driver state reachable from the engine pointer
     * before activation; activateAudioEngine runs the engine's initHardware override
     * synchronously and its overrides resolve state through state_for(). */
    if (g_eng) {
        g_eng->engine_obj = engine;
        g_eng->device_obj = self;
    }

    /* Spec 13.3 steps 6-7: activate. Both outcomes drop the caller's creation reference:
     * on failure the release runs the engine's free and D0 slots; on success the device
     * has retained the engine and this drops the local reference. */
    const int32_t act =
        kpi_IOAudioDevice_activateAudioEngine(self, reinterpret_cast<IOAudioEngine *>(engine));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(engine));
    if (act != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] activateAudioEngine failed: 0x%x\n", act);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* IOAudioEngine subclass vtable slots (spec 13.3).                     */
/* ------------------------------------------------------------------ */

void eng_dtor(void *self) noexcept {
    kpi_IOAudioEngine_dtor(self);
    kpi_IOFreeData(self, 0x118u); /* macOS 27 ARM64 IOAudioEngine instance size (spec 2.3) */
    /* Spec 3.5: the engine_state block is driver-persistent state and is deliberately NOT
     * freed here. An engine destroyed after a failed init or activateAudioEngine must not
     * free or invalidate shared driver state while engine_register_device()'s back-out or
     * teardown path still uses it; the block lives for the one-shot driver's lifetime. */
}

const OSMetaClass *eng_get_meta(void *self) noexcept {
    (void)self;
    return g_eng_meta.as_meta();
}

void eng_stop(void *self, IOService *provider) noexcept {
    engine_state *es = state_for(self);
    if (es) drop_tick_timer(es);
    kpi_IOAudioEngine_stop(self, provider);
}

void eng_free(void *self) noexcept {
    engine_state *es = state_for(self);
    if (es) drop_tick_timer(es);
    kpi_IOAudioEngine_free(self);
    /* Release the PCM buffer only AFTER IOAudioEngine_free, so IOAudioFamily releases the
     * IOAudioStream before its sample buffer disappears (spec 13.3). */
    if (es && es->pcm_desc) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(es->pcm_desc));
        es->pcm_desc = nullptr;
        es->pcm_va = nullptr;
    }
}

/* ------------------------------------------------------------------ */
/* Spec 13.9: software volume / mute value-change handlers. IOAudioFamily */
/* invokes both serialized on the engine's IOWorkLoop; the clip override  */
/* may run concurrently on another thread, hence the single atomic state   */
/* word published here with RELEASE (spec 13.9 concurrency rule).         */
/* ------------------------------------------------------------------ */

int32_t volume_change_handler(OSObject *target, IOAudioControl *control, int32_t oldValue,
                              int32_t newValue) noexcept {
    (void)control;
    engine_state *es = state_for(target);
    if (!es) return kIOReturnError;
    if (newValue < 0 || newValue > 176) return kIOReturnBadArgument; /* reject without changing state */
    const uint32_t g = calc::volume_gain(static_cast<uint32_t>(newValue));
    uint32_t word = __atomic_load_n(&es->gain_mute_word, __ATOMIC_RELAXED);
    word = (word & 0x80000000u) | g; /* keep the mute bit, replace the gain field */
    __atomic_store_n(&es->gain_mute_word, word, __ATOMIC_RELEASE);
    if (es->volume_log_count < kControlLogCap) {
        es->volume_log_count++;
        klog("[MALUM-AUDIO] volume change %d -> %d (Q0.16 gain %u)\n", oldValue, newValue, g);
    }
    publish_counters(es);
    return kIOReturnSuccess;
}

int32_t mute_change_handler(OSObject *target, IOAudioControl *control, int32_t oldValue,
                            int32_t newValue) noexcept {
    (void)control;
    engine_state *es = state_for(target);
    if (!es) return kIOReturnError;
    if (newValue != 0 && newValue != 1) return kIOReturnBadArgument; /* reject without changing state */
    uint32_t word = __atomic_load_n(&es->gain_mute_word, __ATOMIC_RELAXED);
    word = (word & 0x1FFFFu) | ((newValue != 0) ? 0x80000000u : 0u); /* keep the gain */
    __atomic_store_n(&es->gain_mute_word, word, __ATOMIC_RELEASE);
    if (es->mute_log_count < kControlLogCap) {
        es->mute_log_count++;
        klog("[MALUM-AUDIO] mute change %d -> %d (%s)\n", oldValue, newValue,
             newValue != 0 ? "muted" : "unmuted");
    }
    publish_counters(es);
    return kIOReturnSuccess;
}

/* Tell macOS which speaker each channel is for (IOAudioDefines.h, labels of IOAudioTypes.h). */
void publish_layout(void *self, uint32_t channels) noexcept {
    static constexpr uint8_t kLabels[calc::kMaxChannels] = {1u, 2u, 3u, 4u, 5u, 6u, 33u, 34u};
    OSObject *list = kpi_OSArray_withCapacity(channels);
    for (uint32_t c = 0u; list && c < channels; ++c)
        if (OSObject *label = kpi_OSNumber_withNumber(kLabels[c], 32u)) {
            (void)kpi_OSArray_setObject(list, label);
            kpi_OSObject_release(label);
        }
    if (!list) return;
    (void)kpi_IORegistryEntry_setPropObj(self, "IOAudioEngineOutputChannelLayout", list);
    kpi_OSObject_release(list);
}

bool eng_init_hardware(void *self, IOService *provider) noexcept {
    engine_state *es = state_for(self);
    if (!es) return false;
    if (!kpi_IOAudioEngine_initHardware(self, provider)) return false;
    klog("[MALUM-AUDIO] engine initHardware: rate %u Hz, buffer %u frames, offset %u frames\n",
         es->sample_rate_hz, kRingFrames, sample_offset(es->sample_rate_hz));

    kpi_IOAudioEngine_setDescription(self, hw_sink_name());
    const audio_sample_rate rate = {es->sample_rate_hz, 0u};
    kpi_IOAudioEngine_setSampleRate(self, reinterpret_cast<const _IOAudioSampleRate *>(&rate));
    kpi_IOAudioEngine_setNumSampleFramesPerBuffer(self, kRingFrames);
    kpi_IOAudioEngine_setSampleOffset(self, sample_offset(es->sample_rate_hz));
    if (es->channels > 2u) publish_layout(self, es->channels);

    /* Page-aligned PCM buffer, large enough for every format this monitor can be offered in any mode */
    es->pcm_bytes = kRingFrames * es->channels * 4u;
    IOBufferMemoryDescriptor *buf =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, es->pcm_bytes, kHostPageSize);
    if (!buf) {
        klog("[MALUM-AUDIO] engine initHardware: PCM buffer allocation failed\n");
        return false;
    }
    es->pcm_desc = buf;
    es->pcm_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf);
    if (!es->pcm_va) {
        klog("[MALUM-AUDIO] engine initHardware: PCM buffer virtual address unavailable\n");
        return false;
    }
    mem_zero(es->pcm_va, es->pcm_bytes);

    /* Output stream: direction 0, starting channel ID 1, name = sink name (spec 13.1). */
    IOAudioStream *stream = kpi_IOAudioStream_alloc(&kpi_gMetaClass_IOAudioStream);
    if (!stream) {
        klog("[MALUM-AUDIO] engine initHardware: IOAudioStream allocation failed\n");
        return false;
    }
    es->stream = stream;
    if (!kpi_IOAudioStream_initWithAudioEngine(stream, reinterpret_cast<IOAudioEngine *>(self), 0u, 1u,
                                               hw_sink_name(), nullptr)) {
        klog("[MALUM-AUDIO] engine initHardware: IOAudioStream init failed\n");
        return false;
    }
    kpi_IOAudioStream_setSampleBuffer(stream, es->pcm_va, es->pcm_bytes);

    const uint32_t advertised = add_formats(es);
    /* Set the initial format without calling format-change callbacks (spec 13.1). */
    const audio_stream_format initial = stream_format(calc::kPcmFormats[es->format]);
    kpi_IOAudioStream_setFormat(stream, reinterpret_cast<const _IOAudioStreamFormat *>(&initial), false);

    if (kpi_IOAudioEngine_addAudioStream(self, stream) != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] engine initHardware: addAudioStream failed\n");
        return false;
    }
    klog("[MALUM-AUDIO] IOAudioStream attached: %u formats offered, starting with %u channels, %u bit, %u "
         "Hz\n",
         advertised, initial.channel_count, initial.bit_depth, es->sample_rate_hz);

    /* Spec 13.9: master software output volume and mute controls. Initialize the
     * driver's gain/mute state word to the start volume / unmuted BEFORE creating the
     * controls. The start volume only counts until macOS puts back the one it has saved for this device
     * UID, which it does at every boot once the user has set one. Neither creation nor attachment is fatal: log and continue with the
     * remaining defaults. Per control, in order: create (nullptr = log + skip),
     * register the value-change handler with the engine instance as target, attach
     * via addDefaultAudioControl (log non-success return code), then unconditionally
     * drop the caller's creation reference (on success the engine retains the
     * control; on failure the release disposes of the orphan). */
    const uint32_t start_gain = calc::volume_gain(calc::kStartVolume);
    __atomic_store_n(&es->gain_mute_word, start_gain, __ATOMIC_RELEASE);
    es->applied_gain = start_gain;

    IOAudioControl *vol = kpi_IOAudioLevelControl_createVolumeControl(
        static_cast<int32_t>(calc::kStartVolume) /* initialValue */, 0 /* minValue: silent */,
        176 /* maxValue: unity */, -4340226 /* minDB: -66.2266 dB in IOFixed 16.16 */, 0 /* maxDB: 0.0 dB */,
        0u /* channelID: all */, "All", 0u /* cntrlID: volume */, 0x6F757470u /* 'outp' */);
    if (!vol) {
        klog("[MALUM-AUDIO] engine initHardware: volume control creation failed "
             "(continuing at full scale)\n");
        __atomic_store_n(&es->gain_mute_word, 65536u, __ATOMIC_RELEASE);
    } else {
        kpi_IOAudioControl_setValueChangeHandler(vol, volume_change_handler,
                                                 reinterpret_cast<OSObject *>(self));
        const int32_t arc = kpi_IOAudioEngine_addDefaultAudioControl(self, vol);
        if (arc != kIOReturnSuccess)
            klog("[MALUM-AUDIO] engine initHardware: volume control attachment failed: 0x%x\n", arc);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(vol));
    }

    IOAudioControl *mute =
        kpi_IOAudioToggleControl_createMuteControl(false /* initialValue: unmuted */, 0u /* channelID: all */,
                                                   "All", 1u /* cntrlID: mute */, 0x6F757470u /* 'outp' */);
    if (!mute) {
        klog("[MALUM-AUDIO] engine initHardware: mute control creation failed "
             "(continuing unmuted)\n");
    } else {
        kpi_IOAudioControl_setValueChangeHandler(mute, mute_change_handler,
                                                 reinterpret_cast<OSObject *>(self));
        const int32_t arc = kpi_IOAudioEngine_addDefaultAudioControl(self, mute);
        if (arc != kIOReturnSuccess)
            klog("[MALUM-AUDIO] engine initHardware: mute control attachment failed: 0x%x\n", arc);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mute));
    }
    publish_counters(es);
    /* from here on it looks for mode changes; if it cannot be had now, the first start tries again */
    if (ensure_watchdog(es) == kIOReturnSuccess) arm_idle_tick(es);
    return true;
}

uint32_t eng_current_frame(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return 0u;
    /* Spec 13.3: lock-free atomic loads only (this override may run concurrently on
     * any thread, including real-time CoreAudio threads); never writes L, never calls
     * takeTimeStamp, never touches watchdog state. */
    const uint32_t last = __atomic_load_n(&es->last_polled_frame, __ATOMIC_ACQUIRE);
    uint32_t k = 0;
    uint64_t a = 0;
    uint32_t len_rem = 0;
    const bool live =
        __atomic_load_n(&es->active, __ATOMIC_ACQUIRE) && hw_is_up(es) && hw_dma_frame_index(k, a, len_rem);
    return calc::select_current_frame(last, k, live, kRingFrames);
}

bool eng_hi_res(void *self) noexcept {
    (void)self;
    return false; /* no high-resolution interval reporting (spec 13.3) */
}

int32_t eng_start_client(void *self, IOAudioEngineUserClient *client) noexcept {
    engine_state *es = state_for(self);
    if (es) {
        klog("[MALUM-AUDIO] startClient: engine state %u, device power state %u, pending power state "
             "%u\n",
             kpi_IOAudioEngine_getState(self),
             es->device_obj ? kpi_IOAudioDevice_getPowerState(es->device_obj) : 0u,
             es->device_obj ? kpi_IOAudioDevice_getPendingPowerState(es->device_obj) : 0u);
    }
    const int32_t rc = kpi_IOAudioEngine_startClient(self, client);
    klog("[MALUM-AUDIO] startClient: returned 0x%x\n", rc);
    return rc;
}

int32_t eng_increment_clients(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    /* Spec 13.6: after a watchdog fault while clients remain connected, IOAudioFamily will
     * not restart the engine unless the post-fault flag drives it here. */
    if (es->post_fault_restart && kpi_IOAudioEngine_getState(self) != 0u)
        return kOfflineReturn; /* 0xe00002d7 */
    const int32_t r = kpi_IOAudioEngine_incrementActiveUserClients(self);
    if (r == kIOReturnSuccess && es->post_fault_restart) {
        const int32_t r2 = kpi_IOAudioEngine_startAudioEngine(self);
        if (r2 != kIOReturnSuccess) {
            kpi_IOAudioEngine_decrementActiveUserClients(self); /* roll back */
            klog("[MALUM-AUDIO] post-fault restart failed: 0x%x\n", r2);
            return r2;
        }
        es->post_fault_restart = false;
        klog("[MALUM-AUDIO] post-fault restart succeeded\n");
    }
    return r;
}

int32_t eng_start_engine(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    if (es->running) return kIOReturnBusy; /* spec 13.4 step 1 */
    const int32_t timer_rc = ensure_watchdog(es);
    if (timer_rc != kIOReturnSuccess) return timer_rc;

    /* Spec 13.4 step 3: reset the loop tracking and zero the PCM buffer. L is
     * published atomically with release ordering so a concurrent
     * getCurrentSampleFrame never sees a stale wrapped position. */
    __atomic_store_n(&es->last_polled_frame, 0u, __ATOMIC_RELEASE);
    es->consumed_frames = 0u; /* U */
    es->counted_wraps = 0u;
    es->rejected_steps = 0u;
    es->max_backward = 0u;
    es->backward_log_count = 0u;
    es->late_ticks = 0u;
    es->late_log_count = 0u;
    transport_reset_tracking(es);
    es->fifo_error_checks = 0u;
    es->fifo_error_flags = 0u;
    es->clips = calc::clip_stats{};
    es->sent_hash = calc::kSentHashStart;
    es->sent_frames = 0u;
    es->exact_writes = 0u;
    es->dither_writes = 0u;
    es->ring_mismatch = 0u;
    es->retry_count = 0u;
    es->last_fault = nullptr;
    if (es->pcm_va) mem_zero(es->pcm_va, es->pcm_bytes);

    hw_set_format(calc::kPcmFormats[es->format]);

    /* Spec 10.3: silence with valid preambles, channel status and parity for this rate. From here on clip
     * and erase keep the ring valid, also while the transport is down. */
    hw_ring_write_silence(0u, kRingFrames, current_fs_code(es));
    platform::dsb_sy();
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(kWatchdogStallMs) * 1000000ULL, &es->stall_mach);

    /* Spec 13.4 step 4: start the hardware. Without a usable link the stream starts on the software clock
     * and joins the HDMI transport when there is one: an app must not fail because the TV is off. */
    const bool up = transport_up(es, false);

    /* Spec 13.4 step 5: initial loop-0 anchor timestamp. Sample t_start, hand its
     * address to takeTimeStamp with the loop-count increment disabled, then t_start
     * becomes t_prev (the first previous loop timestamp), t_L, the raw-motion
     * reference t_move the stall timer runs from, and the stream-start t_0. */
    /* Frame 0 was read when the DMA was let go, not now: the log lines in between take some 10 ms on a
     * serial console, and an anchor that late made the first loop look short by that much. */
    uint64_t t_start = up ? hw_get_stream_info().kick_time : kpi_mach_absolute_time();
    kpi_IOAudioEngine_takeTimeStamp(self, false, &t_start);
    es->t_prev = t_start;
    es->t_L = t_start;
    es->t_move = kpi_mach_absolute_time();
    es->t_stream_start = t_start;
    es->t_publish = t_start;
    es->soft_frame = 0u;
    es->soft_time = t_start;

    /* Spec 13.4 step 6: arm the watchdog for the poll period. Without it nothing would report loops: stop
     * the hardware and hand the timer's own error to the caller. */
    const int32_t armed = kpi_IOTimerEventSource_setTimeoutMS(es->timer, kWatchdogPollMs);
    if (armed != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] startEngine: the watchdog timer could not be armed (0x%x)\n", armed);
        __atomic_store_n(&es->hw_up, false, __ATOMIC_RELEASE);
        (void)hw_stop_stream();
        return armed;
    }

    /* Spec 13.4 step 7: mark running, clear post-fault restart, publish active state. */
    es->running = true;
    ++es->starts;
    es->post_fault_restart = false;
    __atomic_store_n(&es->active, true, __ATOMIC_RELEASE);
    klog("[MALUM-AUDIO] startEngine: stream active at %u Hz on %s, watchdog poll %u ms, stall %u ms\n",
         es->sample_rate_hz, up ? "HDMI" : "the software clock", kWatchdogPollMs, kWatchdogStallMs);
    publish_counters(es);
    return kIOReturnSuccess;
}

int32_t eng_stop_engine(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE); /* spec 13.4 step 1 */
    if (es->timer) kpi_IOTimerEventSource_cancelTimeout(es->timer);
    __atomic_store_n(&es->hw_up, false, __ATOMIC_RELEASE);
    /* A stuck channel is remembered by the hardware side; the engine itself has stopped. */
    (void)hw_stop_stream();
    publish_counters(es); /* while `running` still holds, so the last run's length stays readable */
    es->running = false;
    (void)kpi_IORegistryEntry_setPropStr(self, "MalumAudioTransport", "stopped");
    if (es->formats_tries != 0u) es->formats_at = 1u; /* no pause needed any more: the next tick does it */
    arm_idle_tick(es);
    return kIOReturnSuccess;
}

/* Spec 13.8: performFormatChange occupies two vtable slots. The standard slot
 * (kSlotAudioFormat) receives (IOAudioStream*, format, rate); the extended slot
 * (kSlotAudioFormatExtended) inserts a format-extension pointer between the
 * format and the rate. This driver validates the format/rate pair itself (spec
 * 13.7) and neither the stream pointer nor the extension carries anything the
 * driver needs, so both overrides share one body and the unused parameters are
 * silenced with (void) casts (-Wextra implies -Wunused-parameter). */
int32_t format_change(void *self, const _IOAudioStreamFormat *format,
                      const _IOAudioSampleRate *rate) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    /* Either may be missing, which leaves it as it is; the pair has to be one we offered. */
    uint32_t wanted = es->format, hz = es->sample_rate_hz;
    if (format) {
        const auto *f = reinterpret_cast<const audio_stream_format *>(format);
        for (wanted = 0u; wanted < calc::kPcmFormatCount; ++wanted)
            if (formats_match(*f, stream_format(calc::kPcmFormats[wanted]))) break;
        if (wanted == calc::kPcmFormatCount) {
            klog("[MALUM-AUDIO] format rejected: %u channels, %u bit in %u\n", f->channel_count, f->bit_depth,
                 f->bit_width);
            return kIOReturnUnsupported;
        }
    }
    if (rate) {
        const auto *r = reinterpret_cast<const audio_sample_rate *>(rate);
        hz = r->fraction == 0u ? r->whole_hz : 0u;
    }
    if (!calc::rate_in_mask(es->rates[wanted], hz)) {
        klog("[MALUM-AUDIO] rate rejected: %u Hz (offered 0x%02x)\n", hz, es->rates[wanted]);
        return kIOReturnUnsupported;
    }
    if (hz == es->sample_rate_hz && wanted == es->format) return kIOReturnSuccess;
    if (es->running) return kIOReturnBusy; /* spec 13.7: not while the engine runs */
    if (!hw_format_fits(calc::kPcmFormats[wanted].channels, hz)) {
        klog("[MALUM-AUDIO] rate rejected: the display mode has no room for %u channels at %u Hz\n",
             calc::kPcmFormats[wanted].channels, hz);
        return kIOReturnUnsupported;
    }
    es->sample_rate_hz = hz;
    es->format = wanted;
    kpi_IOAudioEngine_setSampleOffset(self, sample_offset(hz));
    klog("[MALUM-AUDIO] format now %u channels, %u bit, %u Hz\n", calc::kPcmFormats[wanted].channels,
         calc::kPcmFormats[wanted].bits, hz);
    publish_counters(es);
    return kIOReturnSuccess;
}

int32_t eng_format(void *self, IOAudioStream *stream, const _IOAudioStreamFormat *format,
                   const _IOAudioSampleRate *rate) noexcept {
    (void)stream;
    return format_change(self, format, rate);
}

int32_t eng_format_extended(void *self, IOAudioStream *stream, const _IOAudioStreamFormat *format,
                            const void *extension, const _IOAudioSampleRate *rate) noexcept {
    (void)stream;
    (void)extension;
    return format_change(self, format, rate);
}

/* Clip and erase share the XNU IOAudioEngine argument shape (spec 13.8, slots
 * kSlotAudioClip / kSlotAudioErase): (mixBuf, sampleBuf, firstSampleFrame,
 * numSampleFrames, format, stream). */
int32_t eng_clip(void *self, const void *mix_buf, void *sample_buf, uint32_t first_sample_frame,
                 uint32_t num_sample_frames, const _IOAudioStreamFormat *format,
                 IOAudioStream *stream) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    /* Spec 13.5 validation. */
    if (!mix_buf || !sample_buf || sample_buf != es->pcm_va || stream != es->stream || !format ||
        first_sample_frame >= kRingFrames || num_sample_frames > kRingFrames - first_sample_frame)
        return kIOReturnBadArgument;
    const audio_stream_format *f = reinterpret_cast<const audio_stream_format *>(format);
    const calc::pcm_format &pf = calc::kPcmFormats[es->format];
    if (!formats_match(*f, stream_format(pf))) return kIOReturnBadArgument;
    volatile uint64_t *ring = hw_ring_base();
    if (!ring) return kIOReturnError;
    const uint8_t fs_code = current_fs_code(es);

    /* Spec 13.9: load the atomic gain-and-mute word ONCE per clip call (ACQUIRE) so no
     * call sees a torn gain/mute state. Bits [16:0] the unmuted Q0.16 gain, bit [31]
     * the mute bit; a muted word yields effective gain 0. */
    const uint32_t gwm = __atomic_load_n(&es->gain_mute_word, __ATOMIC_ACQUIRE);
    const uint32_t g_target = (gwm >> 31) ? 0u : (gwm & 0x1FFFFu);
    const uint32_t g_from = es->applied_gain;
    const uint32_t ramp = num_sample_frames < kGainRampFrames ? num_sample_frames : kGainRampFrames;

    /* Underrun accounting against the live DMA position. */
    uint32_t dma_frame = 0u, dma_len = 0u;
    uint64_t dma_addr = 0u;
    if (hw_is_up(es) && hw_dma_frame_index(dma_frame, dma_addr, dma_len)) {
        uint64_t since_ns = 0;
        kpi_absolutetime_to_nanoseconds(kpi_mach_absolute_time() - es->t_stream_start, &since_ns);
        calc::clip_note(es->clips, static_cast<uint32_t>(since_ns / 1000000u), dma_frame, first_sample_frame,
                        kRingFrames);
    }

    /* Volume, dither and rounding (calc::convert_mix). The PCM buffer and the DMA ring get the same samples;
     * the ring gets them as subframes, valid also for silence (spec 10.2), in the order of HDMI. */
    const uint32_t channels = pf.channels, pairs = channels / 2u;
    auto *pcm16 = static_cast<int16_t *>(sample_buf) + channels * first_sample_frame;
    auto *pcm32 = static_cast<int32_t *>(sample_buf) + channels * first_sample_frame;
    const bool wide = pf.container == 32u; /* sample at the top of the container */
    const int32_t to_slot = 1 << (24u - pf.bits);
    volatile uint64_t *at = ring + pairs * first_sample_frame;
    uint64_t last_word = 0u;
    uint32_t sent = 0u;
    const calc::mix_kind kind = calc::convert_mix(
        static_cast<const calc::mix_word *>(mix_buf) + channels * first_sample_frame, num_sample_frames,
        channels, pf.bits, g_from, g_target, ramp, es->dither_state,
        [&](uint32_t i, const int32_t *out) noexcept {
            const uint32_t fidx = first_sample_frame + i;
            int32_t any = 0;
            for (uint32_t c = 0u; c < channels; c += 2u) {
                const int32_t a = out[c] * to_slot, b = out[c + 1u] * to_slot;
                if (wide) {
                    *pcm32++ = a * 256;
                    *pcm32++ = b * 256;
                } else {
                    *pcm16++ = static_cast<int16_t>(out[c]);
                    *pcm16++ = static_cast<int16_t>(out[c + 1u]);
                }
                any |= a | b;
                const int32_t s0 = out[calc::channel_in_slot(c, channels)] * to_slot;
                const int32_t s1 = out[calc::channel_in_slot(c + 1u, channels)] * to_slot;
                last_word = calc::subframe_word(s0, fidx, c, fs_code, pf.bits) |
                            static_cast<uint64_t>(calc::subframe_word(s1, fidx, c + 1u, fs_code, pf.bits))
                                << 32;
                *at++ = last_word;
            }
            if (any != 0) ++sent;
        });
    const auto count = [](uint32_t &field) noexcept {
        __atomic_store_n(&field, field + 1u, __ATOMIC_RELAXED);
    };
    if (kind == calc::mix_kind::exact) count(es->exact_writes);
    if (kind == calc::mix_kind::rounded) count(es->dither_writes);
    if (num_sample_frames != 0u) es->applied_gain = g_target;
    platform::dsb_sy(); /* one barrier after the loop (spec 13.5) */
    /* At least the last pair is read back from the memory the DMA reads. Of writes that passed unchanged all of
     * it is, for the checksum that `malum-audio-probe exact` compares with the samples it played. */
    if (num_sample_frames != 0u && at[-1] != last_word) count(es->ring_mismatch);
    if (kind == calc::mix_kind::exact) {
        uint64_t hash = es->sent_hash;
        for (const volatile uint64_t *p = ring + pairs * first_sample_frame; p != at; ++p) {
            const uint64_t w = *p;
            const int32_t s0 = calc::slot_of(static_cast<uint32_t>(w)),
                          s1 = calc::slot_of(static_cast<uint32_t>(w >> 32));
            const bool swapped = channels > 2u && static_cast<uint32_t>(p - ring) % pairs == 1u;
            hash = swapped ? calc::sent_hash(hash, s1, s0) : calc::sent_hash(hash, s0, s1);
        }
        __atomic_store_n(&es->sent_hash, hash, __ATOMIC_RELAXED);
        __atomic_store_n(&es->sent_frames, es->sent_frames + sent, __ATOMIC_RELAXED);
    }
    return kIOReturnSuccess;
}

int32_t eng_erase(void *self, const void *mix_buf, void *sample_buf, uint32_t first_sample_frame,
                  uint32_t num_sample_frames, const _IOAudioStreamFormat *format,
                  IOAudioStream *stream) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    const int32_t rc = kpi_IOAudioEngine_eraseOutputSamples(self, mix_buf, sample_buf, first_sample_frame,
                                                            num_sample_frames, format, stream);
    if (rc != kIOReturnSuccess) return rc;
    /* Write IEC 60958 silence frames into the corresponding DMA ring range (spec 13.3). */
    hw_ring_write_silence(first_sample_frame, num_sample_frames, current_fs_code(es));
    platform::dsb_sy();
    return rc;
}

} // namespace

/* ------------------------------------------------------------------ */
/* Spec 3.5 / 2.3 / 13: build and publish the IOAudioDevice.            */
/* ------------------------------------------------------------------ */

bool engine_register_device(const char *compatible) noexcept {
    g_compat_str = compatible;

    /* Spec 2.3 step 1: load com.apple.iokit.IOAudioFamily and verify it returns 0. */
    const int kext_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    klog("[MALUM-AUDIO] IOAudioFamily load returned %d\n", kext_rc);
    if (kext_rc != 0) return false;

    /* Spec 2.3 step 2: verify runtime class instance sizes against macOS 27 ARM64. */
    const uint32_t dev_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice);
    const uint32_t eng_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine);
    const uint32_t strm_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream);
    klog("[MALUM-AUDIO] class sizes: IOAudioDevice=0x%x IOAudioEngine=0x%x IOAudioStream=0x%x\n", dev_size,
         eng_size, strm_size);
    if (dev_size != 0xe0u || eng_size != 0x118u || strm_size != 0x150u) {
        klog("[MALUM-AUDIO] unexpected IOAudioFamily class sizes; aborting registration\n");
        return false;
    }

    /* Spec 2.3 step 3: bracket subclass metaclass registration. */
    void *load_handle = kpi_OSMetaClass_preModLoad("com.apple.iokit.IOAudioFamily");
    if (!load_handle) {
        klog("[MALUM-AUDIO] preModLoad failed\n");
        return false;
    }
    const bool meta_ok =
        g_dev_meta.init("MalumHdmiAudioDevice", &kpi_gMetaClass_IOAudioDevice, 0xe0u, null_alloc_factory) &&
        g_eng_meta.init("MalumHdmiAudioEngine", &kpi_gMetaClass_IOAudioEngine, 0x118u, null_alloc_factory);
    kpi_OSMetaClass_postModLoad(load_handle);
    if (!meta_ok) {
        klog("[MALUM-AUDIO] subclass metaclass registration failed\n");
        return false;
    }

    /* Spec 2.3 step 4: clone the base vtables and override the required slots. */
    g_dev_vtable = clone_vtable(kpi_vtable_IOAudioDevice, kpi::kVtableSlotsIOAudioDevice);
    g_eng_vtable = clone_vtable(kpi_vtable_IOAudioEngine, kpi::kVtableSlotsIOAudioEngine);
    if (!g_dev_vtable || !g_eng_vtable) {
        klog("[MALUM-AUDIO] vtable clone allocation failed\n");
        return false;
    }
    /* both lists by slot number */
    set_vslot(g_dev_vtable, kpi::kSlotDtorD0, dev_dtor);
    set_vslot(g_dev_vtable, kpi::kSlotGetMetaClass, dev_get_meta);
    set_vslot(g_dev_vtable, kpi::kSlotAudioDeviceInitHardware, dev_init_hardware);
    set_vslot(g_eng_vtable, kpi::kSlotDtorD0, eng_dtor);
    set_vslot(g_eng_vtable, kpi::kSlotGetMetaClass, eng_get_meta);
    set_vslot(g_eng_vtable, kpi::kSlotFree, eng_free);
    set_vslot(g_eng_vtable, kpi::kSlotStop, eng_stop);
    set_vslot(g_eng_vtable, kpi::kSlotAudioFormatExtended, eng_format_extended);
    set_vslot(g_eng_vtable, kpi::kSlotAudioErase, eng_erase);
    set_vslot(g_eng_vtable, kpi::kSlotAudioEngineInitHardware, eng_init_hardware);
    set_vslot(g_eng_vtable, kpi::kSlotAudioCurrentFrame, eng_current_frame);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStartEngine, eng_start_engine);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStopEngine, eng_stop_engine);
    set_vslot(g_eng_vtable, kpi::kSlotAudioClip, eng_clip);
    set_vslot(g_eng_vtable, kpi::kSlotAudioFormat, eng_format);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStartClient, eng_start_client);
    set_vslot(g_eng_vtable, kpi::kSlotAudioIncrementClients, eng_increment_clients);
    set_vslot(g_eng_vtable, kpi::kSlotAudioHiRes, eng_hi_res);
    klog("[MALUM-AUDIO] IOAudioDevice/IOAudioEngine vtables patched (%u / %u slots)\n",
         kpi::kVtableSlotsIOAudioDevice, kpi::kVtableSlotsIOAudioEngine);

    /* Engine control block (the IOAudioEngine instance itself is fixed-size). */
    auto *es = static_cast<engine_state *>(kpi_IOMallocData(sizeof(engine_state)));
    if (!es) {
        klog("[MALUM-AUDIO] engine control block allocation failed\n");
        return false;
    }
    mem_zero(es, sizeof(engine_state));
    es->dither_state = calc::kDitherSeed;
    for (uint32_t n = 0; n < calc::kPcmFormatCount; ++n) {
        const calc::pcm_format &f = calc::kPcmFormats[n];
        if (f.channels <= hw_max_channels() && calc::format_rates(hw_sink_caps(), f, hw_unproven()) != 0u)
            es->channels = f.channels; /* the table goes up; another mode may have room for them */
    }
    offered_rates(es, es->rates);
    const calc::format_choice first = calc::keep_format(es->rates, 0u, 0u);
    es->format = first.format;
    es->sample_rate_hz = first.hz;
    if (es->sample_rate_hz == 0u) {
        klog("[MALUM-AUDIO] engine control block: sink advertises no LPCM rate\n");
        return false;
    }
    g_eng = es;

    /* Spec 3.5: obtain IOResources, construct/initialize/attach/start/publish. */
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) {
        klog("[MALUM-AUDIO] IOResources unavailable\n");
        return false;
    }
    /* Typed from the start: kpi_IOService_attach/detach/registerService take
     * IOService*, while the ctor/init/start KPIs take void* and accept this
     * pointer unchanged (implicit conversion). */
    IOService *device = reinterpret_cast<IOService *>(kpi_IOMallocData(0xe0u));
    if (!device) {
        klog("[MALUM-AUDIO] IOAudioDevice instance allocation failed\n");
        return false;
    }
    mem_zero(device, 0xe0u);
    es->device_obj = device;

    bool ok = true;
    bool attached = false;
    kpi_IOAudioDevice_ctor(device, g_dev_meta.as_meta());
    install_vptr(device, g_dev_vtable);
    kpi_OSMetaClass_instanceConstructed(g_dev_meta.as_meta());
    if (!kpi_IOAudioDevice_init(device, nullptr)) {
        klog("[MALUM-AUDIO] IOAudioDevice init failed\n");
        ok = false;
    } else if (!kpi_IOService_attach(device, resources)) {
        klog("[MALUM-AUDIO] IOAudioDevice attach to IOResources failed\n");
        ok = false;
    } else {
        attached = true;
        kpi_IORegistryEntry_setName(device, "MalumHdmiAudioDevice", kpi_gIOServicePlane);
        kpi_IORegistryEntry_setPropStr(device, "compatible", compatible ? compatible : "brcm,bcm2712-hdmi");
        if (!kpi_IOAudioDevice_start(device, resources)) {
            klog("[MALUM-AUDIO] IOAudioDevice start failed\n");
            ok = false;
        } else {
            kpi_IOService_registerService(device, 0u);
            klog("[MALUM-AUDIO] IOAudioDevice registered: compatible \"%s\", sink \"%s\"\n",
                 compatible ? compatible : "?", hw_sink_name());
        }
    }

    if (!ok) {
        if (attached) kpi_IOService_detach(device, resources);
        /* Spec 3.5: the device completed its base ctor and holds one creation reference,
         * so dispose only via kpi_OSObject_release, which runs the free and D0 slots
         * (dev_dtor frees the 0xe0 storage). Freeing the storage directly would skip
         * free() and leak or dangle whatever init/start created. */
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(device));
        es->device_obj = nullptr; /* es is driver-persistent: still valid here (spec 3.5) */
    }
    return ok;
}

} // namespace malum::hdmi_audio