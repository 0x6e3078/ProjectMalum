/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_registry.hpp"

#include "radio_policy.hpp"
#include "wifi_io80211_26b131.hpp"
#include "wifi_native_sae_join.hpp"
#include "wifi_native_scan_worker.hpp"
#include "wifi_native_skywalk.hpp"
#include "wifi_native_wcl_join.hpp"
#include "wifi_native_wpa2.hpp"

inline void *operator new(size_t, void *memory) noexcept {
    return memory;
}

namespace malum::wifi_native::native {
namespace {

using Identify = bool (*)(sdio::Bcm2712Host &, Backplane &, WlanCores &, bool) noexcept;

// Queries that fill the values macOS shows. One at a time, so they never hold up traffic together.
enum class Telemetry : uint8_t { Rssi, Noise, Rate, RateWord, TxPower, Count };
constexpr uint64_t kTelemetryUs = 200000;      // Each value is refreshed once a second when idle.
constexpr uint64_t kTelemetryBusyUs = 1000000; // Throttle synchronous iovars during active traffic.
constexpr unsigned kRxGroup = 32;              // Must stay below the receive queue's capacity.
constexpr unsigned kTxPerPass = 64;

struct NativeStation {
    // Kept for restarts: the staged firmware stays mapped for the whole boot.
    MmioRegion firmware;
    FirmwareDescriptor descriptor{};
    Identify identify{};
    bool is_d0{};
    malum::radio::RestartBudget restarts;
    uint32_t fast{};
    uint32_t diagnostics{}; // malum_wifi_diag
    alignas(sdio::Dat1Interrupt) uint8_t dat1_memory[sizeof(sdio::Dat1Interrupt)];

    sdio::Bcm2712Host host;
    Backplane bus{host};
    ControlLink radio{bus};
    Wpa2Supplicant wpa2;
    PendingEapolReply pending_eapol{};
    InstalledKey pairwise_key{};
    SaeJoin sae;
    bool sae_link{};     // The current join uses SAE.
    bool sae_accepted{}; // It ended well and sae.pmk() is valid.
    uint16_t early_bytes{};
    uint8_t early_eapol[256]{}; // Message 1, when it overtakes the preparations for it.
    bool roam_pending{};
    uint64_t tx_ok{};
    uint64_t rx_ok{};
    LinkCounters counters{};
    ::IOSkywalkPacket *rx_group[kRxGroup]{};
    unsigned rx_grouped{};
    unsigned scan_frames{};
    uint8_t telemetry_step{};
    uint8_t telemetry_refused{}; // One bit per query the firmware does not know.
    uint64_t telemetry_us{};
    LinkReporter reporter;
    uint8_t reports_logged{}; // The first few of each connection are shown.
    uint64_t published_us{};
    uint64_t last_traffic_us{};
    StationEndpoint endpoint;
};

struct ScanDelivery {
    ScanEvents &events;
    const WclScanRequest &request;
    const EscanTarget &target;
    int16_t fallback_noise;
    unsigned seen;
    unsigned reported;
};

void forget_handshake(NativeStation &station) noexcept {
    station.wpa2.reset();
    erase_secret(&station.pending_eapol, sizeof(station.pending_eapol));
    erase_secret(&station.pairwise_key, sizeof(station.pairwise_key));
    station.sae.reset();
    station.sae_link = station.sae_accepted = false;
    station.early_bytes = 0;
}

void post_assoc_failure(StationEndpoint &endpoint, uint16_t status, uint16_t reason,
                        const uint8_t *bssid) noexcept {
    uint8_t assoc[kAssocEventBytes];
    write_assoc_event(assoc, status, reason, true, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageAssocComplete, {assoc, sizeof(assoc)});
    uint8_t set_ssid[kSetSsidEventBytes];
    write_set_ssid_event(set_ssid, status, reason, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageSetSsidComplete, {set_ssid, sizeof(set_ssid)});
    uint8_t connect[kConnectCompleteBytes];
    write_connect_complete_event(connect, status, reason, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageConnectComplete, {connect, sizeof(connect)});
}

void post_link_status(StationEndpoint &endpoint, const uint8_t *bssid, bool link_up,
                      uint32_t reason) noexcept {
    uint8_t link[kLinkStatusIndBytes];
    write_link_status_ind(link, bssid, link_up, reason);
    post_stock_scan_event(&endpoint.wcl, kMessageLinkStatusInd, {link, sizeof(link)});
}

void post_assoc_success(StationEndpoint &endpoint, const uint8_t *bssid,
                        bool send_connect_complete) noexcept {
    uint8_t assoc[kAssocEventBytes];
    write_assoc_event(assoc, 0, 0, true, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageAssocComplete, {assoc, sizeof(assoc)});
    uint8_t set_ssid[kSetSsidEventBytes];
    write_set_ssid_event(set_ssid, 0, 0, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageSetSsidComplete, {set_ssid, sizeof(set_ssid)});
    post_link_status(endpoint, bssid, true, 0);
    if (send_connect_complete) {
        uint8_t connect[kConnectCompleteBytes];
        write_connect_complete_event(connect, 0, 0, bssid);
        post_stock_scan_event(&endpoint.wcl, kMessageConnectComplete, {connect, sizeof(connect)});
    }
}

void post_connect_complete(StationEndpoint &endpoint, const uint8_t *bssid) noexcept {
    uint8_t connect[kConnectCompleteBytes];
    write_connect_complete_event(connect, 0, 0, bssid);
    post_stock_scan_event(&endpoint.wcl, kMessageConnectComplete, {connect, sizeof(connect)});
}

void post_deauth(StationEndpoint &endpoint, uint16_t reason, const uint8_t *bssid, bool is_deauth) noexcept {
    uint8_t deauth[kDeauthDisassocBytes];
    write_deauth_disassoc_event(deauth, reason, bssid, is_deauth);
    post_stock_scan_event(&endpoint.wcl, kMessageDeauthDisassoc, {deauth, sizeof(deauth)});
    post_link_status(endpoint, bssid, false, reason);
}

[[gnu::cold, clang::minsize]] void read_firmware_channels(ControlLink &radio,
                                                          FirmwareScanChannels &channels) noexcept {
    uint8_t country[12];
    if (radio.iovar(kGetIovar, "country", country, sizeof(country)))
        (void)read_firmware_country({country, sizeof(country)}, channels.country);

    uint8_t data[1536]; // BRCMF_DCMD_MEDLEN for firmware chanspec lists.
    if (!parse_firmware_scan_channels(radio.read_chanspecs(data, sizeof(data)), channels)) {
        klog("[MALUM-WIFI-NATIVE] native firmware channel list unavailable\n");
        return;
    }
    unsigned kept = 0, active = 0, dfs = 0;
    for (unsigned index = 0; index < channels.count; ++index) {
        auto channel = channels.entries[index];
        uint32_t info = 0;
        if (!radio.read_channel_info(channel.chanspec, info)) {
            klog("[MALUM-WIFI-NATIVE] native per_chan_info failed chanspec=%04x\n", channel.chanspec);
            channels.count = 0;
            return;
        }
        channel.flags = firmware_scan_flags(channel.flags, info);
        if (!channel.flags) continue;
        channels.entries[kept++] = channel;
        active += (channel.flags & kChannelActive) != 0;
        dfs += (channel.flags & kChannelDfs) != 0;
    }
    channels.count = kept;
    klog("[MALUM-WIFI-NATIVE] native firmware channels count=%u active=%u dfs=%u country=%s\n", kept, active,
         dfs, channels.country);
}

enum class ScanPart { Everything, Ask, Listen };

// Asking by name finds hidden networks but is not allowed on every channel, so such a scan has two parts: ask
// where the country rules allow it, then listen on the other channels.
bool build_scan_target(const WclScanRequest &request, const FirmwareScanChannels &allowed, ScanPart part,
                       EscanTarget &target, uint16_t (&channels)[kFirmwareScanChannelMax],
                       ByteView (&ssids)[kEscanMaxSsids]) noexcept {
    if (request.channel_count > kEscanMaxChannels || request.ssid_count > kEscanMaxSsids) return false;
    target = {part == ScanPart::Ask, channels, 0, ssids, request.ssid_count};
    for (unsigned index = 0; index < allowed.count; ++index) {
        const auto channel = allowed.entries[index];
        const bool may_ask = (channel.flags & kChannelActive) != 0;
        if ((part == ScanPart::Ask && !may_ask) || (part == ScanPart::Listen && may_ask)) continue;
        bool selected = !request.channel_count;
        for (unsigned item = 0; item < request.channel_count && !selected; ++item) {
            WclChannel requested{};
            selected = request.channel_at(item, requested) &&
                       primary_scan_chanspec(requested.number, requested.flags) == channel.chanspec;
        }
        if (selected) channels[target.channel_count++] = channel.chanspec;
    }
    if (!target.channel_count) return false;
    for (unsigned index = 0; index < request.ssid_count; ++index)
        if (!request.ssid_at(index, ssids[index])) return false;
    return true;
}

bool matches_scan(const ScanDelivery &delivery, const ScanBss &bss) noexcept {
    const auto &request = delivery.request;
    constexpr uint8_t broadcast[] = {255, 255, 255, 255, 255, 255};
    if (!matches_bssid(same_bytes(request.bssid, broadcast, sizeof(broadcast)) ? kAnyBssid : request.bssid,
                       bss.bssid))
        return false;
    const auto band = (bss.chanspec & 0xc000u) == 0xc000u ? kChannel5Ghz : kChannel2Ghz;
    const auto observed = primary_scan_chanspec(wcl_primary_channel(bss.chanspec), band);
    bool channel_match = false;
    for (unsigned index = 0; index < delivery.target.channel_count && !channel_match; ++index)
        channel_match = delivery.target.channels[index] == observed;
    if (!channel_match) return false;
    if (!request.ssid_count) return true;
    for (unsigned index = 0; index < request.ssid_count; ++index) {
        ByteView ssid{};
        if (request.ssid_at(index, ssid) &&
            (!ssid.count ||
             (ssid.count == bss.ssid.count && same_bytes(ssid.bytes, bss.ssid.bytes, ssid.count))))
            return true;
    }
    return false;
}

void flush_pending_eapol(NativeStation &station) noexcept {
    auto &p = station.pending_eapol;
    if (!p.active) return;
    const auto st = station.radio.station();
    if (p.sent_us && (st == ControlLink::Station::Idle || st == ControlLink::Station::Failed)) {
        erase_secret(&p, sizeof(p)); // The link ended while its keys were waiting.
        return;
    }
    const auto step = service_pending_eapol(p, station.pairwise_key, station.radio, now_usec());
    if (!step.done) return;
    const char *what = p.action == Wpa2Supplicant::Action::SendM2                   ? "M1->M2"
                       : p.action == Wpa2Supplicant::Action::InstallPtkGtkAndSendM4 ? "M3->M4"
                                                                                    : "G1->G2";
    klog("[MALUM-WIFI-NATIVE] native WPA2 %s sent=%u bytes=%zu attempts=%u new_keys=%u installed=%u\n", what,
         step.sent, p.frame_len, p.attempts, step.keys, step.installed);
    erase_secret(&p, sizeof(p));
}

void deliver_received(NativeStation &station) noexcept {
    const unsigned count = station.rx_grouped;
    if (!count) return;
    auto &endpoint = station.endpoint;
    station.rx_grouped = 0;
    if (deliver_skywalk_packets(*endpoint.pool, *endpoint.rx, station.rx_group, count)) {
        station.rx_ok += count;
        endpoint.rx_packets = station.rx_ok;
    } else {
        station.counters.rx_refused += count;
    }
}

void receive_frame(void *context, ByteView frame) noexcept {
    auto &station = *static_cast<NativeStation *>(context);
    auto &endpoint = station.endpoint;
    const auto st = station.radio.station();
    const bool is_eapol = eapol_frame(frame);
    if (is_eapol && station.wpa2.armed()) {
        Wpa2Supplicant::Result res{};
        station.wpa2.process_eapol(frame, malum::wifi_native::native::aes128_decrypt_block, res);
        if (res.action == Wpa2Supplicant::Action::SendM2 ||
            res.action == Wpa2Supplicant::Action::InstallPtkGtkAndSendM4 ||
            res.action == Wpa2Supplicant::Action::InstallGtkAndSendG2) {
            // Sent by the worker after this pass. Doing it here would run firmware commands, which receive
            // frames themselves, while the caller is still reading this one's buffer.
            (void)stage_pending_eapol(station.pending_eapol, res);
        } else if (res.action == Wpa2Supplicant::Action::MicMismatch) {
            klog("[MALUM-WIFI-NATIVE] native WPA2 EAPOL MIC mismatch (wrong password?)\n");
        } else if (station.wpa2.message1_waits()) {
            klog("[MALUM-WIFI-NATIVE] native WPA2 M1 waits for the association request\n");
        } else {
            klog("[MALUM-WIFI-NATIVE] native WPA2 EAPOL ignored (info=%02x%02x bytes=%zu)\n",
                 frame.count > 20 ? frame.bytes[19] : 0u, frame.count > 20 ? frame.bytes[20] : 0u,
                 frame.count);
        }
        erase_secret(&res, sizeof(res));
        return;
    }
    if (is_eapol && station.sae_link) {
        if (frame.count <= sizeof(station.early_eapol)) {
            mem_copy(station.early_eapol, frame.bytes, frame.count);
            station.early_bytes = static_cast<uint16_t>(frame.count);
        }
        return;
    }
    if ((st == ControlLink::Station::Connected || (st == ControlLink::Station::Associated && is_eapol)) &&
        endpoint.pool && endpoint.rx) {
        auto *packet = fill_skywalk_packet(*endpoint.pool, frame);
        if (packet)
            station.rx_group[station.rx_grouped++] = packet;
        else
            ++station.counters.rx_no_buffer;
        if (is_eapol || !(station.fast & kFastBusy) || station.rx_grouped == kRxGroup)
            deliver_received(station);
        if (is_eapol)
            klog("[MALUM-WIFI-NATIVE] native EAPOL RX bytes=%zu queued=%u\n", frame.count, packet != nullptr);
    }
}

[[gnu::cold, clang::minsize]] void dispose(NativeStation *station) noexcept {
    forget_handshake(*station);
    erase_secret(station->endpoint.cached_pmk, sizeof(station->endpoint.cached_pmk));
    erase_secret(station->endpoint.key_ring, sizeof(station->endpoint.key_ring));
    if (station->endpoint.lock) kpi_IOLockFree(station->endpoint.lock);
    station->~NativeStation();
    kpi_IOFreeData(station, sizeof(NativeStation));
}

bool is_broadcast_or_zero(const uint8_t *mac) noexcept {
    constexpr uint8_t ff[6]{0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    return same_bytes(mac, ff, 6) || same_bytes(mac, kAnyBssid, 6);
}

void service_cipher_keys(NativeStation &station) noexcept {
    auto &endpoint = station.endpoint;
    for (;;) {
        PendingCipherKey item{};
        bool have = false;
        kpi_IOLockLock(endpoint.lock);
        if (endpoint.key_head != endpoint.key_tail) {
            mem_copy(&item, &endpoint.key_ring[endpoint.key_head], sizeof(item));
            erase_secret(&endpoint.key_ring[endpoint.key_head], sizeof(PendingCipherKey));
            endpoint.key_head = (endpoint.key_head + 1u) % StationEndpoint::kKeyRingSize;
            have = true;
        }
        kpi_IOLockUnlock(endpoint.lock);
        if (!have) break;

        if (item.cipher_type == 6u || is_password(item.cipher_type)) {
            kpi_IOLockLock(endpoint.lock);
            erase_secret(endpoint.cached_pmk, sizeof(endpoint.cached_pmk));
            if (item.key_len && item.key_len <= sizeof(endpoint.cached_pmk)) {
                mem_copy(endpoint.cached_pmk, item.key_data, item.key_len);
                endpoint.cached_pmk_len = item.key_len;
            } else {
                endpoint.cached_pmk_len = 0;
            }
            endpoint.cached_pmk_text = is_password(item.cipher_type);
            kpi_IOLockUnlock(endpoint.lock);
            klog("[MALUM-WIFI-NATIVE] native PMK cached len=%u pass=%u\n",
                 logged_key_bytes(item.cipher_type, item.key_len), is_password(item.cipher_type));
        } else if (item.cipher_type == 0u) {
            (void)station.radio.clear_keys();
            erase_secret(station.pairwise_key.group, sizeof(station.pairwise_key.group));
            klog("[MALUM-WIFI-NATIVE] native cipher keys cleared\n");
        } else if (item.cipher_type == 5u || item.cipher_type == 8u) {
            const bool pairwise = !is_broadcast_or_zero(item.key_ea) && item.key_index == 0u;
            const bool ok = station.radio.set_ccmp_key(pairwise, item.key_index,
                                                       item.key_len ? item.key_data : nullptr, nullptr);
            // What the radio holds in this slot is no longer what the handshake put there.
            if (!pairwise && item.key_index < 6u) station.pairwise_key.group[item.key_index].valid = false;
            klog("[MALUM-WIFI-NATIVE] native key applied cipher=%u pairwise=%u idx=%u ok=%u\n",
                 item.cipher_type, pairwise, item.key_index, ok);
            if (ok && station.radio.authorize()) {
                kpi_IOLockLock(endpoint.lock);
                endpoint.connected = true;
                kpi_IOLockUnlock(endpoint.lock);
                klog("[MALUM-WIFI-NATIVE] native host RSN authorized -> Connected\n");
            }
        } else {
            klog("[MALUM-WIFI-NATIVE] native cipher=%u ignored\n", item.cipher_type);
        }
        erase_secret(&item, sizeof(item));
    }
}

void on_external_auth(void *context, unsigned what, ByteView frame) noexcept {
    static_cast<NativeStation *>(context)->sae.event(what, frame);
}

void on_roam_started(void *context) noexcept {
    if (context) static_cast<NativeStation *>(context)->roam_pending = true;
}

// What macOS may ask about the access point in use. Called with the lock held.
void remember_access_point(StationEndpoint &endpoint, const StationBss &selected, ByteView beacon,
                           ByteView rsn) noexcept {
    const int16_t noise = endpoint.cached_noise;
    mem_copy(&endpoint.active_bss, &selected, sizeof(selected));
    if (beacon.count && beacon.count <= sizeof(endpoint.active_beacon)) {
        mem_copy(endpoint.active_beacon, beacon.bytes, beacon.count);
        if (load_le16(endpoint.active_beacon + 0x34) == 0 && noise < 0 && noise >= -127) {
            store_le16(endpoint.active_beacon + 0x34, static_cast<uint16_t>(noise));
            if (selected.rssi < 0 && selected.rssi >= -127)
                store_le16(endpoint.active_beacon + 0x36,
                           static_cast<uint16_t>(selected.rssi > noise ? selected.rssi - noise : 0));
        }
        endpoint.active_beacon_len = beacon.count;
    } else {
        endpoint.active_beacon_len = 0;
    }
    if (rsn.bytes && rsn.count && rsn.count <= sizeof(endpoint.active_rsn)) {
        mem_copy(endpoint.active_rsn, rsn.bytes, rsn.count);
        endpoint.active_rsn_len = rsn.count;
    } else {
        endpoint.active_rsn_len = 0;
    }
    endpoint.cached_rssi = selected.rssi;
}

void service_roam(NativeStation &station, ControlLink::Station &prev_state) noexcept {
    if (!station.roam_pending) return;
    station.roam_pending = false;
    auto &endpoint = station.endpoint;
    JoinSecret secret;
    uint8_t active_mac[6];
    uint8_t old_bssid[6];
    kpi_IOLockLock(endpoint.lock);
    secret.set(endpoint.cached_pmk, endpoint.cached_pmk_len, endpoint.cached_pmk_text);
    mem_copy(active_mac, endpoint.radio_address, sizeof(active_mac));
    mem_copy(old_bssid, endpoint.active_bss.bssid, sizeof(old_bssid));
    kpi_IOLockUnlock(endpoint.lock);
    if (!station.sae_link) (void)secret.make_wpa2_key(station.radio.ssid());
    const bool have_pmk = secret.count == 32 && !secret.text;

    StationBss new_bss{};
    uint8_t rsn[kRsnIeMax];
    unsigned rsn_len = 0;
    uint8_t beacon[kWclBeaconBytesMax];
    size_t beacon_len = 0;
    BeaconCapture capture{beacon, &beacon_len};
    if (have_pmk &&
        station.radio.confirm_wpa2_roam(new_bss, rsn, rsn_len, capture_selected_beacon, &capture)) {
        erase_secret(&station.pending_eapol, sizeof(station.pending_eapol));
        // The roam removed the radio's keys.
        erase_secret(&station.pairwise_key, sizeof(station.pairwise_key));
        station.wpa2.reset();
        const bool armed =
            station.wpa2.arm(secret.bytes, new_bss.bssid, active_mac, {rsn, rsn_len}, now_usec());
        erase_secret(&secret, sizeof(secret));
        if (armed) {
            kpi_IOLockLock(endpoint.lock);
            remember_access_point(endpoint, new_bss, {beacon, beacon_len}, {rsn, rsn_len});
            endpoint.connected = false;
            kpi_IOLockUnlock(endpoint.lock);
            prev_state = ControlLink::Station::Associated;
            klog("[MALUM-WIFI-NATIVE] native WPA2 roam re-armed for bssid=%04x\n", mac_tag(new_bss.bssid));
            return;
        }
    }
    erase_secret(&secret, sizeof(secret));
    forget_handshake(station);
    (void)station.radio.disconnect();
    kpi_IOLockLock(endpoint.lock);
    endpoint.associated = false;
    endpoint.connected = false;
    endpoint.connect_complete_sent = false;
    endpoint.active_beacon_len = 0;
    endpoint.active_rsn_len = 0;
    kpi_IOLockUnlock(endpoint.lock);
    post_deauth(endpoint, 1, old_bssid, true);
    prev_state = ControlLink::Station::Idle;
}

void service_leave_and_abort(NativeStation &station, ControlLink::Station &prev_state) noexcept {
    auto &endpoint = station.endpoint;
    kpi_IOLockLock(endpoint.lock);
    const bool leave = endpoint.leave_pending;
    const bool abort = endpoint.join_abort_pending;
    const bool lost = leave && endpoint.leave_involuntary;
    endpoint.leave_pending = false;
    endpoint.join_abort_pending = false;
    uint8_t bssid[6];
    mem_copy(bssid, endpoint.active_bss.bssid, 6);
    kpi_IOLockUnlock(endpoint.lock);
    if (!leave && !abort) return;

    const bool was_joining = (prev_state == ControlLink::Station::Joining);
    const bool was_up =
        (prev_state == ControlLink::Station::Associated || prev_state == ControlLink::Station::Connected);
    if (lost && was_up) ++station.counters.links_lost;
    forget_handshake(station);
    (void)station.radio.disconnect();
    kpi_IOLockLock(endpoint.lock);
    endpoint.associated = false;
    endpoint.connected = false;
    endpoint.connect_complete_sent = false;
    endpoint.cached_rssi = 0;
    endpoint.cached_rate_mbps = 0;
    endpoint.active_beacon_len = 0;
    endpoint.active_rsn_len = 0;
    mem_zero(&endpoint.active_bss, sizeof(endpoint.active_bss));
    kpi_IOLockUnlock(endpoint.lock);
    prev_state = ControlLink::Station::Idle;
    if (abort && was_joining)
        post_assoc_failure(endpoint, 1, 1, bssid);
    else if (leave && was_up)
        post_link_status(endpoint, bssid, false, 0);
    klog("[MALUM-WIFI-NATIVE] native station disconnected (leave=%u abort=%u)\n", leave, abort);
}

void service_power(NativeStation &station) noexcept {
    auto &endpoint = station.endpoint;
    bool pending = false;
    bool target = true;
    kpi_IOLockLock(endpoint.lock);
    if (endpoint.power_pending) {
        pending = true;
        target = endpoint.power_target;
        endpoint.power_pending = false;
    }
    const bool in_use = endpoint.associated || endpoint.connected || endpoint.join_pending;
    const bool announce = endpoint.announce_pending && !in_use;
    endpoint.announce_pending = false;
    kpi_IOLockUnlock(endpoint.lock);
    bool ok = true;
    if (pending) {
        ok = station.radio.set_radio_power(target);
        klog("[MALUM-WIFI-NATIVE] native radio power=%u ok=%u\n", target, ok);
    }
    // airportd marks an interface that attaches after it has started as unavailable and refuses to
    // auto-join until it hears otherwise. Nobody listens to the announcement made before the attach,
    // so announce again when macOS asks for the radio to be on, even if it is on already. A connection
    // that exists or is being requested is left alone.
    if (announce && target && ok) (void)publish_mac80211_availability(true);
}

void service_country(NativeStation &station) noexcept {
    auto &endpoint = station.endpoint;
    char cc[3]{};
    bool pending = false;
    kpi_IOLockLock(endpoint.lock);
    if (endpoint.country_pending && endpoint.radio_up) {
        mem_copy(cc, endpoint.pending_country, sizeof(cc));
        endpoint.country_pending = false;
        pending = true;
    }
    kpi_IOLockUnlock(endpoint.lock);
    if (!pending) return;
    const bool ok = station.radio.set_country(cc);
    if (ok) {
        FirmwareScanChannels updated;
        mem_zero(&updated, sizeof(updated));
        read_firmware_channels(station.radio, updated);
        if (updated.count) {
            kpi_IOLockLock(endpoint.lock);
            mem_copy(&endpoint.channels, &updated, sizeof(updated));
            kpi_IOLockUnlock(endpoint.lock);
        }
    }
    klog("[MALUM-WIFI-NATIVE] native setCOUNTRY_CODE %s ok=%u\n", cc, ok);
}

void service_mac_address(NativeStation &station) noexcept {
    auto &endpoint = station.endpoint;
    uint8_t mac[6];
    bool pending = false;
    kpi_IOLockLock(endpoint.lock);
    if (endpoint.mac_pending) {
        mem_copy(mac, endpoint.pending_address, sizeof(mac));
        endpoint.mac_pending = false;
        pending = !same_bytes(mac, endpoint.radio_address, sizeof(mac));
    }
    kpi_IOLockUnlock(endpoint.lock);
    if (!pending) return;
    if (station.radio.set_cur_etheraddr(mac)) {
        kpi_IOLockLock(endpoint.lock);
        mem_copy(endpoint.radio_address, mac, sizeof(mac));
        kpi_IOLockUnlock(endpoint.lock);
    }
}

void service_join(NativeStation &station, ControlLink::Station &prev_state) noexcept {
    auto &endpoint = station.endpoint;
    uint8_t request[kWclAssociateBytes];
    JoinSecret secret{};
    uint8_t old_bssid[6];
    bool was_up = false;
    kpi_IOLockLock(endpoint.lock);
    const bool pending = endpoint.join_pending;
    if (pending) {
        mem_copy(request, endpoint.join_request, sizeof(request));
        secret.set(endpoint.cached_pmk, endpoint.cached_pmk_len, endpoint.cached_pmk_text);
        was_up = endpoint.associated || endpoint.connected;
        mem_copy(old_bssid, endpoint.active_bss.bssid, sizeof(old_bssid));
        endpoint.join_pending = false;
    }
    kpi_IOLockUnlock(endpoint.lock);
    if (!pending) return;

    station.roam_pending = false;
    forget_handshake(station);
    if (was_up) {
        kpi_IOLockLock(endpoint.lock);
        endpoint.associated = false;
        endpoint.connected = false;
        endpoint.connect_complete_sent = false;
        endpoint.active_beacon_len = 0;
        endpoint.active_rsn_len = 0;
        kpi_IOLockUnlock(endpoint.lock);
        post_link_status(endpoint, old_bssid, false, 0);
    }
    StationBss selected{};
    uint8_t beacon[kWclBeaconBytesMax];
    size_t beacon_len = 0;
    WclJoinRequest parsed{};
    const bool readable =
        read_wcl_join_request({request, sizeof(request)}, parsed) == JoinRequestResult::Valid;
    if (readable && parsed.authentication == PersonalAuthentication::Wpa2Psk && secret.text)
        klog("[MALUM-WIFI-NATIVE] WPA2 key from a password (ok=%u)\n", secret.make_wpa2_key(parsed.ssid));
    bool submitted = begin_wcl_native_join(station.radio, {request, sizeof(request)},
                                           secret.count ? secret.bytes : nullptr, secret.count, secret.text,
                                           selected, beacon, &beacon_len, &endpoint.channels);
    if (submitted) {
        uint8_t active_mac[6];
        kpi_IOLockLock(endpoint.lock);
        mem_copy(active_mac, endpoint.radio_address, sizeof(active_mac));
        kpi_IOLockUnlock(endpoint.lock);
        if (station.radio.sae()) {
            station.sae_link = secret.text && station.sae.arm({secret.bytes, secret.count}, parsed.ssid,
                                                              active_mac, now_usec());
            submitted = station.sae_link;
            if (!submitted) {
                klog("[MALUM-WIFI-NATIVE] WPA3 join without a password\n");
                (void)station.radio.disconnect();
            }
        } else if (station.radio.fw_supplicant()) {
            // service_wpa2() finds out what the association request really held.
            (void)station.wpa2.arm(secret.bytes, selected.bssid, active_mac, {}, now_usec());
        }
    }
    erase_secret(&secret, sizeof(secret));
    if (!submitted) {
        WclJoinCandidate cand{};
        const uint8_t *fail_bssid = readable && parsed.candidate_at(0, cand) ? cand.bssid : kAnyBssid;
        kpi_IOLockLock(endpoint.lock);
        const bool replaced = endpoint.join_pending;
        kpi_IOLockUnlock(endpoint.lock);
        klog("[MALUM-WIFI-NATIVE] native WCL join submit failed (replaced=%u)\n", replaced);
        // macOS has moved on to another network and would take the failure for that one's.
        if (!replaced) post_assoc_failure(endpoint, 1, 1, fail_bssid);
        prev_state = ControlLink::Station::Idle;
        return;
    }

    const auto assoc_rsn = station.radio.last_assoc_rsn();
    int16_t live_noise = 0;
    const bool got_noise = station.radio.read_noise(live_noise);
    kpi_IOLockLock(endpoint.lock);
    if (got_noise) endpoint.cached_noise = live_noise;
    remember_access_point(endpoint, selected, {beacon, beacon_len}, assoc_rsn);
    endpoint.associated = false;
    endpoint.connected = false;
    endpoint.connect_complete_sent = false;
    endpoint.cached_rate_mbps = (selected.chanspec & 0xc000u) == 0xc000u ? 433u : 72u;
    endpoint.rate_word = 0;
    station.telemetry_refused = 0;
    kpi_IOLockUnlock(endpoint.lock);
    prev_state = ControlLink::Station::Joining;
}

void service_wpa2(NativeStation &station) noexcept {
    if (!station.wpa2.needs_assoc_rsn()) return;
    Wpa2Supplicant::Result res{};
    const auto step = confirm_assoc_rsn(station.wpa2, station.radio, res);
    if (step.done) {
        const bool waited = res.action == Wpa2Supplicant::Action::SendM2;
        if (waited) (void)stage_pending_eapol(station.pending_eapol, res);
        klog("[MALUM-WIFI-NATIVE] WPA2 association request read=%u changed=%u m1_waited=%u\n", step.read,
             step.changed, waited);
    }
    erase_secret(&res, sizeof(res));
}

void service_sae(NativeStation &station) noexcept {
    if (!station.sae_link) return;
    auto &endpoint = station.endpoint; // Only this thread changes active_bss and radio_address.
    const auto result = station.sae.service(station.radio, endpoint.active_bss, kpi_read_random, now_usec());
    if (result == SaeJoin::Result::Accepted) station.sae_accepted = true;
    if (!station.sae_accepted || station.wpa2.armed() ||
        station.radio.station() != ControlLink::Station::Associated)
        return;
    // Message 2 repeats what the firmware put into its association request.
    uint8_t ies[kRsnIeMax + kRsnxeMax], rsnxe[kRsnxeMax];
    unsigned rsnxe_bytes = 0;
    unsigned bytes = station.radio.association_rsn(ies, rsnxe, rsnxe_bytes);
    if (bytes) {
        mem_copy(ies + bytes, rsnxe, rsnxe_bytes);
        bytes += rsnxe_bytes;
    } else {
        const auto asked = station.radio.last_assoc_rsn();
        mem_copy(ies, asked.bytes, asked.count);
        bytes = static_cast<unsigned>(asked.count);
    }
    uint64_t seed = 0;
    kpi_read_random(&seed, sizeof(seed));
    const bool armed = station.wpa2.arm_sae(station.sae.pmk(), endpoint.active_bss, endpoint.radio_address,
                                            {ies, bytes}, seed);
    klog("[MALUM-WIFI-NATIVE] WPA3 handshake ready=%u (ies=%u rsnxe=%u early=%u)\n", armed, bytes,
         rsnxe_bytes, station.early_bytes);
    if (armed && station.early_bytes) receive_frame(&station, {station.early_eapol, station.early_bytes});
    station.early_bytes = 0;
}

void service_station_state(NativeStation &station, ControlLink::Station &prev_state) noexcept {
    auto &endpoint = station.endpoint;
    const auto cur = station.radio.station();
    if (cur == prev_state) return;

    uint8_t bssid[6];
    mem_copy(bssid, station.radio.bssid(), 6);
    if (cur == ControlLink::Station::Associated) {
        int16_t noise = 0;
        const bool got_noise = station.radio.read_noise(noise);
        const bool host_rsn = !station.radio.fw_supplicant();
        kpi_IOLockLock(endpoint.lock);
        if (got_noise) endpoint.cached_noise = noise;
        endpoint.associated = true;
        if (host_rsn) endpoint.connect_complete_sent = true;
        kpi_IOLockUnlock(endpoint.lock);
        klog("[MALUM-WIFI-NATIVE] native WCL posting assoc complete (bssid=%04x host_rsn=%u)\n",
             mac_tag(bssid), host_rsn);
        post_assoc_success(endpoint, bssid, host_rsn);
    } else if (cur == ControlLink::Station::Connected) {
        int16_t rssi = 0, noise = 0;
        uint32_t rate = 0;
        const bool got_rssi = station.radio.read_rssi(rssi);
        const bool got_noise = station.radio.read_noise(noise);
        const bool got_rate = station.radio.read_rate(rate);
        kpi_IOLockLock(endpoint.lock);
        const bool need_assoc = !endpoint.associated;
        const bool need_connect = !endpoint.connect_complete_sent;
        endpoint.associated = true;
        endpoint.connected = true;
        endpoint.connect_complete_sent = true;
        if (got_rssi) endpoint.cached_rssi = rssi;
        if (got_noise) endpoint.cached_noise = noise;
        if (got_rate) endpoint.cached_rate_mbps = rate;
        kpi_IOLockUnlock(endpoint.lock);
        if (need_assoc) {
            klog("[MALUM-WIFI-NATIVE] native WCL posting assoc+connect complete (bssid=%04x)\n",
                 mac_tag(bssid));
            post_assoc_success(endpoint, bssid, need_connect);
        } else if (need_connect) {
            klog("[MALUM-WIFI-NATIVE] native WCL posting connect complete (bssid=%04x)\n", mac_tag(bssid));
            post_connect_complete(endpoint, bssid);
        }
    } else if (cur == ControlLink::Station::Failed) {
        const uint16_t reason =
            station.radio.last_disconnect_reason() ? station.radio.last_disconnect_reason() : 1u;
        const bool is_deauth = station.radio.last_disconnect_deauth();
        kpi_IOLockLock(endpoint.lock);
        const bool during_join = !endpoint.connect_complete_sent;
        const bool was_associated = endpoint.associated;
        endpoint.associated = false;
        endpoint.connected = false;
        endpoint.connect_complete_sent = false;
        endpoint.cached_rssi = 0;
        endpoint.cached_rate_mbps = 0;
        endpoint.active_beacon_len = 0;
        endpoint.active_rsn_len = 0;
        kpi_IOLockUnlock(endpoint.lock);
        if (during_join && was_associated) {
            klog("[MALUM-WIFI-NATIVE] native WCL handshake failed reason=%u bssid=%04x\n", reason,
                 mac_tag(bssid));
            uint8_t connect[kConnectCompleteBytes];
            write_connect_complete_event(connect, 1, reason, bssid);
            post_stock_scan_event(&endpoint.wcl, kMessageConnectComplete, {connect, sizeof(connect)});
            post_link_status(endpoint, bssid, false, reason);
        } else if (during_join) {
            klog("[MALUM-WIFI-NATIVE] native WCL join failed reason=%u bssid=%04x\n", reason, mac_tag(bssid));
            post_assoc_failure(endpoint, 1, reason, bssid);
        } else {
            klog("[MALUM-WIFI-NATIVE] native WCL link lost reason=%u deauth=%u bssid=%04x\n", reason,
                 is_deauth, mac_tag(bssid));
            ++station.counters.links_lost;
            post_deauth(endpoint, reason, bssid, is_deauth);
        }
        // The password was right, so what the access point disliked is how it was used.
        if (during_join && station.sae_accepted) station.sae.association_refused();
        forget_handshake(station);
        (void)station.radio.disconnect();
        prev_state = ControlLink::Station::Idle;
        return;
    }
    prev_state = cur;
}

bool service_tx_ring(NativeStation &station) noexcept {
    auto &endpoint = station.endpoint;
    if (!endpoint.tx) return false;
    ::IOSkywalkPacket *batch[kTxPerPass];
    uint8_t rings[kTxPerPass];
    kpi_IOLockLock(endpoint.lock);
    const unsigned count = endpoint.tx_waiting.pop_batch(batch, rings, kTxPerPass);
    bool more = endpoint.tx_waiting.count() != 0;
    kpi_IOLockUnlock(endpoint.lock);
    if (!count) return false;

    ::IOSkywalkPacket *done[kTxPerPass];
    unsigned done_count = 0;
    unsigned retry_from = count;
    alignas(8) uint8_t sdpcm_buf[sdpcm_round_block(kStationFrameHead + kStationFrameMax)];
    for (unsigned i = 0; i < count; ++i) {
        const unsigned payload_len =
            copy_skywalk_tx_payload(*batch[i], sdpcm_buf + kStationFrameHead, kStationFrameMax);
        const auto tx =
            payload_len ? station.radio.send_data_in_place(sdpcm_buf, payload_len) : ControlLink::Tx::Failed;
        if (tx == ControlLink::Tx::Blocked) {
            retry_from = i;
            more = true;
            break;
        }
        if (tx == ControlLink::Tx::Sent) {
            ++station.tx_ok;
            endpoint.tx_packets = station.tx_ok;
        } else {
            ++station.counters.tx_dropped;
        }
        done[done_count++] = batch[i];
    }
    if (done_count) complete_skywalk_tx_packets(*endpoint.tx, done, done_count);
    if (retry_from < count) {
        kpi_IOLockLock(endpoint.lock);
        for (unsigned j = count; j > retry_from; --j)
            endpoint.tx_waiting.push_front(rings[j - 1], batch[j - 1]);
        kpi_IOLockUnlock(endpoint.lock);
    }
    return more;
}

[[gnu::cold]] void stop_dat1(NativeStation &station) noexcept {
    kpi_IOLockLock(station.endpoint.lock);
    auto *dat1 = station.endpoint.dat1;
    station.endpoint.dat1 = nullptr;
    kpi_IOLockUnlock(station.endpoint.lock);
    if (dat1) dat1->~Dat1Interrupt();
}

// Without the interrupt the worker polls, so a failure here only costs speed.
[[gnu::cold]] void start_dat1(NativeStation &station) noexcept {
    if (!(station.fast & kFastIrq)) return;
    auto *dat1 = new (station.dat1_memory) sdio::Dat1Interrupt(station.host);
    if (!dat1->start()) {
        klog("[MALUM-WIFI-NATIVE] no DAT1 interrupt; polling instead\n");
        dat1->~Dat1Interrupt();
        return;
    }
    kpi_IOLockLock(station.endpoint.lock);
    station.endpoint.dat1 = dat1;
    kpi_IOLockUnlock(station.endpoint.lock);
}

// How long the worker rests between passes. `moved` means this pass read or sent at least one frame.
bool rest(NativeStation &station, bool active, bool moved) noexcept {
    // Ported from Pectin (github.com/Cosmo/pectin, e46f20bc) by FynnHicken; MIT license.
    if (station.radio.has_rx_pending()) return true;
    if (moved && (station.fast & kFastBusy)) return true;
    const unsigned idle_ms = active ? 1u : (station.endpoint.radio_up ? 10u : 20u);
    auto *dat1 = station.endpoint.dat1; // Only this thread changes it.
    if (!dat1) {
        kpi_IOSleep(idle_ms);
        return true;
    }
    if (!dat1->rearm_after_drain((station.fast & kFastBusy) ? 8u : 0u)) return false;
    const unsigned wait_ms =
        active ? 5u : (station.radio.station() == ControlLink::Station::Connected ? 100u : idle_ms);
    uint64_t now = 0, delta = 0;
    kpi_clock_get_uptime(&now);
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(wait_ms) * 1000000ull, &delta);
    (void)dat1->wait(now + delta);
    return true;
}

// A scan takes seconds and runs on this thread, so everything that cannot wait that long happens here.
bool during_scan(void *context) noexcept {
    auto &station = *static_cast<NativeStation *>(context);
    auto &endpoint = station.endpoint;
    station.host.begin_firmware_probe();
    deliver_received(station);
    flush_pending_eapol(station);
    const uint64_t sent = station.tx_ok;
    (void)service_tx_ring(station);
    kpi_IOLockLock(endpoint.lock);
    const bool stop = endpoint.leave_pending || endpoint.join_pending || endpoint.join_abort_pending ||
                      endpoint.power_pending || endpoint.scan_abort_pending;
    kpi_IOLockUnlock(endpoint.lock);
    if (stop) return false;
    const unsigned frames = station.radio.frames_received();
    const bool moved = frames != station.scan_frames || station.tx_ok != sent;
    station.scan_frames = frames;
    // A failed rearm is an SDIO error, which the scan meets again on its next read.
    if (!rest(station, true, moved)) kpi_IOSleep(1);
    return true;
}

void service_telemetry(NativeStation &station, bool busy) noexcept {
    const uint64_t now = now_usec();
    const uint64_t interval = busy ? kTelemetryBusyUs : kTelemetryUs;
    if (now - station.telemetry_us < interval) return;
    station.telemetry_us = now;
    const auto step = static_cast<Telemetry>(station.telemetry_step);
    const auto bit = static_cast<uint8_t>(1u << station.telemetry_step);
    station.telemetry_step =
        static_cast<uint8_t>((station.telemetry_step + 1u) % static_cast<unsigned>(Telemetry::Count));
    if (station.telemetry_refused & bit) return;
    auto &endpoint = station.endpoint;
    int16_t dbm = 0;
    uint32_t value = 0;
    uint8_t power = 0;
    bool ok = false;
    switch (step) {
    case Telemetry::Rssi:
        ok = station.radio.read_rssi(dbm);
        break;
    case Telemetry::Noise:
        ok = !(station.diagnostics & kDiagNoNoise) && station.radio.read_noise(dbm);
        break;
    case Telemetry::Rate:
        ok = station.radio.read_rate(value);
        break;
    case Telemetry::RateWord:
        ok = station.radio.read_rate_word(value);
        if (!ok) station.telemetry_refused |= bit;
        break;
    default:
        ok = station.radio.read_tx_power(power);
        if (!ok) station.telemetry_refused |= bit;
        break;
    }
    if (!ok) return;
    kpi_IOLockLock(endpoint.lock);
    if (step == Telemetry::Rssi)
        endpoint.cached_rssi = dbm;
    else if (step == Telemetry::Noise)
        endpoint.cached_noise = dbm;
    else if (step == Telemetry::Rate)
        endpoint.cached_rate_mbps = value;
    else if (step == Telemetry::RateWord)
        endpoint.rate_word = value;
    else
        endpoint.tx_quarter_dbm = power;
    kpi_IOLockUnlock(endpoint.lock);
}

// Tells macOS every few seconds what the link did.
[[gnu::cold, clang::minsize]] void service_link_report(NativeStation &station) noexcept {
    const uint64_t now = now_usec();
    if (!station.reporter.due(now)) return;
    FirmwareTotals totals{};
    const bool asked = station.reporter.asks();
    const bool got = asked && station.radio.read_totals(totals);
    LinkChange change{};
    const bool first = !station.reporter.update(now, got ? &totals : nullptr, station.rx_ok, change);
    if (asked && !station.reporter.asks())
        klog("[MALUM-WIFI-NATIVE] firmware counters not usable; reporting received frames only\n");
    if (first) {
        station.reports_logged = 0;
        return;
    }
    if (station.reports_logged < 3) {
        ++station.reports_logged;
        klog("[MALUM-WIFI-NATIVE] link report beacons=%u known=%u rx=%u tx=%u fail=%u\n",
             change.firmware.beacons, change.firmware_known, change.rx, change.firmware.tx,
             change.firmware.tx_fail);
    }
    auto &endpoint = station.endpoint;
    kpi_IOLockLock(endpoint.lock);
    const int16_t rssi = endpoint.cached_rssi, noise = endpoint.cached_noise;
    const uint32_t mbps = endpoint.cached_rate_mbps;
    kpi_IOLockUnlock(endpoint.lock);
    uint8_t message[kLinkQualityBytes];
    write_link_quality(message, change, rssi, noise, mbps);
    post_stock_scan_event(&endpoint.wcl, kMessageLinkQuality, {message, sizeof(message)});
}

void publish_counters(NativeStation &station) noexcept {
    const uint64_t now = now_usec();
    if (now - station.published_us < 1000000u) return;
    station.published_us = now;
    auto &link = station.host.fast();
    const uint32_t in_use = (station.fast & ~(kFastDdr50 | kFastDma | kFastIrq)) |
                            (station.host.ddr50() ? kFastDdr50 : 0u) | (link.on(kFastDma) ? kFastDma : 0u) |
                            (station.endpoint.dat1 ? kFastIrq : 0u);
    publish_link_counters(station.counters, in_use);
}

// Power the chip up, load its firmware and make it ready to join. Every wait inside is bounded.
[[gnu::cold, clang::minsize]] bool bring_up(NativeStation &station) noexcept {
    WlanCores cores{};
    if (!station.host.initialize(station.is_d0) || !station.identify(station.host, station.bus, cores, true))
        return false;
    station.host.fast().allow(station.fast);
    station.radio.set_fast(station.fast);
    station.radio.set_diagnostics(station.diagnostics);
    station.radio.set_counters(station.counters);
    station.radio.set_during_scan(during_scan, &station);
    station.scan_frames = 0;
    station.host.begin_firmware_probe();
    if (!start_radio(station.host, station.bus, cores, station.firmware, station.descriptor, station.radio,
                     station.endpoint.address) ||
        !station.radio.prepare_station(receive_frame, on_external_auth, on_roam_started, &station))
        return false;
    station.host.enable_dma();
    station.restarts.came_up(now_usec());
    klog("[MALUM-WIFI-NATIVE] link: %s, %s (malum_wifi_fast=%u)\n",
         station.host.ddr50() ? "DDR50" : "50 MHz high speed",
         station.host.fast().on(kFastDma) ? "DMA" : "PIO", station.fast);
    return true;
}

// The transport died: an SDIO error, a halted firmware or a lost frame boundary. Tell macOS the link is gone,
// then power-cycle the chip and load the firmware again. The interface stays registered throughout, so macOS
// rejoins by itself. Returns false once the restart budget is used up.
[[gnu::cold, clang::minsize]] bool restart_transport(NativeStation &station,
                                                     ControlLink::Station &prev_state) noexcept {
    auto &endpoint = station.endpoint;
    uint8_t bssid[6];
    kpi_IOLockLock(endpoint.lock);
    const bool wanted_on = endpoint.radio_up;
    const bool was_up = endpoint.associated || endpoint.connected;
    mem_copy(bssid, endpoint.active_bss.bssid, sizeof(bssid));
    endpoint.power_pending = false;
    endpoint.leave_pending = false;
    endpoint.join_abort_pending = false;
    endpoint.associated = false;
    endpoint.connected = false;
    endpoint.connect_complete_sent = false;
    endpoint.cached_rssi = 0;
    endpoint.cached_rate_mbps = 0;
    endpoint.active_beacon_len = 0;
    endpoint.active_rsn_len = 0;
    kpi_IOLockUnlock(endpoint.lock);
    ++station.counters.restarts;
    if (was_up) ++station.counters.links_lost;
    deliver_received(station);
    stop_mac80211_requests(endpoint);
    stop_dat1(station);
    forget_handshake(station);
    station.roam_pending = false;
    if (was_up)
        post_deauth(endpoint, 1, bssid, true);
    else if (prev_state == ControlLink::Station::Joining)
        post_assoc_failure(endpoint, 1, 1, bssid);
    prev_state = ControlLink::Station::Idle;

    bool up = false;
    while (!up && station.restarts.take(now_usec())) {
        klog("[MALUM-WIFI-NATIVE] restarting the radio (attempt %u of %u)\n", station.restarts.used(),
             malum::radio::RestartBudget::kMaxRestarts);
        station.host.shutdown();
        station.radio.~ControlLink();
        station.bus.~Backplane();
        new (&station.bus) Backplane(station.host);
        new (&station.radio) ControlLink(station.bus);
        up = bring_up(station);
    }
    if (!up) return false;
    start_dat1(station);

    kpi_IOLockLock(endpoint.lock);
    // The firmware starts powered on, with the board address and its default country.
    const bool on = endpoint.power_pending ? endpoint.power_target : wanted_on;
    endpoint.radio_up = on;
    endpoint.power_target = on;
    endpoint.power_pending = !on;
    if (!same_bytes(endpoint.radio_address, endpoint.address, sizeof(endpoint.address))) {
        if (!endpoint.mac_pending)
            mem_copy(endpoint.pending_address, endpoint.radio_address, sizeof(endpoint.pending_address));
        mem_copy(endpoint.radio_address, endpoint.address, sizeof(endpoint.radio_address));
        endpoint.mac_pending = true;
    }
    if (endpoint.pending_country[0]) endpoint.country_pending = true;
    endpoint.accepting = true;
    kpi_IOLockUnlock(endpoint.lock);
    klog("[MALUM-WIFI-NATIVE] radio restarted\n");
    return true;
}

void worker(void *context) noexcept {
    auto *station = static_cast<NativeStation *>(context);
    if (!start_mac80211_service(station->endpoint)) {
        dispose(station);
        kpi_IOExitThread();
        return;
    }
    station->host.begin_firmware_probe();
    start_dat1(*station);
    auto prev_state = ControlLink::Station::Idle;
    for (;;) {
        station->host.begin_firmware_probe();
        service_leave_and_abort(*station, prev_state);
        service_power(*station);
        service_mac_address(*station);
        service_cipher_keys(*station);
        service_join(*station, prev_state);
        const unsigned received = station->radio.frames_received();
        const uint64_t sent = station->tx_ok;
        if (!station->radio.service()) {
            if (restart_transport(*station, prev_state)) continue;
            station->host.shutdown();
            (void)publish_mac80211_availability(false);
            klog("[MALUM-WIFI-NATIVE] native firmware transport stopped; Wi-Fi is off until the next boot\n");
            break;
        }
        deliver_received(*station);
        service_sae(*station);
        service_wpa2(*station);
        flush_pending_eapol(*station);
        service_roam(*station, prev_state);
        service_station_state(*station, prev_state);
        const bool tx_busy = service_tx_ring(*station);
        const auto cur_st = station->radio.station();
        if (cur_st != ControlLink::Station::Joining && cur_st != ControlLink::Station::Associated &&
            !station->pending_eapol.active) {
            service_country(*station);
            service_mac80211_scan(station->endpoint);
        }

        const auto st = station->radio.station();
        const bool pass_busy =
            tx_busy || station->radio.frames_received() != received || station->tx_ok != sent;
        if (st == ControlLink::Station::Connected) {
            service_telemetry(*station, pass_busy);
            service_link_report(*station);
        } else if (st != ControlLink::Station::Roaming) {
            station->reporter.stop();
        }
        publish_counters(*station);
        deliver_received(*station); // Frames that arrived while the firmware was answering a query.
        const bool moved = station->radio.frames_received() != received || station->tx_ok != sent;
        const uint64_t now_us = now_usec();
        if (moved || tx_busy) station->last_traffic_us = now_us;
        const bool recent_io = station->last_traffic_us != 0u && (now_us - station->last_traffic_us) < 50000u;
        const bool active = tx_busy || moved || recent_io || st == ControlLink::Station::Joining ||
                            st == ControlLink::Station::Associated;
        // A failed rearm is an SDIO error; service() meets it again on the next pass and restarts the radio.
        if (!rest(*station, active, moved)) kpi_IOSleep(1);
    }
    kpi_IOExitThread();
}

} // namespace

namespace {

// Asking by name sends the network's name and the radio's address. When macOS wants the scan private, a made-up
// address is used for as long as it lasts. That needs an idle radio: a connection is tied to its address.
class ScanAddress {
  public:
    explicit ScanAddress(StationEndpoint &station) noexcept : station_(station) {}
    bool hide() noexcept {
        if (station_.radio->station() != ControlLink::Station::Idle) return false;
        uint64_t mix = now_usec() ^ (static_cast<uint64_t>(load_le32(station_.address + 2)) << 21);
        mix = (mix ^ (mix >> 30)) * 0xbf58476d1ce4e5b9ull;
        mix = (mix ^ (mix >> 27)) * 0x94d049bb133111ebull;
        mix ^= mix >> 31;
        for (unsigned i = 0; i < 6; ++i)
            address_[i] = static_cast<uint8_t>(mix >> (8u * i));
        address_[0] = static_cast<uint8_t>((address_[0] & 0xfcu) | 2u); // Unicast, locally administered.
        hidden_ = station_.radio->set_cur_etheraddr(address_);
        return hidden_;
    }
    ~ScanAddress() {
        if (!hidden_ || station_.radio->set_cur_etheraddr(station_.radio_address)) return;
        // The worker tries again before it does anything else with the radio.
        kpi_IOLockLock(station_.lock);
        if (!station_.mac_pending)
            mem_copy(station_.pending_address, station_.radio_address, sizeof(station_.pending_address));
        mem_copy(station_.radio_address, address_, sizeof(address_));
        station_.mac_pending = true;
        kpi_IOLockUnlock(station_.lock);
    }

  private:
    StationEndpoint &station_;
    uint8_t address_[6]{};
    bool hidden_ = false;
};

bool names_a_network(const WclScanRequest &request) noexcept {
    ByteView ssid{};
    for (unsigned index = 0; index < request.ssid_count; ++index)
        if (request.ssid_at(index, ssid) && ssid.count) return true;
    return false;
}

} // namespace

void service_mac80211_scan(StationEndpoint &station) noexcept {
    kpi_IOLockLock(station.lock);
    const bool pending = station.scan_pending;
    if (pending) {
        station.scan_running = true;
        station.scan_abort_pending = false;
        station.scan_pending = false;
    }
    kpi_IOLockUnlock(station.lock);
    if (!pending) return;

    ScanEvents events(post_stock_scan_event, &station.wcl, station.scan_event);
    WclScanRequest request{};
    uint16_t channels[kFirmwareScanChannelMax];
    ByteView ssids[kEscanMaxSsids];
    EscanTarget target{};
    const bool readable =
        read_wcl_scan_request({station.scan_request, sizeof(station.scan_request)}, request);
    int16_t live_noise = 0;
    if (readable && station.radio->read_noise(live_noise)) {
        kpi_IOLockLock(station.lock);
        station.cached_noise = live_noise;
        kpi_IOLockUnlock(station.lock);
    }
    kpi_IOLockLock(station.lock);
    const int16_t fallback_noise = station.cached_noise;
    kpi_IOLockUnlock(station.lock);
    const auto report = [](void *context, const ScanBss &bss) {
        auto &state = *static_cast<ScanDelivery *>(context);
        ++state.seen;
        if (matches_scan(state, bss)) {
            ++state.reported;
            if (bss.phy_noise == 0 && state.fallback_noise < 0 && state.fallback_noise >= -127) {
                ScanBss copy = bss;
                copy.phy_noise = state.fallback_noise;
                copy.snr = static_cast<int16_t>(copy.rssi > copy.phy_noise ? copy.rssi - copy.phy_noise : 0);
                state.events.report(copy);
            } else {
                state.events.report(bss);
            }
        }
    };
    ScanAddress address(station);
    const bool ask = readable && request.scan_type == 1 && names_a_network(request) &&
                     (!request.private_address || address.hide());
    constexpr ScanPart asking[]{ScanPart::Ask, ScanPart::Listen}, listening[]{ScanPart::Everything};
    const auto *parts = ask ? asking : listening;
    const unsigned part_count = ask ? 2 : 1;
    bool any = false;
    uint32_t status = 0;
    if (station.quiet_when_connected && station.radio->station() == ControlLink::Station::Connected) {
        events.complete(0);
        kpi_IOLockLock(station.lock);
        station.scan_running = station.scan_abort_pending = false;
        kpi_IOLockUnlock(station.lock);
        return;
    }
    for (unsigned part = 0; readable && part < part_count && !status; ++part) {
        if (!build_scan_target(request, station.channels, parts[part], target, channels, ssids)) continue;
        any = true;
        klog("[MALUM-WIFI-NATIVE] native WCL scan requested type=%u private=%u active=%u channels=%u "
             "ssids=%u\n",
             request.scan_type, request.private_address, target.active, target.channel_count,
             target.ssid_count);
        ScanDelivery delivery{events, request, target, fallback_noise, 0, 0};
        ControlLink::ScanCompletion completion{};
        if (!station.radio->scan(nullptr, report, &delivery, &completion, &target))
            status = completion.received && completion.firmware_status
                         ? wcl_scan_status(completion.firmware_status)
                         : static_cast<uint32_t>(kIOReturnError);
        klog("[MALUM-WIFI-NATIVE] native WCL scan complete status=0x%x seen=%u reported=%u\n", status,
             delivery.seen, delivery.reported);
    }
    if (!any) {
        klog("[MALUM-WIFI-NATIVE] native WCL scan has no eligible channels (requested=%u active=%u)\n",
             request.channel_count, request.scan_type == 1);
        status = static_cast<uint32_t>(kIOReturnBadArgument);
    }
    events.complete(status);
    kpi_IOLockLock(station.lock);
    station.scan_running = false;
    station.scan_abort_pending = false;
    kpi_IOLockUnlock(station.lock);
}

void stop_mac80211_requests(StationEndpoint &station) noexcept {
    kpi_IOLockLock(station.lock);
    station.accepting = false;
    station.radio_up = false;
    const bool queued = station.scan_pending;
    station.scan_pending = false;
    kpi_IOLockUnlock(station.lock);
    if (queued) {
        ScanEvents events(post_stock_scan_event, &station.wcl, station.scan_event);
        events.complete(static_cast<uint32_t>(kIOReturnOffline));
    }
}

bool start_native_station(bool is_d0, const MmioRegion &firmware, const FirmwareDescriptor &descriptor,
                          bool (*identify)(sdio::Bcm2712Host &, Backplane &, WlanCores &,
                                           bool) noexcept) noexcept {
    void *memory = kpi_IOMallocData(sizeof(NativeStation));
    if (!memory) return false;
    auto *station = new (memory) NativeStation;
    mem_zero(&station->endpoint, sizeof(station->endpoint));
    station->endpoint.radio = &station->radio;
    station->endpoint.lock = kpi_IOLockAlloc();
    station->firmware = firmware;
    station->descriptor = descriptor;
    station->identify = identify;
    station->is_d0 = is_d0;
    uint32_t fast = 0;
    const bool given = kpi_PE_parse_boot_argn("malum_wifi_fast", &fast, sizeof(fast)) != 0;
    station->fast = fast_options(given, fast);
    station->endpoint.large_pool = (station->fast & kFastPool) != 0;
    (void)kpi_PE_parse_boot_argn("malum_wifi_diag", &station->diagnostics, sizeof(station->diagnostics));
    station->endpoint.quiet_when_connected = (station->diagnostics & kDiagNoScans) != 0;
    uint32_t wpa3 = 0;
    (void)kpi_PE_parse_boot_argn("malum_wifi_wpa3", &wpa3, sizeof(wpa3));
    station->endpoint.wpa3 = wpa3 != 0;
    read_board_power(firmware, descriptor, station->endpoint.board_quarter_dbm);
    if (station->endpoint.lock && bring_up(*station)) {
        mem_copy(station->endpoint.radio_address, station->endpoint.address,
                 sizeof(station->endpoint.radio_address));
        read_firmware_channels(station->radio, station->endpoint.channels);
        int16_t noise = 0;
        if (station->radio.read_noise(noise)) station->endpoint.cached_noise = noise;
        station->endpoint.radio_up = true;
        if (kpi_IOCreateThread(worker, station)) return true;
    }
    dispose(station);
    return false;
}

} // namespace malum::wifi_native::native
