/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_wcl_join.hpp"
#include "wifi_native_wcl_scan.hpp"
#include "cyw43455_link.hpp"

namespace malum::wifi_native::native {

void capture_selected_beacon(void *context, const ScanBss &bss) noexcept {
    auto *cap = static_cast<BeaconCapture *>(context);
    if (!cap || !cap->buffer || !cap->length) return;
    *cap->length = write_wcl_beacon(bss, cap->buffer, kWclBeaconBytesMax);
}

bool begin_wcl_personal_join(ControlLink &radio, ByteView wire, StationBss &selected) noexcept {
    return begin_wcl_native_join(radio, wire, nullptr, 0, false, selected);
}

bool begin_wcl_native_join(ControlLink &radio, ByteView wire, const uint8_t *pmk, unsigned pmk_len,
                           bool pmk_passphrase, StationBss &selected, uint8_t *beacon_out, size_t *beacon_len,
                           const FirmwareScanChannels *allowed) noexcept {
    WclJoinRequest request{};
    if (read_wcl_join_request(wire, request) != JoinRequestResult::Valid || !request.candidate_count)
        return false;
    const bool open = request.authentication == PersonalAuthentication::Open;
    const bool sae = request.authentication == PersonalAuthentication::Wpa3Sae;
    const auto rsn = open ? ByteView{} : find_ie(request.association_ies, 48);
    const auto rank = [](void *context, const ScanBss &bss) noexcept {
        return static_cast<const WclJoinRequest *>(context)->candidate_rank(bss);
    };
    if (beacon_len) *beacon_len = 0;
    BeaconCapture cap{beacon_out, beacon_len};
    StationBss station{};
    JoinChannels channels{};
    if (allowed) plan_join_channels(request, *allowed, channels);
    JoinScan scans[4];
    unsigned scan_count = 0;
    if (channels.asked_count) scans[scan_count++] = {channels.asked, channels.asked_count, true};
    if (channels.listened_count) scans[scan_count++] = {channels.listened, channels.listened_count, false};
    scans[scan_count++] = {nullptr, 0, false};
    if (channels.everywhere_count)
        scans[scan_count++] = {channels.everywhere, channels.everywhere_count, true};
    if (!radio.join_native(request.ssid, rsn, kAnyBssid, station, sae, open, pmk, pmk_len, pmk_passphrase,
                           rank, &request, beacon_out ? capture_selected_beacon : nullptr, &cap, scans,
                           scan_count))
        return false;
    mem_copy(&selected, &station, sizeof(selected));
    return true;
}

} // namespace malum::wifi_native::native
