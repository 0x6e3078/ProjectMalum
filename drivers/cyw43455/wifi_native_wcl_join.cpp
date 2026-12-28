/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native_wcl_join.hpp"
#include "cyw43455_station.hpp"
#include "wifi_native_wcl_scan.hpp"

namespace malum::wifi_native::native {
namespace {

constexpr unsigned kCandidateCount = 0x214, kCandidateFirst = 0x218, kCandidateStride = 18;
constexpr unsigned kCandidateMax = 10;
constexpr unsigned kAssocIeLength = 0xd4, kAssocIeFirst = 0xd6;

} // namespace

bool WclJoinRequest::candidate_at(unsigned index, WclJoinCandidate &out) const noexcept {
    if (!candidates.bytes || index >= candidate_count || index >= candidates.count / kCandidateStride)
        return false;
    const auto *candidate = candidates.bytes + index * kCandidateStride;
    const auto *bssid = candidate + 4;
    if (!unicast_bssid(bssid)) return false;
    for (unsigned byte = 0; byte < sizeof(out.bssid); ++byte)
        out.bssid[byte] = bssid[byte];
    out.chanspec = load_le16(candidate + 16);
    return true;
}

uint32_t WclJoinRequest::candidate_rank(const ScanBss &bss) const noexcept {
    const unsigned primary = wcl_primary_channel(bss.chanspec);
    if (!primary) return UINT32_MAX;
    for (unsigned index = 0; index < candidate_count; ++index) {
        WclJoinCandidate candidate{};
        if (!candidate_at(index, candidate) || !same_bytes(candidate.bssid, bss.bssid, 6)) continue;
        const unsigned cand_ch = wcl_primary_channel(candidate.chanspec);
        if (!cand_ch || cand_ch == primary) return index;
        return index + 16u;
    }
    return UINT32_MAX;
}

JoinRequestResult read_wcl_join_request(ByteView wire, WclJoinRequest &out) noexcept {
    if (!wire.bytes || wire.count != kWclAssociateBytes) return JoinRequestResult::Invalid;
    const unsigned ssid_bytes = load_le32(wire.bytes + 0x1c);
    const unsigned candidates = load_le32(wire.bytes + kCandidateCount);
    const unsigned ie_bytes = load_le16(wire.bytes + kAssocIeLength);
    if (!ssid_bytes || ssid_bytes > 32 || candidates > kCandidateMax) return JoinRequestResult::Invalid;
    if (ie_bytes > kCandidateCount - kAssocIeFirst) return JoinRequestResult::Invalid;
    const ByteView ies{wire.bytes + kAssocIeFirst, ie_bytes};
    if (!valid_ies(ies)) return JoinRequestResult::Invalid;
    // 26B131 mapAppleUpperAuthToBcomWpaAuth: 0/1 = Open, 0x2/0x8/0x80/0x100 = WPA/WPA2-PSK, 0x1000 = WPA3-SAE.
    const auto auth = load_le32(wire.bytes + 0x14);
    PersonalAuthentication mode = PersonalAuthentication::Wpa2Psk;
    if (auth == 0 || auth == 1)
        mode = PersonalAuthentication::Open;
    else if (auth & 0x18au)
        mode = PersonalAuthentication::Wpa2Psk;
    else if (auth & 0x1000u)
        mode = PersonalAuthentication::Wpa3Sae;
    else
        return JoinRequestResult::UnsupportedAuthentication;

    const WclJoinRequest request{mode,
                                 {wire.bytes + 0x20, ssid_bytes},
                                 candidates,
                                 {wire.bytes + kCandidateFirst, candidates * kCandidateStride},
                                 ies};
    for (unsigned index = 0; index < candidates; ++index) {
        WclJoinCandidate candidate{};
        if (!request.candidate_at(index, candidate)) return JoinRequestResult::Invalid;
    }
    out = request;
    return JoinRequestResult::Valid;
}

void plan_join_channels(const WclJoinRequest &request, const FirmwareScanChannels &allowed,
                        JoinChannels &out) noexcept {
    out.asked_count = out.listened_count = out.everywhere_count = 0;
    for (unsigned index = 0; index < allowed.count && index < kFirmwareScanChannelMax; ++index) {
        const auto channel = allowed.entries[index];
        const bool ask = (channel.flags & kChannelActive) != 0;
        if (ask) out.everywhere[out.everywhere_count++] = channel.chanspec;
        for (unsigned item = 0; item < request.candidate_count; ++item) {
            WclJoinCandidate candidate{};
            if (!request.candidate_at(item, candidate)) continue;
            const auto band = (candidate.chanspec & 0xc000u) == 0xc000u ? kChannel5Ghz : kChannel2Ghz;
            if (primary_scan_chanspec(wcl_primary_channel(candidate.chanspec), band) != channel.chanspec)
                continue;
            // Each channel is visited once and a request has at most 10 candidates, so this fits.
            if (ask)
                out.asked[out.asked_count++] = channel.chanspec;
            else
                out.listened[out.listened_count++] = channel.chanspec;
            break;
        }
    }
}

} // namespace malum::wifi_native::native
