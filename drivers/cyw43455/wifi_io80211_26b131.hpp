#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_control.hpp"
#include "wifi_link_report.hpp"

namespace malum::wifi_native::native {

inline constexpr size_t kCardCapabilityBytes = 0x1c;
inline constexpr uint32_t kMessageDriverAvailable = 0x37;
inline constexpr size_t kDriverAvailabilityBytes = 0xf8;
inline constexpr uint32_t kMessageDeauthDisassoc = 0xcb;
inline constexpr size_t kDeauthDisassocBytes = 20;
inline constexpr uint32_t kMessageAssocComplete = 0xd3;
inline constexpr size_t kAssocEventBytes = 28;
inline constexpr uint32_t kMessageSetSsidComplete = 0xd4;
inline constexpr size_t kSetSsidEventBytes = 20;
inline constexpr uint32_t kMessageConnectComplete = 0xd5;
inline constexpr size_t kConnectCompleteBytes = 164;
inline constexpr uint32_t kMessageLinkStatusInd = 0xd8;
inline constexpr size_t kLinkStatusIndBytes = 16;
inline constexpr uint32_t kMessageLinkQuality = 0x27;
inline constexpr size_t kLinkQualityBytes = 592;
inline constexpr size_t kChannelDataBytes = 16;
inline constexpr size_t kRateDataBytes = 24;
inline constexpr size_t kCipherKeyBytes = 148;

constexpr bool write_card_capabilities(uint8_t *destination, size_t capacity, bool wpa3 = false) noexcept {
    if (!destination || capacity < kCardCapabilityBytes) return false;
    for (size_t i = 0; i < kCardCapabilityBytes; ++i)
        destination[i] = 0;
    store_le32(destination, 1);
    // Match verified CYW43455 WPA2-PSK/CCMP + 802.11n/ac + async SCAN_DONE capabilities on 26B131.
    // byte 4: TKIP | AES | AES_CCM | PMGT (0x4e)
    // byte 5: SHSLOT | SHPREAMBLE | WPA1 | WPA2 | WPA (0xe6)
    // byte 6: WME | SHORT_GI_20 | SHORT_GI_40 (0x61)
    // byte 9: 0x40 (bit 46: required by Apple80211Scan to wait on SCAN_DONE semaphore for live scans)
    // byte 12..13: 0x0201 (stock AppleBCMWLANCore base capability bits)
    destination[4] = 0x4eu;
    destination[5] = 0xe6u;
    destination[6] = 0x61u;
    destination[9] = 0x40u;
    destination[12] = 0x01u;
    destination[13] = 0x02u;
    if (wpa3) { // As getCARD_CAPABILITIES does for the features "WPA3 SAE" and "Sae H2E".
        destination[13] |= 0x08u;
        destination[16] |= 0x08u;
    }
    return true;
}

constexpr void write_assoc_event(uint8_t (&destination)[kAssocEventBytes], uint16_t status, uint16_t reason,
                                 bool is_assoc, const uint8_t *bssid) noexcept {
    for (auto &byte : destination)
        byte = 0;
    store_le16(destination + 0, status);
    store_le16(destination + 2, reason);
    destination[4] = is_assoc ? 1u : 0u;
    if (bssid) {
        for (unsigned i = 0; i < 6; ++i)
            destination[5 + i] = bssid[i];
    }
    if (status) store_le32(destination + 20, 0xe0820400u | (status & 0xffu));
    if (reason) store_le32(destination + 24, 0xe0821000u + reason);
}

constexpr void write_set_ssid_event(uint8_t (&destination)[kSetSsidEventBytes], uint16_t status,
                                    uint16_t reason, const uint8_t *bssid) noexcept {
    for (auto &byte : destination)
        byte = 0;
    store_le16(destination + 0, status);
    store_le16(destination + 2, reason);
    if (bssid) {
        for (unsigned i = 0; i < 6; ++i)
            destination[4 + i] = bssid[i];
    }
    if (status) store_le32(destination + 12, 0xe0820400u | (status & 0xffu));
    if (reason) store_le32(destination + 16, 0xe0821000u + reason);
}

constexpr void write_connect_complete_event(uint8_t (&destination)[kConnectCompleteBytes], uint16_t status,
                                            uint16_t reason, const uint8_t *bssid) noexcept {
    for (auto &byte : destination)
        byte = 0;
    store_le16(destination + 0, status);
    store_le16(destination + 2, reason);
    if (bssid) {
        for (unsigned i = 0; i < 6; ++i)
            destination[4 + i] = bssid[i];
    }
}

constexpr void write_link_status_ind(uint8_t (&destination)[kLinkStatusIndBytes], const uint8_t *bssid,
                                     bool link_up, uint32_t reason) noexcept {
    for (auto &byte : destination)
        byte = 0;
    if (bssid) {
        for (unsigned i = 0; i < 6; ++i)
            destination[i] = bssid[i];
    }
    destination[6] = link_up ? 1u : 0u;
    destination[7] = 0u;
    const uint32_t mapped = (reason >= 1u && reason <= 9u) ? (reason - 1u) : 0xffu;
    store_le32(destination + 8, mapped);
}

// What happened on the link since the previous report. macOS leaves the network after 60 seconds in which
// no report shows a beacon or a frame. A level or rate of 0 is not known.
constexpr void write_link_quality(uint8_t (&destination)[kLinkQualityBytes], const LinkChange &change,
                                  int16_t rssi_dbm, int16_t noise_dbm, uint32_t tx_mbps) noexcept {
    for (auto &byte : destination)
        byte = 0;
    const bool rssi = rssi_dbm < 0 && rssi_dbm >= -127, noise = noise_dbm < 0 && noise_dbm >= -127;
    if (rssi) {
        destination[0] = 1;
        store_le32(destination + 4, static_cast<uint32_t>(static_cast<int32_t>(rssi_dbm)));
    }
    if (rssi && noise && rssi_dbm >= noise_dbm) {
        destination[11] = 1;
        store_le16(destination + 12, static_cast<uint16_t>(rssi_dbm - noise_dbm));
    }
    if (noise) {
        destination[14] = 1;
        store_le16(destination + 16, static_cast<uint16_t>(noise_dbm));
    }
    store_le32(destination + 100, change.firmware.tx_fail);
    store_le32(destination + 104, change.firmware.tx_retry);
    store_le32(destination + 108, change.firmware.tx);
    store_le32(destination + 116, change.rx);
    if (change.firmware_known) {
        store_le32(destination + 120, change.firmware.beacons);
        destination[128] = 1;
    }
    store_le32(destination + 144, tx_mbps * 1000u);
    destination[560] = destination[561] = 1; // The transmit and receive totals are valid.
}

// The end of a WCL_LEAVE_NETWORK request. Involuntary: the system gave the link up, nobody asked to leave.
struct LeaveRequest {
    uint32_t change_reason;
    bool involuntary;
};

constexpr LeaveRequest read_leave_request(const uint8_t *request) noexcept {
    return {load_le32(request + 12), request[17] != 0};
}

constexpr void write_deauth_disassoc_event(uint8_t (&destination)[kDeauthDisassocBytes], uint16_t reason,
                                           const uint8_t *bssid, bool is_deauth) noexcept {
    for (auto &byte : destination)
        byte = 0;
    store_le16(destination + 8, reason);
    if (bssid) {
        for (unsigned i = 0; i < 6; ++i)
            destination[10 + i] = bssid[i];
    }
    destination[16] = is_deauth ? 1u : 0u;
}

constexpr bool write_channel_data(uint8_t *destination, size_t capacity, uint32_t channel,
                                  uint32_t flags) noexcept {
    if (!destination || capacity < kChannelDataBytes || !channel) return false;
    store_le32(destination + 0, 1);
    store_le32(destination + 4, 1);
    store_le32(destination + 8, channel);
    store_le32(destination + 12, flags);
    return true;
}

constexpr bool write_rate_data(uint8_t *destination, size_t capacity, uint32_t mbps) noexcept {
    if (!destination || capacity < kRateDataBytes) return false;
    for (size_t i = 0; i < kRateDataBytes; ++i)
        destination[i] = 0;
    store_le32(destination + 0, 1);
    store_le32(destination + 4, 1);
    store_le32(destination + 8, mbps);
    return true;
}

// What the firmware's rate word says about the last data frame. Only 802.11n and 802.11ac rates have an index.
struct RateDetails {
    uint8_t mcs, streams;
    uint16_t mhz, guard_ns;
    bool vht;
};

constexpr bool decode_rate_word(uint32_t word, RateDetails &out) noexcept {
    const unsigned encoding = (word >> 24) & 7u, width = (word >> 16) & 7u;
    if ((encoding != 1 && encoding != 2) || width < 1 || width > 3) return false;
    out.vht = encoding == 2;
    out.mhz = static_cast<uint16_t>(10u << width);
    out.guard_ns = (word & (1u << 23)) ? 400 : 800;
    if (out.vht) {
        out.mcs = word & 15u;
        out.streams = (word >> 4) & 15u;
        return out.mcs <= 9 && out.streams >= 1 && out.streams <= 8;
    }
    out.mcs = word & 0x7fu;
    out.streams = static_cast<uint8_t>(out.mcs / 8u + 1u);
    return out.mcs <= 31;
}

// 10^(quarter_dbm / 40), rounded to the nearest milliwatt.
constexpr uint32_t quarter_dbm_to_mw(unsigned quarter_dbm) noexcept {
    constexpr uint64_t steps[]{10000, 12589, 15849, 19953, 25119, 31623, 39811, 50119, 63096, 79433};
    constexpr uint64_t quarters[]{10000, 10593, 11220, 11885};
    const unsigned dbm = quarter_dbm / 4u;
    uint64_t value = steps[dbm % 10u] * quarters[quarter_dbm % 4u];
    for (unsigned tens = dbm / 10u; tens; --tens)
        value *= 10u;
    return static_cast<uint32_t>((value + 50000000u) / 100000000u);
}

// The transmit power macOS is told: the firmware's setting, but never more than the board's calibration file
// allows for the band. Rate, country and temperature can lower the real output further. 0 means unknown.
constexpr uint32_t reported_tx_power_mw(unsigned setting, unsigned board_limit) noexcept {
    if (!setting || !board_limit || board_limit > 127u) return 0;
    return quarter_dbm_to_mw(setting < board_limit ? setting : board_limit);
}

constexpr void write_tx_power(uint8_t *destination, uint32_t mw) noexcept {
    store_le32(destination, 1);
    store_le32(destination + 4, 1); // milliwatts
    store_le32(destination + 8, mw);
}

constexpr void write_vht_rate(uint8_t *destination, const RateDetails &rate) noexcept {
    store_le32(destination, 1);
    store_le32(destination + 4, rate.mcs);
    store_le32(destination + 8, rate.streams);
    store_le32(destination + 12, rate.mhz);
    store_le32(destination + 16, rate.guard_ns);
}

constexpr void write_driver_availability(uint8_t (&destination)[kDriverAvailabilityBytes], bool available,
                                         uint32_t reason) noexcept {
    for (auto &byte : destination)
        byte = 0;
    store_le32(destination, 3);
    store_le32(destination + 0x08, available ? 1 : 0);
    store_le32(destination + 0x10, reason);
}

// 26B131 AppleBCMWLANCore::getRSSI writes 52 bytes and reports version 1.
// The single-measurement path returns the same dBm at offsets 0x0c and 0x1c.
inline constexpr size_t kRssiBytes = 52;

constexpr bool write_rssi(uint8_t *destination, size_t capacity, int16_t dbm) noexcept {
    if (!destination || capacity < kRssiBytes || dbm >= 0 || dbm < -127) return false;
    for (size_t i = 0; i < kRssiBytes; ++i)
        destination[i] = 0;
    store_le32(destination, 1);
    store_le32(destination + 0x04, 1);
    store_le32(destination + 0x0c, static_cast<uint32_t>(dbm));
    store_le32(destination + 0x1c, static_cast<uint32_t>(dbm));
    return true;
}

} // namespace malum::wifi_native::native
