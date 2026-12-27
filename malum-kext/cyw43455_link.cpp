/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "cyw43455_link.hpp"
#include "wifi_tx_rings.hpp"
#include "cyw43455_station.hpp"

namespace malum::wifi_native {
using sdio::Direction;
namespace {
constexpr uint32_t kIntStatus = 0x20;
constexpr uint32_t kToBackplaneMailbox = 0x40;
constexpr uint32_t kToHostData = 0x4c;
constexpr uint32_t kFrameIndication = 1u << 6;
constexpr uint32_t kMailboxIndication = 1u << 7;
constexpr uint32_t kHostInterrupts = 0xf0u | (1u << 29);
constexpr uint32_t kSdpcmVersion = 4;
constexpr unsigned kFramesPerPass = 64;

uint64_t probe_usec() noexcept {
    return now_usec();
}
} // namespace

[[gnu::cold, clang::minsize]] bool ControlLink::poll(uint32_t &signals, uint32_t &mailbox) noexcept {
    mailbox = 0;
    // Ported from Pectin (github.com/Cosmo/pectin, 0a64020a) by Cosmo; MIT license.
    // The firmware reports a halt once. Any command can read the report, but only service() ends the link.
    if (halted_) return false;
    if (!bus_.read32(core_ + kIntStatus, signals)) return false;
    const uint32_t ack = signals & (kHostInterrupts & ~(1u << 4)); // Flow-control state is read-only.
    if (ack && !bus_.write32(core_ + kIntStatus, ack)) return false;
    global_flow_ = (signals & (1u << 4)) != 0;
    drain_ = drain_ || (signals & kFrameIndication);
    if ((signals & kMailboxIndication) &&
        (!bus_.read32(core_ + kToHostData, mailbox) || !bus_.write32(core_ + kToBackplaneMailbox, 2)))
        return false;
    if (!(mailbox & 0x10u)) return true;
    halted_ = true;
    klog("[MALUM-WIFI-NATIVE] firmware halted (mailbox=%08x)\n", mailbox);
    return false;
}

[[gnu::cold, clang::minsize]] bool ControlLink::ready(uint32_t core) noexcept {
    core_ = core;
    rx_ = static_cast<uint8_t *>(kpi_IOMallocData(kControlRxMaximum));
    control_tx_ = static_cast<uint8_t *>(kpi_IOMallocData(kControlFrameMax));
    if (!rx_ || !control_tx_) return false;
    const auto start = probe_usec();
    do {
        uint32_t signals = 0, mailbox = 0;
        if (!poll(signals, mailbox)) return false;
        if (mailbox & 0x0au) {
            const unsigned version = (mailbox >> 16) & 0xffu;
            klog("[MALUM-WIFI-NATIVE] firmware ready mailbox=%08x SDPCM=%u\n", mailbox, version);
            return version == kSdpcmVersion;
        }
        kpi_IOSleep(1);
    } while (probe_usec() - start < 1000000);
    return false;
}

ControlLink::~ControlLink() {
    if (rx_) kpi_IOFreeData(rx_, kControlRxMaximum);
    if (control_tx_) kpi_IOFreeData(control_tx_, kControlFrameMax);
    if (glom_rx_) kpi_IOFreeData(glom_rx_, kSdpcmGlomMaximum);
}

void ControlLink::update_credits(const SdpcmHeader &header) noexcept {
    const auto advance = static_cast<uint8_t>(header.credit - sequence_);
    credit_ = advance > 0x40u ? static_cast<uint8_t>(sequence_ + 2u) : header.credit;
    priority_flow_ = header.flow;
}

void ControlLink::dispatch(ByteView body, unsigned channel) noexcept {
    if (channel == kSdpcmEventChannel) {
        receive_event(body);
    } else if (channel == kSdpcmDataChannel && input_ && station_ != Station::Idle &&
               station_ != Station::Failed) {
        BdcFrame data{};
        if (!parse_bdc(body, data) || data.interface || data.ethernet.count > kStationFrameMax) {
            klog("[MALUM-WIFI-NATIVE] invalid or non-primary BDC data (bytes=%zu ifidx=%u)\n", body.count,
                 data.interface);
            return;
        }
        if (station_ == Station::Connected || eapol_frame(data.ethernet))
            input_(input_context_, data.ethernet);
    }
}

bool ControlLink::receive_glom(ByteView descriptor) noexcept {
    SdpcmGlom glom{};
    SdpcmHeader outer{};
    if (!parse_sdpcm_glom_descriptor(descriptor.bytes, static_cast<unsigned>(descriptor.count), glom)) {
        klog("[MALUM-WIFI-NATIVE] invalid SDPCM aggregate descriptor (bytes=%zu)\n", descriptor.count);
        return false;
    }
    if (!glom_rx_) glom_rx_ = static_cast<uint8_t *>(kpi_IOMallocData(kSdpcmGlomMaximum));
    if (!glom_rx_ || !bus_.fifo(Direction::Read, glom_rx_, sdpcm_round_block(glom.bytes)) ||
        !validate_sdpcm_glom(glom_rx_, glom, outer)) {
        klog("[MALUM-WIFI-NATIVE] SDPCM aggregate read or validation failed (bytes=%u frames=%u)\n",
             glom.bytes, glom.count);
        return false;
    }
    update_credits(outer);
    ++counters_->gloms;
    counters_->glom_frames += glom.count;
    unsigned offset = outer.offset;
    for (unsigned index = 0; index < glom.count; ++index) {
        const unsigned segment = glom.segments[index] - (index ? 0u : outer.offset);
        SdpcmHeader header{};
        if (!sdpcm_glom_subframe(glom_rx_, offset, segment, header)) return false;
        dispatch({glom_rx_ + offset + header.offset, static_cast<size_t>(header.size - header.offset)},
                 header.channel);
        offset += segment;
    }
    return true;
}

[[gnu::cold, clang::minsize]] bool ControlLink::receive(SdpcmHeader &header) noexcept {
    if (!bus_.fifo(Direction::Read, rx_, kSdpcmFirstRead)) return false;
    header = {};
    if (load_le32(rx_) == 0) return true; // Empty FIFO indication.
    const unsigned limit = (rx_[5] & 15u) == kSdpcmControlChannel ? kControlRxMaximum : kSdpcmRxMaximum;
    if (!parse_sdpcm_header(rx_, kSdpcmFirstRead, header, limit) || header.channel > kSdpcmGlomChannel ||
        (header.channel == kSdpcmGlomChannel && !header.descriptor)) {
        klog("[MALUM-WIFI-NATIVE] invalid SDPCM header (tag=%08x sw=%08x)\n", load_le32(rx_),
             load_le32(rx_ + 4));
        return false;
    }
    const unsigned tail = sdpcm_remaining(header.size, limit);
    if (tail && !bus_.fifo(Direction::Read, rx_ + kSdpcmFirstRead, tail)) return false;
    update_credits(header);
    if (header.channel == kSdpcmGlomChannel)
        return receive_glom({rx_ + kSdpcmHeader, static_cast<size_t>(header.size - kSdpcmHeader)});
    dispatch({rx_ + header.offset, static_cast<size_t>(header.size - header.offset)}, header.channel);
    return true;
}

bool ControlLink::exchange(uint32_t command, bool set, const char *name, uint8_t *data, uint32_t bytes,
                           bool allow_short, ByteView selector, uint32_t *read_bytes) noexcept {
    auto *frame = control_tx_;
    constexpr uint32_t payload_offset = kSdpcmHeader + kBcdcHeader;
    uint32_t name_bytes = 0;
    if (name) do {
            ++name_bytes;
        } while (name[name_bytes - 1]);
    if (bytes > kControlPayloadMax || name_bytes > kControlPayloadMax - bytes || selector.count > bytes)
        return false;
    const char *label = name ? name : "WLC";
    firmware_status_ = 0;
    const auto start = probe_usec();
    bool sent = false;
    const uint16_t request = ++request_;
    do {
        uint32_t signals = 0, mailbox = 0;
        if (!poll(signals, mailbox)) return false;
        if (drain_) {
            SdpcmHeader rx{};
            if (!receive(rx)) {
                klog("[MALUM-WIFI-NATIVE] invalid SDPCM receive frame (%s)\n", label);
                return false;
            }
            drain_ = rx.size != 0;
            if (drain_ && rx.channel == kSdpcmControlChannel && sent) {
                const uint32_t available = rx.size - rx.offset;
                const uint8_t *bcdc = rx_ + rx.offset;
                if (stale_bcdc(bcdc, available, request)) {
                    ++counters_->stale_replies;
                    continue;
                }
                const uint64_t took = probe_usec() - start;
                if (took > counters_->longest_query_us) counters_->longest_query_us = took;
                if (!match_bcdc(bcdc, available, command, request, firmware_status_) || firmware_status_) {
                    klog("[MALUM-WIFI-NATIVE] BCDC response rejected (%s cmd=%u id=%u status=%08x)\n", label,
                         command, request, firmware_status_);
                    return false;
                }
                if (!set) {
                    const uint32_t body = available - kBcdcHeader;
                    if (!body || (body < bytes && !allow_short)) return false;
                    const uint32_t copied = body < bytes ? body : bytes;
                    mem_copy(data, bcdc + kBcdcHeader, copied);
                    if (body < bytes) data[body] = 0;
                    if (read_bytes) *read_bytes = copied;
                }
                return true;
            }
        }
        const auto credit = static_cast<uint8_t>(credit_ - sequence_);
        if (!sent && credit && credit < 0x80u && !(signals & (1u << 4))) {
            const uint32_t size = payload_offset + name_bytes + bytes;
            const uint32_t padded = size > kSdioF2Block ? sdpcm_round_block(size) : (size + 3u) & ~3u;
            mem_zero(frame, padded);
            pack_sdpcm_control(frame, static_cast<uint16_t>(size), sequence_);
            pack_bcdc(frame + kSdpcmHeader, command, name_bytes + bytes, request, set);
            if (name_bytes) mem_copy(frame + payload_offset, name, name_bytes);
            if (set && bytes) mem_copy(frame + payload_offset + name_bytes, data, bytes);
            if (!set && selector.count)
                mem_copy(frame + payload_offset + name_bytes, selector.bytes, selector.count);
            const bool written = bus_.fifo(Direction::Write, frame, padded);
            if (command == 268u ||
                (name_bytes == 9 && same_bytes(reinterpret_cast<const uint8_t *>(name),
                                               reinterpret_cast<const uint8_t *>("wsec_key"), 9)))
                erase_secret(frame, padded);
            if (!written) return false;
            ++sequence_;
            sent = true;
        }
        // Most answers arrive well inside a millisecond, and nothing else moves while this waits.
        if (!drain_) {
            if (probe_usec() - start < 1000)
                udelay(20);
            else
                kpi_IOSleep(1);
        }
    } while (probe_usec() - start < 300000);
    klog("[MALUM-WIFI-NATIVE] BCDC timeout (%s cmd=%u id=%u sent=%u)\n", label, command, request, sent);
    return false;
}

void ControlLink::receive_event(ByteView body) noexcept {
    if (!scan_pending_ && !input_) return;
    BdcFrame bdc{};
    FirmwareEvent event{};
    if (!parse_bdc(body, bdc) || !parse_firmware_event(bdc.ethernet, event)) {
        if (scan_pending_) ++scan_invalid_;
        if (sae_ && station_ == Station::Joining && sae_event_logs_ < 16) {
            ++sae_event_logs_;
            klog("[MALUM-WIFI-NATIVE] SAE event channel frame rejected (bytes=%zu)\n", body.count);
        }
        return;
    }
    if (sae_ && station_ == Station::Joining && sae_event_logs_ < 16) {
        ++sae_event_logs_;
        klog("[MALUM-WIFI-NATIVE] SAE firmware event=%u status=%u reason=%u flags=%04x bytes=%zu "
             "peer=%04x bdc=%u ifidx=%u bsscfg=%u\n",
             event.type, event.status, event.reason, event.flags, event.payload.count, mac_tag(event.peer),
             bdc.interface, event.interface, event.bsscfg);
    }
    if (bdc.interface || event.interface || event.bsscfg) return;
    if (input_) station_event(event);
    if (!scan_pending_ || event.type != kEscanEvent) return;
    if (event.payload.count >= 12 && load_le16(event.payload.bytes + 8) != scan_id_) return;
    if (event.status != kEventPartial) {
        scan_status_ = event.status;
        scan_pending_ = false;
        return;
    }
    ScanBss bss{};
    if (!parse_scan_bss(event.payload, scan_id_, bss)) {
        ++scan_invalid_;
        return;
    }
    if (!scan_reports_ || bss.rssi > strongest_rssi_) {
        strongest_rssi_ = bss.rssi;
        strongest_chanspec_ = bss.chanspec;
    }
    ++scan_reports_;
    if (scan_report_) scan_report_(scan_context_, bss);
}

// The firmware keeps scanning after this side stops waiting, and would refuse the next scan. Results that are
// still on their way carry the old token and are ignored.
[[gnu::cold, clang::minsize]] void ControlLink::stop_scan(bool version2) noexcept {
    uint8_t request[kEscanV2Bytes];
    scan_pending_ = false;
    const unsigned bytes = abort_escan(request, version2, ++scan_id_);
    const bool ok = iovar(kSetIovar, "escan", request, bytes);
    klog("[MALUM-WIFI-NATIVE] escan stopped early (ok=%u)\n", ok);
}

bool ControlLink::scan(sdio::Dat1Interrupt *dat1, ScanReport report, void *context,
                       ScanCompletion *completion, const EscanTarget *target) noexcept {
    constexpr uint32_t up = 2, unsupported = static_cast<uint32_t>(-23);
    // Ported from Pectin (github.com/Cosmo/pectin, 092d0c15) by Cosmo; MIT license.
    // One scan can take most of the transport time limit, and a worker pass can run several.
    bus_.renew_deadline();
    uint8_t value[4]{};
    uint8_t events[16]{}; // Legacy event_msgs supports ESCAN_RESULT (69).
    if (completion) *completion = {};
    const bool version2 = iovar(kGetIovar, "scan_ver", value, sizeof(value));
    if (!version2 && firmware_status_ != unsupported) return false;
    mem_zero(value, sizeof(value));
    if ((!input_ && !exchange(up, true, nullptr, value, sizeof(value), false)) ||
        !iovar(kGetIovar, "event_msgs", events, sizeof(events)))
        return false;
    events[kEscanEvent / 8] |= 1u << (kEscanEvent % 8);
    if (!iovar(kSetIovar, "event_msgs", events, sizeof(events)) ||
        !iovar(kSetIovar, "mpc", value, sizeof(value)))
        return false;

    // Ported from Pectin (github.com/Cosmo/pectin, 821a4f36) by Cosmo; MIT license.
    // The owner has started the interrupt. The first wait below needs it armed.
    if (dat1 && !dat1->rearm_after_drain()) return false;
    scan_reports_ = scan_invalid_ = 0;
    ++scan_id_;
    uint8_t request[kEscanTargetedBytes];
    const EscanTarget passive{};
    const unsigned bytes = targeted_escan(request, version2, scan_id_, target ? *target : passive);
    if (!bytes) return false;
    struct ScanScope {
        ControlLink &link;
        ~ScanScope() {
            link.scan_pending_ = false;
            link.scan_report_ = nullptr;
            link.scan_context_ = nullptr;
        }
    } scope{*this};
    scan_report_ = report;
    scan_context_ = context;
    scan_pending_ = true;
    if (!iovar(kSetIovar, "escan", request, bytes)) return false;
    klog("[MALUM-WIFI-NATIVE] %s escan started (ABI=%u token=%04x)\n",
         target && target->active ? "active" : "passive", version2 ? 2 : 1, scan_id_);
    ++counters_->scans;
    scan_stopped_ = false;
    // A passive visit to 36 channels takes 4 s, and up to 6 s while connected, when it returns to the home
    // channel in between.
    const uint64_t timeout_us = during_scan_ ? 10000000 : 6000000;
    uint64_t uptime = 0, timeout_abs = 0;
    kpi_clock_get_uptime(&uptime);
    kpi_nanoseconds_to_absolutetime(timeout_us * 1000, &timeout_abs);
    const auto start = probe_usec();
    while (scan_pending_ && probe_usec() - start < timeout_us) {
        if (during_scan_) {
            if (!service()) return false;
            if (scan_pending_ && !during_scan_(during_scan_context_)) {
                scan_stopped_ = true;
                ++counters_->scans_stopped;
                stop_scan(version2);
                if (completion) *completion = {true, kEventAborted};
                return false;
            }
            continue;
        }
        if (dat1 && !drain_ && !dat1->wait(uptime + timeout_abs)) break;
        uint32_t signals = 0, mailbox = 0;
        if (!poll(signals, mailbox)) return false;
        if (drain_) {
            SdpcmHeader header{};
            if (!receive(header)) return false;
            drain_ = header.size != 0;
        }
        if (!drain_ && scan_pending_) {
            if (dat1) {
                if (!dat1->rearm_after_drain()) return false;
            } else {
                kpi_IOSleep(2);
            }
        }
    }
    if (scan_pending_) {
        klog("[MALUM-WIFI-NATIVE] escan timed out (reports=%u invalid=%u)\n", scan_reports_, scan_invalid_);
        stop_scan(version2);
        return false;
    }
    const uint64_t took_ms = (probe_usec() - start) / 1000;
    if (took_ms > counters_->longest_scan_ms) counters_->longest_scan_ms = took_ms;
    if (completion) *completion = {true, scan_status_};
    klog("[MALUM-WIFI-NATIVE] %s escan complete (status=%u reports=%u invalid=%u strongest_dbm=%d "
         "chanspec=%04x)\n",
         target && target->active ? "active" : "passive", scan_status_, scan_reports_, scan_invalid_,
         strongest_rssi_, strongest_chanspec_);
    if (dat1 && !dat1->count()) {
        klog("[MALUM-WIFI-NATIVE] no SDIO2 DAT1 interrupt observed\n");
        return false;
    }
    return scan_status_ == kEventSuccess && !scan_invalid_;
}

} // namespace malum::wifi_native

namespace malum::wifi_native {
namespace {
struct PersonalScan {
    ByteView ssid;
    const uint8_t *bssid;
    StationBss &selected;
    bool sae;
    bool open;
    ControlLink::CandidateRank rank;
    void *rank_context;
    ControlLink::ScanReport on_selected = nullptr;
    void *selected_context = nullptr;
    uint32_t selected_rank = UINT32_MAX;
    bool found = false;
};

void copy_personal_bss(const ScanBss &bss, ByteView rsn, StationBss &selected) noexcept {
    mem_copy(selected.bssid, bss.bssid, 6);
    selected.chanspec = bss.chanspec;
    selected.rssi = bss.rssi;
    uint8_t ch = bss.control_channel;
    if (!ch) {
        const unsigned center = bss.chanspec & 0xffu;
        const unsigned width = (bss.chanspec >> 11) & 7u;
        const unsigned sideband = (bss.chanspec >> 8) & 7u;
        if (width >= 2 && width <= 5) {
            const unsigned sub = 1u << (width - 2);
            if (sideband < sub) {
                const int p = static_cast<int>(center + 4u * sideband) - static_cast<int>(2u * (sub - 1u));
                if (p > 0 && p <= 196) ch = static_cast<uint8_t>(p);
            }
        }
    }
    selected.channel = ch;
    const auto rsnxe = find_ie(bss.information_elements, 244);
    selected.rsnxe_bytes = rsnxe.count <= kRsnxeMax ? static_cast<uint8_t>(rsnxe.count) : 0;
    if (selected.rsnxe_bytes) mem_copy(selected.rsnxe, rsnxe.bytes, rsnxe.count);
    selected.sae_h2e = rsnxe.count >= 3 && (rsnxe.bytes[2] & (1u << 5));
    selected.rsn_bytes = static_cast<uint16_t>(rsn.count);
    if (rsn.count) mem_copy(selected.rsn, rsn.bytes, rsn.count);
}

void select_personal_bss(void *context, const ScanBss &bss) noexcept {
    auto &selection = *static_cast<PersonalScan *>(context);
    auto &selected = selection.selected;
    // Ported from Pectin (github.com/Cosmo/pectin, 7b9528af) by Cosmo; MIT license.
    // The rank accepts only access points that macOS chose for this network, so they need no name in the beacon.
    ScanBss named = bss;
    if (selection.rank && hidden_ssid(bss.ssid)) named.ssid = selection.ssid;
    if (!matches_personal_network(named, selection.ssid, selection.bssid)) return;
    const uint32_t rank = selection.rank ? selection.rank(selection.rank_context, bss) : 0;
    if (rank == UINT32_MAX ||
        (selection.found &&
         (rank > selection.selected_rank || (rank == selection.selected_rank && bss.rssi <= selected.rssi))))
        return;
    const auto rsn = find_ie(bss.information_elements, 48);
    if (!selection.open && !rsn_personal(rsn, selection.sae)) return;
    copy_personal_bss(bss, selection.open ? ByteView{} : rsn, selected);
    if (selection.on_selected) selection.on_selected(selection.selected_context, named);
    selection.selected_rank = rank;
    selection.found = true;
}
} // namespace

bool ControlLink::station_iovar(const char *name, uint32_t value) noexcept {
    uint8_t payload[4];
    store_le32(payload, value);
    return iovar(kSetIovar, name, payload, sizeof(payload));
}

ByteView ControlLink::read_chanspecs(uint8_t *data, uint32_t capacity) noexcept {
    uint32_t received = 0;
    if (!exchange(kGetIovar, false, "chanspecs", data, capacity, true, {}, &received)) return {};
    return {data, received};
}

bool ControlLink::read_channel_info(uint16_t chanspec, uint32_t &info) noexcept {
    uint8_t value[4];
    store_le32(value, chanspec);
    if (!exchange(kGetIovar, false, "per_chan_info", value, sizeof(value), false, {value, sizeof(value)}))
        return false;
    info = load_le32(value);
    return true;
}

// Receive window and power save. Both values are read back into the log, along with the Bluetooth coexistence
// mode, so a boot log shows what the firmware really uses. Transmit power, country and the calibration data are
// left as the NVRAM and CLM files set them.
[[gnu::cold, clang::minsize]] void ControlLink::tune_radio() noexcept {
    constexpr uint32_t get_power_save = 85, set_power_save = 86;
    uint8_t value[4]{};
    if (fast_ & kFastBlockAck) (void)station_iovar("ampdu_rx_ba_wsize", 64);
    if (fast_ & kFastNoSleep) (void)exchange(set_power_save, true, nullptr, value, sizeof(value), false);
    constexpr uint32_t get_short_retries = 31, set_short_retries = 32, get_long_retries = 33,
                       set_long_retries = 34;
    if (!(diagnostics_ & kDiagFewTries)) {
        constexpr uint32_t commands[]{set_short_retries, set_long_retries};
        for (const auto command : commands) {
            store_le32(value, kFrameTries);
            (void)exchange(command, true, nullptr, value, sizeof(value), false);
        }
    }
    if (diagnostics_ & kDiagNoCoex) (void)station_iovar("btc_mode", 0);
    if (diagnostics_ & kDiagSlowRate) {
        constexpr uint32_t half_mbps = 48;
        const bool low = station_iovar("2g_rate", half_mbps), high = station_iovar("5g_rate", half_mbps);
        klog("[MALUM-WIFI-NATIVE] fixed rate 24 Mbit/s (2.4 GHz ok=%u, 5 GHz ok=%u)\n", low, high);
    }
    const auto show = [&value](bool ok) { return ok ? static_cast<int>(load_le32(value)) : -1; };
    const int window = show(iovar(kGetIovar, "ampdu_rx_ba_wsize", value, sizeof(value)));
    const int coexistence = show(iovar(kGetIovar, "btc_mode", value, sizeof(value)));
    const int save = show(exchange(get_power_save, false, nullptr, value, sizeof(value), false));
    klog("[MALUM-WIFI-NATIVE] radio settings: rx window=%d power save=%d btc_mode=%d\n", window, save,
         coexistence);
    const int brief = show(exchange(get_short_retries, false, nullptr, value, sizeof(value), false));
    const int extended = show(exchange(get_long_retries, false, nullptr, value, sizeof(value), false));
    counters_->short_tries = brief > 0 ? static_cast<uint64_t>(brief) : 0;
    counters_->long_tries = extended > 0 ? static_cast<uint64_t>(extended) : 0;
    klog("[MALUM-WIFI-NATIVE] radio retries: short=%d long=%d (malum_wifi_diag=%u)\n", brief, extended,
         diagnostics_);
}

// "word:change" for each total that moved. The words are numbered from the start of the block.
[[gnu::cold, clang::minsize]] void ControlLink::log_counters(ByteView raw) noexcept {
    unsigned shown = 0;
    for (unsigned i = 1; i < raw.count / 4 && i < kFirmwareCounterBytes / 4; ++i) {
        const uint32_t now = load_le32(raw.bytes + 4 * i), change = now - last_counters_[i];
        last_counters_[i] = now;
        if (!change || !totals_logged_) continue;
        if (!(shown++ % 16)) klog("%s[MALUM-WIFI-NATIVE] totals", shown > 1 ? "\n" : "");
        klog(" %u:%u", i, change);
    }
    if (shown) klog("\n");
}

bool ControlLink::prepare_station(ReceiveData receive_data, ExternalAuth auth, RoamStarted roam,
                                  void *context) noexcept {
    constexpr uint32_t up = 2;
    constexpr uint32_t infra = 20;
    uint8_t value[4]{};
    uint8_t events[16]{};
    if (!exchange(up, true, nullptr, value, sizeof(value), false) ||
        !iovar(kGetIovar, "event_msgs", events, sizeof(events)))
        return false;
    constexpr uint8_t selected[]{kSetSsidEvent,     kAuthEvent, kDeauthEvent, kDeauthIndEvent, kAssocEvent,
                                 kDisassocIndEvent, kLinkEvent, kRoamEvent,   kPskSupEvent};
    for (const auto event : selected)
        events[event / 8] |= 1u << (event % 8);
    if (diagnostics_ & kDiagCounters)
        for (const auto event : kJoinDetailEvents)
            events[event / 8] |= 1u << (event % 8);
    store_le32(value, 1);
    if (!iovar(kSetIovar, "event_msgs", events, sizeof(events)) ||
        !exchange(infra, true, nullptr, value, sizeof(value), false) || !station_iovar("mpc", 0) ||
        !station_iovar("roam_off", 1))
        return false;
    (void)station_iovar("allmulti", 1);
    tune_radio();
    input_ = receive_data;
    external_auth_ = auth;
    roam_started_ = roam;
    input_context_ = context;
    return true;
}

bool ControlLink::enable_sae_events() noexcept {
    uint8_t legacy[16]{};
    if (!iovar(kGetIovar, "event_msgs", legacy, sizeof(legacy))) return false;
    uint8_t mask[4 + kExtendedEventBytes];
    pack_sae_events(mask, legacy);
    if (!iovar(kSetIovar, "event_msgs_ext", mask, sizeof(mask))) return false;
    const uint8_t query[]{1, 0, 0, kExtendedEventBytes};
    uint32_t bytes = 0;
    uint8_t active[sizeof(mask)]{};
    const bool read = exchange(kGetIovar, false, "event_msgs_ext", active, sizeof(active), true,
                               {query, sizeof(query)}, &bytes);
    const bool valid =
        read && bytes > 4 + kExtAuthTxStatus / 8 && active[0] == 1 && active[2] > kExtAuthTxStatus / 8;
    klog("[MALUM-WIFI-NATIVE] SAE event mask accepted (readback=%u bytes=%u bits187-189=%u)\n", valid, bytes,
         valid ? (active[4 + kExtAuthRequest / 8] >> 3) & 7u : 0u);
    return true;
}

void ControlLink::log_sae_configuration() noexcept {
    const char *const fields[]{"auth", "wpa_auth", "mfp", "extsae_pwe"};
    uint32_t values[4]{};
    unsigned read_fields = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t value[4]{};
        if (!iovar(kGetIovar, fields[i], value, sizeof(value))) continue;
        values[i] = load_le32(value);
        read_fields |= 1u << i;
    }
    sae_pwe_ = values[3] != 0;
    klog("[MALUM-WIFI-NATIVE] SAE configuration (read_mask=%x auth=%u wpa_auth=%x mfp=%u pwe=%u)\n",
         read_fields, values[0], values[1], values[2], values[3]);
}

bool ControlLink::set_cur_etheraddr(const uint8_t mac[6]) noexcept {
    if (!mac || !unicast_bssid(mac)) return false;
    uint8_t addr[6];
    mem_copy(addr, mac, sizeof(addr));
    const bool ok = iovar(kSetIovar, "cur_etheraddr", addr, sizeof(addr));
    klog("[MALUM-WIFI-NATIVE] cur_etheraddr=%04x ok=%u\n", mac_tag(mac), ok);
    return ok;
}

bool ControlLink::set_pmk(const uint8_t *pmk, unsigned len, bool passphrase) noexcept {
    constexpr uint32_t kWlcSetWsecPmk = 268;
    constexpr unsigned kMaxPmkBytes = 64;
    if (!pmk || !len || len > kMaxPmkBytes) return false;
    uint8_t payload[4 + kMaxPmkBytes]{};
    store_le16(payload + 0, static_cast<uint16_t>(len));
    store_le16(payload + 2, passphrase ? 1u : 0u);
    mem_copy(payload + 4, pmk, len);
    const bool ok = exchange(kWlcSetWsecPmk, true, nullptr, payload, sizeof(payload), false);
    erase_secret(payload, sizeof(payload));
    klog("[MALUM-WIFI-NATIVE] WLC_SET_WSEC_PMK len=%u pass=%u ok=%u\n", len, passphrase, ok);
    return ok;
}

bool ControlLink::join_personal(ByteView ssid, ByteView rsn, const uint8_t *wanted_bssid, StationBss &bss,
                                bool sae, CandidateRank rank, void *rank_context) noexcept {
    return join_native(ssid, rsn, wanted_bssid, bss, sae, false, nullptr, 0, false, rank, rank_context);
}

bool ControlLink::join_native(ByteView ssid, ByteView rsn, const uint8_t *wanted_bssid, StationBss &bss,
                              bool sae, bool open, const uint8_t *pmk, unsigned pmk_len, bool pmk_passphrase,
                              CandidateRank rank, void *rank_context, ScanReport on_selected,
                              void *selected_context, const JoinScan *scans, unsigned scan_count) noexcept {
    last_join_fail_step_ = 0;
    if (!ssid.count || ssid.count > 32 || !ssid.bytes) {
        last_join_fail_step_ = 1;
        return false;
    }
    constexpr uint8_t kDefaultWpa2Rsn[]{48,   20,   1, 0, 0x00, 0x0f, 0xac, 4,    1, 0, 0x00,
                                        0x0f, 0xac, 4, 1, 0,    0x00, 0x0f, 0xac, 2, 0, 0};
    // The same with SAE, and with management frame protection required.
    constexpr uint8_t kDefaultWpa3Rsn[]{48,   20,   1, 0, 0x00, 0x0f, 0xac, 4,    1, 0,    0x00,
                                        0x0f, 0xac, 4, 1, 0,    0x00, 0x0f, 0xac, 8, 0xc0, 0};
    if (!open && !rsn.count) rsn = {sae ? kDefaultWpa3Rsn : kDefaultWpa2Rsn, sizeof(kDefaultWpa2Rsn)};
    if (!open && (!rsn_personal(rsn, sae) || rsn.count > kRsnIeMax)) {
        last_join_fail_step_ = 2;
        return false;
    }
    if (station_ != Station::Idle) (void)disconnect();
    sae_ = !open && sae;
    open_ = open;
    if (!open && !sae && pmk && pmk_len && (pmk_passphrase || pmk_len != 32)) {
        last_join_fail_step_ = 10;
        klog("[MALUM-WIFI-NATIVE] WPA2 join without a usable key (len=%u pass=%u)\n",
             pmk_passphrase ? 0 : pmk_len, pmk_passphrase);
        return false;
    }
    fw_supplicant_ = !open && pmk && pmk_len > 0;
    sae_started_ = false;
    sae_event_logs_ = 0;
    last_disconnect_reason_ = 0;
    last_disconnect_deauth_ = true;
    PersonalScan scan{ssid,        wanted_bssid,    bss, sae_, open_, rank, rank_context,
                      on_selected, selected_context};
    constexpr JoinScan everywhere{nullptr, 0, false};
    if (!scans || !scan_count) {
        scans = &everywhere;
        scan_count = 1;
    }
    // A step that fails is not the end: the network may still be found by the next one.
    scan_stopped_ = false;
    for (unsigned step = 0; step < scan_count && !scan.found && !scan_stopped_; ++step) {
        const EscanTarget target{scans[step].active, scans[step].channels, scans[step].count, &ssid,
                                 scans[step].active ? 1u : 0u};
        (void)this->scan(nullptr, select_personal_bss, &scan, nullptr, &target);
    }
    if (scan_stopped_ || !scan.found || !station_join_chanspec(bss)) {
        last_join_fail_step_ = scan.found ? 4 : 3;
        klog("[MALUM-WIFI-NATIVE] no matching BSS for %s (requested=%04x)\n",
             open_ ? "Open" : (sae_ ? "WPA3-SAE" : "WPA2-PSK"), mac_tag(wanted_bssid));
        return false;
    }
    if (sae_ && (!bss.channel || !enable_sae_events())) {
        last_join_fail_step_ = 9;
        return false;
    }
    // Note: Raspberry Pi CYW43455 firmware 7.45.265 does not include the in-firmware supplicant
    // ("sup_wpa" / "wsec_pmk" are absent). Keep EAPOL on host so Wpa2Supplicant runs M1-M4 & G1-G2.
    assoc_rsn_len_ = 0;
    if (open_) {
        if (!station_iovar("auth", 0) || !station_iovar("wsec", 0) || !station_iovar("mfp", 0) ||
            !station_iovar("wpa_auth", 0)) {
            last_join_fail_step_ = 5;
            return false;
        }
    } else {
        uint8_t association_ie[kRsnIeMax];
        mem_copy(association_ie, rsn.bytes, rsn.count);
        mem_copy(assoc_rsn_, rsn.bytes, rsn.count);
        assoc_rsn_len_ = rsn.count;
        if (!iovar(kSetIovar, "wpaie", association_ie, static_cast<uint32_t>(rsn.count))) {
            last_join_fail_step_ = 6;
            return false;
        }
        if (!station_iovar("auth", sae_ ? 3 : 0) || !station_iovar("wsec", 4) ||
            !station_iovar("mfp", sae_ ? 2 : 0) || !station_iovar("wpa_auth", sae_ ? 0x40000 : 0x80)) {
            last_join_fail_step_ = 7;
            return false;
        }
    }
    if (sae_) log_sae_configuration();
    pack_station_join(join_request_, ssid, bss);
    join_tries_ = 0;
    join_began_us_ = probe_usec();
    station_ssid_bytes_ = static_cast<unsigned>(ssid.count);
    mem_copy(station_ssid_, ssid.bytes, ssid.count);
    mem_copy(bssid_, bss.bssid, sizeof(bssid_));
    ++association_generation_;
    station_ = Station::Joining;
    if (send_join()) {
        last_join_fail_step_ = 0;
        klog("[MALUM-WIFI-NATIVE] %s association submitted (bssid=%04x channel=%u scan_chanspec=%04x "
             "join_chanspec=%04x rssi=%d fw_sup=%u)\n",
             open_ ? "Open" : (sae_ ? "WPA3" : "WPA2"), mac_tag(bss.bssid), bss.channel, bss.chanspec,
             station_join_chanspec(bss), bss.rssi, fw_supplicant_);
        return true;
    }
    last_join_fail_step_ = 8;
    station_ = Station::Failed;
    return false;
}

bool ControlLink::send_join() noexcept {
    uint8_t request[sizeof(join_request_)]; // The answer is written over it.
    mem_copy(request, join_request_, sizeof(request));
    join_retry_ = false;
    ++join_tries_;
    ++counters_->join_tries;
    return iovar(kSetIovar, "join", request, sizeof(request));
}

// The firmware gives up on a join after one lost probe or a few lost authentication frames. Asking again needs no new
// scan, and macOS does not have to hear about it. Everything it was told about the network is still in place.
bool ControlLink::join_again() noexcept {
    constexpr unsigned tries = 3;
    constexpr uint64_t latest_us = 6000000; // After this, macOS decides.
    return station_ == Station::Joining && !sae_ && join_tries_ < tries &&
           probe_usec() - join_began_us_ < latest_us;
}

unsigned ControlLink::association_rsn(uint8_t *out, uint8_t *rsnxe, unsigned &rsnxe_bytes) noexcept {
    constexpr unsigned kAssocInfoMax = 512;
    uint8_t ies[kAssocInfoMax];
    mem_zero(ies, sizeof(ies));
    uint32_t returned = 0;
    if (!exchange(kGetIovar, false, "assoc_info", ies, sizeof(ies), true, {}, &returned) || returned < 8)
        return 0;
    const unsigned req = load_le32(ies);
    const unsigned resp = load_le32(ies + 4);
    if (!req || req > sizeof(ies) || resp > sizeof(ies)) return 0;
    mem_zero(ies, sizeof(ies));
    if (!exchange(kGetIovar, false, "assoc_req_ies", ies, sizeof(ies), true, {}, &returned) || returned < req)
        return 0;
    const auto rsn = find_ie({ies, req}, 48);
    if (!rsn_personal(rsn, sae_)) return 0;
    mem_copy(out, rsn.bytes, rsn.count);
    const auto extension = find_ie({ies, req}, 244);
    rsnxe_bytes = extension.count <= kRsnxeMax ? static_cast<unsigned>(extension.count) : 0;
    if (rsnxe_bytes) mem_copy(rsnxe, extension.bytes, rsnxe_bytes);
    klog("[MALUM-WIFI-NATIVE] firmware association RSNE read (request=%u response=%u rsn=%zu)\n", req, resp,
         rsn.count);
    return static_cast<unsigned>(rsn.count);
}

bool ControlLink::set_ccmp_key(bool pairwise, unsigned index, const uint8_t *key,
                               const uint8_t *rsc) noexcept {
    if ((pairwise && index != 0) || (!pairwise && index > (sae_ ? 5u : 3u))) return false;
    uint8_t data[kWsecKeyBytes];
    pack_ccmp_key(data, pairwise ? bssid_ : nullptr, index, key, rsc);
    const bool written = iovar(kSetIovar, "wsec_key", data, sizeof(data));
    erase_secret(data, sizeof(data));
    if (written) {
        if (pairwise)
            pairwise_key_ = key != nullptr;
        else if (key)
            group_keys_ |= 1u << index;
        else
            group_keys_ &= ~(1u << index);
    }
    return written;
}

bool ControlLink::authorize() noexcept {
    if ((station_ != Station::Joining && station_ != Station::Associated && station_ != Station::Connected) ||
        !pairwise_key_ || !(group_keys_ & 0x0fu) || (sae_ && !(group_keys_ & 0x30u)))
        return false;
    station_ = Station::Connected;
    return true;
}

bool ControlLink::read_rssi(int16_t &dbm) noexcept {
    uint8_t scb[12]{};
    if ((station_ != Station::Connected && station_ != Station::Associated) ||
        !exchange(127, false, nullptr, scb, sizeof(scb), true))
        return false;
    const auto value = static_cast<int32_t>(load_le32(scb));
    if (value >= 0 || value < -127) return false;
    dbm = static_cast<int16_t>(value);
    return true;
}

bool ControlLink::read_noise(int16_t &dbm) noexcept {
    constexpr uint32_t kWlcGetPhyNoise = 135;
    uint8_t raw[4]{};
    if (!exchange(kWlcGetPhyNoise, false, nullptr, raw, sizeof(raw), true)) return false;
    const auto value = static_cast<int32_t>(load_le32(raw));
    if (value >= 0 || value < -127) return false;
    dbm = static_cast<int16_t>(value);
    return true;
}

bool ControlLink::read_rate(uint32_t &mbps) noexcept {
    constexpr uint32_t kWlcGetRate = 12;
    uint8_t raw[4]{};
    if ((station_ != Station::Connected && station_ != Station::Associated) ||
        !exchange(kWlcGetRate, false, nullptr, raw, sizeof(raw), true))
        return false;
    const uint32_t half_mbps = load_le32(raw);
    if (!half_mbps) return false;
    mbps = (half_mbps + 1u) / 2u;
    return true;
}

bool ControlLink::read_rate_word(uint32_t &word) noexcept {
    uint8_t raw[4]{};
    if (station_ != Station::Connected || !iovar(kGetIovar, "nrate", raw, sizeof(raw))) return false;
    word = load_le32(raw);
    return true;
}

bool ControlLink::read_tx_power(uint8_t &quarter_dbm) noexcept {
    uint8_t raw[4]{};
    if (!iovar(kGetIovar, "qtxpower", raw, sizeof(raw))) return false;
    quarter_dbm = raw[0];
    return true;
}

[[gnu::cold, clang::minsize]] bool ControlLink::read_totals(FirmwareTotals &totals) noexcept {
    uint8_t raw[kFirmwareCounterBytes];
    uint32_t bytes = 0;
    if (!exchange(kGetIovar, false, "counters", raw, sizeof(raw), true, {}, &bytes)) return false;
    const bool ok = parse_firmware_counters({raw, bytes}, totals);
    if (diagnostics_ & kDiagCounters) log_counters({raw, bytes});
    if (!totals_logged_ || !ok)
        klog("[MALUM-WIFI-NATIVE] firmware counters version=%u length=%u bytes=%u ok=%u\n",
             bytes < 4 ? 0u : load_le16(raw), bytes < 4 ? 0u : load_le16(raw + 2), bytes, ok);
    totals_logged_ = true;
    return ok;
}

bool ControlLink::set_country(const char country[3]) noexcept {
    if (!country || country[0] < 'A' || country[0] > 'Z' || country[1] < 'A' || country[1] > 'Z')
        return false;
    uint8_t payload[12]{};
    payload[0] = static_cast<uint8_t>(country[0]);
    payload[1] = static_cast<uint8_t>(country[1]);
    payload[8] = static_cast<uint8_t>(country[0]);
    payload[9] = static_cast<uint8_t>(country[1]);
    store_le32(payload + 4, 0u);
    if (iovar(kSetIovar, "country", payload, sizeof(payload))) return true;
    store_le32(payload + 4, 0xffffffffu); // rev = -1 fallback
    return iovar(kSetIovar, "country", payload, sizeof(payload));
}

bool ControlLink::set_radio_power(bool on) noexcept {
    constexpr uint32_t kWlcSetRadio = 11;
    uint8_t val[4];
    store_le32(val, on ? 0x00010000u : 0x00010001u); // WL_RADIO_SW_DISABLE mask + state
    if (!on) {
        const bool mpc_ok = station_iovar("mpc", 1);
        const bool rf_ok = exchange(kWlcSetRadio, true, nullptr, val, sizeof(val), false);
        return mpc_ok || rf_ok;
    }
    const bool rf_ok = exchange(kWlcSetRadio, true, nullptr, val, sizeof(val), false);
    const bool mpc_ok = station_iovar("mpc", 0);
    return rf_ok || mpc_ok;
}

void ControlLink::log_current_peer() noexcept {
    uint8_t current[6]{}, roam[4]{};
    const bool read = read_bssid(current);
    const bool read_roam = iovar(kGetIovar, "roam_off", roam, sizeof(roam));
    klog("[MALUM-WIFI-NATIVE] firmware peer current=%04x valid=%u expected=%04x roam_off=%d\n",
         mac_tag(current), read, mac_tag(bssid_), read_roam ? static_cast<int>(load_le32(roam)) : -1);
}

bool ControlLink::read_bssid(uint8_t *current) noexcept {
    constexpr uint32_t get_bssid = 23; // WLC_GET_BSSID
    return exchange(get_bssid, false, nullptr, current, 6, false) && unicast_bssid(current);
}

bool ControlLink::confirm_wpa2_roam(StationBss &bss, uint8_t *request_rsn, unsigned &request_bytes,
                                    ScanReport on_selected, void *selected_context) noexcept {
    if (station_ != Station::Roaming || sae_) return false;
    uint8_t peer[6]{};
    if (!read_bssid(peer) || !same_bytes(peer, roam_peer_, 6)) {
        klog("[MALUM-WIFI-NATIVE] WPA2 roam BSSID readback mismatch\n");
        return false;
    }

    constexpr uint32_t get_bss_info = 136; // WLC_GET_BSS_INFO
    uint8_t response[kControlPayloadMax];
    uint8_t query[4];
    store_le32(query, sizeof(response));
    uint32_t returned = 0;
    ScanBss current{};
    if (!exchange(get_bss_info, false, nullptr, response, sizeof(response), true, {query, sizeof(query)},
                  &returned) ||
        returned < sizeof(query) ||
        !parse_bss_info({response + sizeof(query), returned - sizeof(query)}, current) ||
        !validate_wpa2_roam(current, {station_ssid_, station_ssid_bytes_}, roam_peer_, peer)) {
        klog("[MALUM-WIFI-NATIVE] WPA2 roam BSS information unverified (bytes=%u)\n", returned);
        return false;
    }

    uint8_t request_rsnxe[kRsnxeMax];
    unsigned request_rsnxe_bytes = 0;
    request_bytes = association_rsn(request_rsn, request_rsnxe, request_rsnxe_bytes);
    if (!request_bytes || station_ != Station::Roaming || !clear_keys() || !read_bssid(peer) ||
        !same_bytes(peer, roam_peer_, 6) || station_ != Station::Roaming) {
        klog("[MALUM-WIFI-NATIVE] WPA2 roam security handoff failed (request_rsn=%u)\n", request_bytes);
        return false;
    }
    copy_personal_bss(current, find_ie(current.information_elements, 48), bss);
    if (on_selected) on_selected(selected_context, current);
    mem_copy(bssid_, peer, sizeof(bssid_));
    station_ = Station::Associated;
    klog("[MALUM-WIFI-NATIVE] WPA2 roam verified (bssid=%04x channel=%u chanspec=%04x generation=%u)\n",
         mac_tag(peer), bss.channel, bss.chanspec, association_generation_);
    return true;
}

bool ControlLink::clear_keys() noexcept {
    bool cleared = !pairwise_key_ || set_ccmp_key(true, 0, nullptr, nullptr);
    for (unsigned i = 0; i < 6; ++i)
        if ((group_keys_ & (1u << i)) && !set_ccmp_key(false, i, nullptr, nullptr)) cleared = false;
    return cleared;
}

bool ControlLink::disconnect() noexcept {
    constexpr uint32_t disassoc = 52;
    const bool started = station_ != Station::Idle;
    if (sae_started_) finish_sae(nullptr);
    station_ = Station::Idle;
    join_retry_ = false;
    const bool down = !started || exchange(disassoc, true, nullptr, nullptr, 0, false);
    const bool keys_cleared = clear_keys();
    return down && keys_cleared;
}

bool ControlLink::send_sae(ByteView frame, const StationBss &bss) noexcept {
    if (!sae_started_ || station_ != Station::Joining || frame.count < 6 || frame.count > kSaeFrameMax ||
        load_le16(frame.bytes) != 3)
        return false;
    uint8_t payload[32 + kSaeFrameMax];
    pack_sae_tx(payload, frame, bss, ++mgmt_id_);
    const bool accepted = iovar(kSetIovar, "mgmt_frame", payload, static_cast<uint32_t>(32 + frame.count));
    klog("[MALUM-WIFI-NATIVE] SAE TX (transaction=%u status=%u submitted=%u)\n", load_le16(frame.bytes + 2),
         load_le16(frame.bytes + 4), accepted);
    return accepted;
}

bool ControlLink::finish_sae(const uint8_t *pmkid) noexcept {
    if (!sae_started_) return false;
    sae_started_ = false;
    uint8_t payload[60];
    pack_sae_result(payload, {station_ssid_, station_ssid_bytes_}, bssid_, pmkid);
    const bool accepted = iovar(kSetIovar, "auth_status", payload, sizeof(payload));
    klog("[MALUM-WIFI-NATIVE] SAE auth_status (success=%u accepted=%u)\n", pmkid != nullptr, accepted);
    return accepted;
}

void ControlLink::abandon(uint16_t reason) noexcept {
    (void)finish_sae(nullptr);
    last_disconnect_reason_ = reason;
    station_ = Station::Failed;
}

void ControlLink::station_event(const FirmwareEvent &event) noexcept {
    if (station_ == Station::Idle || station_ == Station::Failed) return;
    if ((diagnostics_ & kDiagCounters) && station_ == Station::Joining && event.type != kEscanEvent)
        klog("[MALUM-WIFI-NATIVE] join event %u (status=%u reason=%u flags=%x ms=%u)\n", event.type,
             event.status, event.reason, event.flags,
             static_cast<unsigned>((probe_usec() - join_began_us_) / 1000));
    if (event.type == kRoamEvent) {
        klog("[MALUM-WIFI-NATIVE] firmware roam (status=%u reason=%u peer=%04x expected=%04x)\n",
             event.status, event.reason, mac_tag(event.peer), mac_tag(bssid_));
        if (event.status != kEventSuccess || same_bytes(event.peer, eapol_peer(), 6)) return;
        if (station_ == Station::Connected && !sae_ && unicast_bssid(event.peer) && roam_started_) {
            mem_copy(roam_peer_, event.peer, sizeof(roam_peer_));
            ++association_generation_;
            station_ = Station::Roaming;
            roam_started_(input_context_);
        } else if (station_ == Station::Connected || station_ == Station::Associated ||
                   station_ == Station::Roaming) {
            klog("[MALUM-WIFI-NATIVE] firmware peer change requires a new association\n");
            station_ = Station::Failed;
        }
        return;
    }
    if (sae_ && station_ == Station::Joining && external_auth_) {
        if (event.type == kExtAuthRequest) {
            const auto request =
                parse_sae_request(event.payload, {station_ssid_, station_ssid_bytes_}, bssid_);
            if (request != SaeRequest::Invalid) {
                sae_started_ = request == SaeRequest::Start;
                external_auth_(input_context_, sae_started_ ? 1u : 3u, {});
                klog("[MALUM-WIFI-NATIVE] SAE external auth (flags=%u)\n", load_le16(event.payload.bytes));
            } else {
                klog("[MALUM-WIFI-NATIVE] SAE external auth payload rejected (bytes=%zu)\n",
                     event.payload.count);
            }
        } else if (event.type == kExtAuthFrame && sae_started_ && same_bytes(bssid_, event.peer, 6)) {
            const auto frame = sae_event_body(event.payload);
            if (frame.count) external_auth_(input_context_, 2, frame);
        } else if (event.type == kExtAuthTxStatus && event.payload.count >= 4 &&
                   load_le32(event.payload.bytes) == mgmt_id_) {
            klog("[MALUM-WIFI-NATIVE] SAE TX completion (status=%u)\n", event.status);
        }
    }
    if (event.type == kPskSupEvent) {
        klog("[MALUM-WIFI-NATIVE] firmware PSK_SUP status=%u reason=%u peer=%04x fw_sup=%u\n", event.status,
             event.reason, mac_tag(event.peer), fw_supplicant_);
        if (fw_supplicant_ && !sae_) {
            if (event.status == kSupKeyedStatus &&
                (station_ == Station::Associated || station_ == Station::Joining ||
                 station_ == Station::Connected)) {
                station_ = Station::Connected;
                klog("[MALUM-WIFI-NATIVE] firmware supplicant keyed; station connected\n");
            } else if (event.reason != 0) {
                last_disconnect_reason_ = static_cast<uint16_t>(event.reason);
                last_disconnect_deauth_ = true;
                station_ = Station::Failed;
            }
        }
        return;
    }
    if (event.type == kAuthEvent || event.type == kAssocEvent) {
        // Status 2 is no answer, 5 no acknowledgement; anything else with a reason is the access point refusing.
        if (station_ == Station::Joining)
            klog("[MALUM-WIFI-NATIVE] join step %s (status=%u reason=%u try=%u ms=%u)\n",
                 event.type == kAuthEvent ? "auth" : "assoc", event.status, event.reason, join_tries_,
                 static_cast<unsigned>((probe_usec() - join_began_us_) / 1000));
        return;
    }
    if (event.type == kSetSsidEvent && event.status != kEventSuccess && station_ == Station::Joining) {
        // Sent by service(): a command from here would reuse the buffer this event is still in.
        join_retry_ = event.status != kEventAborted && join_again();
        klog("[MALUM-WIFI-NATIVE] join try %u failed (status=%u ms=%u again=%u)\n", join_tries_, event.status,
             static_cast<unsigned>((probe_usec() - join_began_us_) / 1000), join_retry_);
        if (join_retry_) return;
    }
    const bool down = event.type == kDeauthEvent || event.type == kDeauthIndEvent ||
                      event.type == kDisassocIndEvent || (event.type == kLinkEvent && !(event.flags & 1u));
    if (down || (event.type == kSetSsidEvent && event.status != 0)) {
        klog("[MALUM-WIFI-NATIVE] station link failed (event=%u status=%u reason=%u peer=%04x)\n", event.type,
             event.status, event.reason, mac_tag(event.peer));
        last_disconnect_reason_ = static_cast<uint16_t>(event.reason ? event.reason : 1u);
        last_disconnect_deauth_ = (event.type != kDisassocIndEvent);
        station_ = Station::Failed;
        return;
    }
    if (station_ == Station::Joining && event.type == kSetSsidEvent && same_bytes(event.peer, bssid_, 6)) {
        station_ = open_ ? Station::Connected : Station::Associated;
        klog("[MALUM-WIFI-NATIVE] station associated (%s)\n",
             open_ ? "open -> connected"
                   : (sae_ ? "awaiting host WPA3 handshake" : "awaiting host WPA2 handshake"));
    }
}

bool ControlLink::service() noexcept {
    uint32_t signals = 0, mailbox = 0;
    if (!poll(signals, mailbox)) return false;
    for (unsigned n = 0; n < kFramesPerPass && drain_; ++n) {
        SdpcmHeader header{};
        if (!receive(header)) return false;
        drain_ = header.size != 0;
        frames_received_ += drain_;
        counters_->frames += drain_;
    }
    if (join_retry_ && !send_join() && station_ == Station::Joining) {
        last_disconnect_reason_ = 1;
        station_ = Station::Failed;
    }
    return true;
}

ControlLink::Tx ControlLink::send_data_in_place(uint8_t *frame, size_t payload_bytes) noexcept {
    const ByteView packet{frame + kStationFrameHead, payload_bytes};
    const bool eapol_ok =
        (station_ == Station::Joining || station_ == Station::Associated) && eapol_frame(packet);
    if ((station_ != Station::Connected && !eapol_ok) || payload_bytes < 14 ||
        payload_bytes > kStationFrameMax)
        return Tx::Failed;
    const auto credit = static_cast<uint8_t>(credit_ - sequence_);
    const uint8_t priority = fast_ & kFastPriority ? frame_priority(packet) : 0;
    if (!credit || credit >= 0x80u || global_flow_ ||
        (priority_flow_ & (1u << priority_flow_bit(priority)))) {
        ++counters_->tx_blocked;
        return Tx::Blocked;
    }
    const unsigned size = static_cast<unsigned>(kStationFrameHead + payload_bytes);
    const unsigned padded = sdpcm_tx_padded(size, (fast_ & kFastBusy) != 0);
    pack_station_data(frame, static_cast<uint16_t>(size), sequence_);
    frame[13] = priority;
    mem_zero(frame + size, padded - size);
    if (!bus_.fifo(Direction::Write, frame, padded)) return Tx::Failed;
    ++sequence_;
    return Tx::Sent;
}

ControlLink::Tx ControlLink::send_data(ByteView packet) noexcept {
    if (packet.count < 14 || packet.count > kStationFrameMax) return Tx::Failed;
    alignas(8) uint8_t frame[sdpcm_round_block(kStationFrameHead + kStationFrameMax)];
    mem_copy(frame + kStationFrameHead, packet.bytes, packet.count);
    return send_data_in_place(frame, packet.count);
}

} // namespace malum::wifi_native
