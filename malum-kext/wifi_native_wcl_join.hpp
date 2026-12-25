#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_scan.hpp"
#include "wifi_native_channels.hpp"

namespace malum::wifi_native {
class ControlLink;
struct JoinScan;
struct StationBss;
} // namespace malum::wifi_native

namespace malum::wifi_native::native {

inline constexpr uint32_t kWclAssociate = 442;
inline constexpr size_t kWclAssociateBytes = 0x6fc;
// apple80211_key's cipher type for the text of a WPA3 password. 26B131's own driver takes up to 64 bytes.
inline constexpr uint32_t kCipherSaePassword = 10;
// Text instead of a key: either protocol can be meant.
constexpr bool is_password(uint32_t cipher) noexcept {
    return cipher == 9 || cipher == kCipherSaePassword;
}
// People post their logs, so the length of a password stays out of them.
constexpr uint32_t logged_key_bytes(uint32_t cipher, uint32_t bytes) noexcept {
    return is_password(cipher) ? 0 : bytes;
}

enum class PersonalAuthentication { Open, Wpa2Psk, Wpa3Sae };
enum class JoinRequestResult { Valid, Invalid, UnsupportedAuthentication };

struct WclJoinCandidate {
    uint8_t bssid[6];
    uint16_t chanspec;
};

struct WclJoinRequest {
    PersonalAuthentication authentication;
    ByteView ssid;
    unsigned candidate_count;
    // The SSID, candidate records and association IEs borrow the request buffer.
    ByteView candidates;
    ByteView association_ies;

    bool candidate_at(unsigned index, WclJoinCandidate &out) const noexcept;
    uint32_t candidate_rank(const ScanBss &bss) const noexcept;
};

JoinRequestResult read_wcl_join_request(ByteView wire, WclJoinRequest &out) noexcept;

// Where to look for the network, cheapest first: the channels macOS last saw it on, asked by name where the
// country rules allow it, then every channel by listening, then every allowed channel by name.
struct JoinChannels {
    uint16_t asked[10], listened[10], everywhere[kFirmwareScanChannelMax];
    unsigned asked_count, listened_count, everywhere_count;
};
void plan_join_channels(const WclJoinRequest &request, const FirmwareScanChannels &allowed,
                        JoinChannels &out) noexcept;

// Writes the beacon of the access point in use the way macOS asks for it. `buffer` holds kWclBeaconBytesMax bytes.
struct BeaconCapture {
    uint8_t *buffer;
    size_t *length;
};
void capture_selected_beacon(void *context, const ScanBss &bss) noexcept;

// Runs on the radio worker. Success means the firmware accepted the join
// command. Association and authorization arrive separately.
bool begin_wcl_personal_join(ControlLink &radio, ByteView wire, StationBss &selected) noexcept;
bool begin_wcl_native_join(ControlLink &radio, ByteView wire, const uint8_t *pmk, unsigned pmk_len,
                           bool pmk_passphrase, StationBss &selected, uint8_t *beacon_out = nullptr,
                           size_t *beacon_len = nullptr,
                           const FirmwareScanChannels *allowed = nullptr) noexcept;

} // namespace malum::wifi_native::native
