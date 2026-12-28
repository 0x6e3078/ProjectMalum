#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_control.hpp"

namespace malum::wifi_native {

inline constexpr uint8_t kSdpcmControlChannel = 0;
inline constexpr uint8_t kSdpcmEventChannel = 1;

inline constexpr uint32_t kEscanEvent = 69;
inline constexpr uint32_t kEventSuccess = 0;
inline constexpr uint32_t kEventPartial = 8;
inline constexpr uint32_t kEventAborted = 4;
inline constexpr unsigned kEscanV1Bytes = 72;
inline constexpr unsigned kEscanV2Bytes = 80;

constexpr uint16_t load_le16(const uint8_t *bytes) noexcept {
    return static_cast<uint16_t>(bytes[0] | (static_cast<uint16_t>(bytes[1]) << 8));
}

constexpr uint16_t net_u16(const uint8_t *bytes) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(bytes[0]) << 8) | bytes[1]);
}

constexpr uint32_t net_u32(const uint8_t *bytes) noexcept {
    return (static_cast<uint32_t>(net_u16(bytes)) << 16) | net_u16(bytes + 2);
}

struct ByteView {
    const uint8_t *bytes;
    size_t count;
};

struct BdcFrame {
    ByteView ethernet;
    uint8_t interface;
    uint8_t priority;
};

constexpr bool parse_bdc(ByteView frame, BdcFrame &out) noexcept {
    constexpr unsigned header = 4;
    if (!frame.bytes || frame.count < header || frame.bytes[0] >> 4 != 2u) return false;
    const unsigned offset = header + 4u * frame.bytes[3];
    if (offset > frame.count || frame.count - offset < 14u) return false;
    out = {{frame.bytes + offset, frame.count - offset},
           static_cast<uint8_t>(frame.bytes[2] & 15u),
           static_cast<uint8_t>(frame.bytes[1] & 7u)};
    return true;
}

struct FirmwareEvent {
    uint32_t type;
    uint32_t status;
    uint32_t reason;
    uint16_t flags;
    uint8_t interface;
    uint8_t bsscfg;
    const uint8_t *peer;
    ByteView payload;
};

constexpr bool parse_firmware_event(ByteView frame, FirmwareEvent &out) noexcept {
    constexpr unsigned ethernet = 14, vendor = 10, event = 48;
    constexpr unsigned message = ethernet + vendor, payload = message + event;
    const auto *p = frame.bytes;
    if (!p || frame.count < payload || net_u16(p + 12) != 0x886cu || net_u16(p + ethernet) != 0x8001u ||
        p[19] || p[20] != 0x10u || p[21] != 0x18u || net_u16(p + 22) != 1u)
        return false;
    const auto *m = p + message;
    const uint32_t bytes = net_u32(m + 20);
    if (bytes > frame.count - payload) return false;
    out = {net_u32(m + 4), net_u32(m + 8), net_u32(m + 12), net_u16(m + 2),
           m[46],          m[47],          m + 24,          {p + payload, bytes}};
    return true;
}

constexpr unsigned passive_escan(uint8_t (&request)[kEscanV2Bytes], bool version2,
                                 uint16_t sync_id) noexcept {
    for (auto &byte : request)
        byte = 0;
    store_le32(request, version2 ? 2 : 1);
    store_le16(request + 4, 1); // WL_ESCAN_ACTION_START
    store_le16(request + 6, sync_id);
    auto *scan = request + 8;
    if (version2) {
        store_le16(scan, 2);
        store_le16(scan + 2, 72);
        scan += 4;
    }
    for (unsigned i = 36; i < 42; ++i)
        scan[i] = 0xff;           // Wildcard BSSID.
    scan[42] = 2;                 // Any BSS.
    scan[version2 ? 44 : 43] = 1; // Passive scan.
    const unsigned times = version2 ? 48 : 44;
    for (unsigned i = 0; i < 16; ++i)
        scan[times + i] = 0xff; // Firmware dwell and probe defaults.
    return version2 ? kEscanV2Bytes : kEscanV1Bytes;
}

// Ends the scan in progress. Only the action and the token matter, the rest is a valid empty request.
constexpr unsigned abort_escan(uint8_t (&request)[kEscanV2Bytes], bool version2, uint16_t sync_id) noexcept {
    const unsigned bytes = passive_escan(request, version2, sync_id);
    store_le16(request + 4, 3); // WL_ESCAN_ACTION_ABORT
    return bytes;
}

inline constexpr unsigned kEscanMaxChannels = 400;
inline constexpr unsigned kEscanMaxSsids = 10;
inline constexpr unsigned kEscanSsidBytes = 36;
inline constexpr unsigned kEscanTargetedBytes =
    kEscanV2Bytes + kEscanMaxChannels * sizeof(uint16_t) + kEscanMaxSsids * kEscanSsidBytes;

struct EscanTarget {
    bool active;
    const uint16_t *channels;
    unsigned channel_count;
    const ByteView *ssids;
    unsigned ssid_count;
};

constexpr unsigned targeted_escan(uint8_t (&request)[kEscanTargetedBytes], bool version2, uint16_t sync_id,
                                  const EscanTarget &target) noexcept {
    if (target.channel_count > kEscanMaxChannels || (target.channel_count && !target.channels) ||
        target.ssid_count > kEscanMaxSsids || (target.ssid_count && !target.ssids))
        return 0;
    const unsigned ssid_count = target.active && !target.ssid_count ? 1 : target.ssid_count;
    const unsigned channel_bytes = (target.channel_count * sizeof(uint16_t) + 3u) & ~3u;
    uint8_t header[kEscanV2Bytes];
    const unsigned fixed = passive_escan(header, version2, sync_id);
    const unsigned bytes = fixed + channel_bytes + ssid_count * kEscanSsidBytes;
    for (unsigned index = 0; index < fixed; ++index)
        request[index] = header[index];
    for (unsigned index = fixed; index < bytes; ++index)
        request[index] = 0;
    if (version2) store_le16(request + 10, static_cast<uint16_t>(bytes - 8));
    if (target.active) request[version2 ? 56 : 51] = 0;
    store_le32(request + fixed - 4, (ssid_count << 16) | target.channel_count);
    for (unsigned index = 0; index < target.channel_count; ++index)
        store_le16(request + fixed + index * sizeof(uint16_t), target.channels[index]);
    for (unsigned index = 0; index < target.ssid_count; ++index) {
        const auto ssid = target.ssids[index];
        if (ssid.count > 32 || (ssid.count && !ssid.bytes)) return 0;
        auto *entry = request + fixed + channel_bytes + index * kEscanSsidBytes;
        store_le32(entry, static_cast<uint32_t>(ssid.count));
        for (size_t byte = 0; byte < ssid.count; ++byte)
            entry[4 + byte] = ssid.bytes[byte];
    }
    return bytes;
}

struct ScanBss {
    uint8_t bssid[6];
    uint16_t chanspec;
    uint8_t control_channel;
    int16_t rssi;
    int8_t phy_noise;
    int16_t snr;
    uint8_t firmware_flags;
    uint16_t beacon_interval;
    uint16_t capability;
    ByteView ssid;
    ByteView information_elements;
};

constexpr bool valid_ies(ByteView ies) noexcept {
    while (ies.count) {
        if (ies.count < 2) return false;
        const unsigned next = 2u + ies.bytes[1];
        if (next > ies.count) return false;
        ies.bytes += next;
        ies.count -= next;
    }
    return true;
}

constexpr bool parse_bss_info(ByteView record, ScanBss &out) noexcept {
    constexpr unsigned bss_minimum = 128;
    if (!record.bytes || record.count < bss_minimum) return false;
    const auto *bss = record.bytes;
    const uint32_t bss_size = load_le32(bss + 4);
    if (load_le32(bss) != 109 || bss_size < bss_minimum || bss_size > record.count || bss[18] > 32 ||
        load_le32(bss + 52) > 16)
        return false;
    const uint32_t ie_offset = load_le16(bss + 116), ie_size = load_le32(bss + 120);
    if (ie_offset > bss_size || ie_size > bss_size - ie_offset || (ie_size && ie_offset < bss_minimum) ||
        !valid_ies({bss + ie_offset, ie_size}))
        return false;
    for (unsigned i = 0; i < 6; ++i)
        out.bssid[i] = bss[8 + i];
    out.chanspec = load_le16(bss + 72);
    out.control_channel = bss[88];
    out.rssi = static_cast<int16_t>(load_le16(bss + 78));
    out.phy_noise = static_cast<int8_t>(bss[80]);
    out.snr = static_cast<int16_t>(load_le16(bss + 124));
    out.firmware_flags = bss[96];
    out.beacon_interval = load_le16(bss + 14);
    out.capability = load_le16(bss + 16);
    out.ssid = {bss + 19, bss[18]};
    out.information_elements = {bss + ie_offset, ie_size};
    return true;
}

constexpr bool parse_scan_bss(ByteView payload, uint16_t sync_id, ScanBss &out) noexcept {
    constexpr unsigned escan_header = 12;
    if (!payload.bytes || payload.count < escan_header || load_le16(payload.bytes + 8) != sync_id ||
        load_le16(payload.bytes + 10) != 1)
        return false;
    const uint32_t length = load_le32(payload.bytes);
    const auto *bss = payload.bytes + escan_header;
    return length >= escan_header + 8 && length <= payload.count &&
           load_le32(bss + 4) == length - escan_header && parse_bss_info({bss, length - escan_header}, out);
}

} // namespace malum::wifi_native
