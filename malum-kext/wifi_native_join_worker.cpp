/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_wcl_join.hpp"
#include "wifi_native_wcl_scan.hpp"
#include "cyw43455_link.hpp"

namespace ravyn::wifi_native::native {

namespace {
struct BeaconCapture {
    uint8_t *buffer;
    size_t *length;
};

void capture_selected_beacon(void *context, const ScanBss &bss) noexcept {
    auto *cap = static_cast<BeaconCapture *>(context);
    if (!cap || !cap->buffer || !cap->length) return;
    *cap->length = write_wcl_beacon(bss, cap->buffer, kWclBeaconBytesMax);
}
} // namespace

bool begin_wcl_personal_join(ControlLink &radio, ByteView wire, StationBss &selected) noexcept {
    return begin_wcl_native_join(radio, wire, nullptr, 0, false, selected);
}

bool begin_wcl_native_join(ControlLink &radio, ByteView wire, const uint8_t *pmk, unsigned pmk_len,
                           bool pmk_passphrase, StationBss &selected, uint8_t *beacon_out,
                           size_t *beacon_len) noexcept {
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
    if (!radio.join_native(request.ssid, rsn, kAnyBssid, station, sae, open, pmk, pmk_len, pmk_passphrase,
                           rank, &request, beacon_out ? capture_selected_beacon : nullptr, &cap))
        return false;
    mem_copy(&selected, &station, sizeof(selected));
    return true;
}

} // namespace ravyn::wifi_native::native
