#pragma once
/* TCP segmentation in the Ethernet driver: macOS hands over up to 64 KiB with one header, and each frame gets
 * its own copy of that header here. The GEM fills in the checksums, as it does for ordinary frames, so this
 * needs no segmentation support from the hardware. RFC 9293 (TCP), RFC 791, RFC 8200, RFC 3168 (CWR).
 * Pure code: tests/eth_gso_driver.cpp checks every frame it makes. */

#include <stdint.h>

namespace malum::eth_gso {

/* Ethernet, a VLAN tag, and IPv4 and TCP with all their options are 138 bytes. Whole cache lines. */
inline constexpr uint32_t kMaxHeader = 192u;
inline constexpr uint8_t kFin = 0x01u, kSyn = 0x02u, kRst = 0x04u, kPsh = 0x08u, kUrg = 0x20u, kCwr = 0x80u;

constexpr uint32_t get16(const uint8_t *p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 8) | p[1];
}
constexpr uint32_t get32(const uint8_t *p) noexcept {
    return (get16(p) << 16) | get16(p + 2);
}
constexpr void put16(uint8_t *p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
constexpr void put32(uint8_t *p, uint32_t v) noexcept {
    put16(p, v >> 16);
    put16(p + 2, v);
}
constexpr uint32_t fold(uint32_t sum) noexcept {
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}

struct Plan {
    uint32_t l3, l4, header; /* offsets of the IP and TCP headers, and where the payload starts */
    uint32_t mss, payload, segments;
    uint32_t pseudo; /* sum over addresses and protocol; the length is added for each frame */
    bool v6;
};

/* `frame` holds the first `have` bytes of a frame of `total` bytes. False if it cannot be segmented here. */
constexpr bool make_plan(const uint8_t *frame, uint32_t have, uint32_t total, bool v6, uint32_t mss,
                         uint32_t mtu, Plan &p) noexcept {
    p = {};
    p.v6 = v6;
    if (have < 18u) return false;
    p.l3 = 14u;
    uint32_t type = get16(frame + 12);
    if (type == 0x8100u) {
        p.l3 = 18u;
        type = get16(frame + 16);
    }
    if (type != (v6 ? 0x86DDu : 0x0800u) || have < p.l3 + 40u) return false;
    const uint8_t *ip = frame + p.l3;
    uint32_t first = 0u, last = 0u;
    if (v6) {
        if ((ip[0] >> 4) != 6u || ip[6] != 6u) return false;
        p.l4 = p.l3 + 40u;
        first = 8u;
        last = 40u;
    } else {
        const uint32_t size = (ip[0] & 0x0Fu) * 4u;
        if ((ip[0] >> 4) != 4u || size < 20u || ip[9] != 6u || (get16(ip + 6) & 0x3FFFu)) return false;
        p.l4 = p.l3 + size;
        first = 12u;
        last = 20u;
    }
    if (have < p.l4 + 20u) return false;
    const uint32_t tcp = (frame[p.l4 + 12] >> 4) * 4u;
    p.header = p.l4 + tcp;
    if (tcp < 20u || p.header > have || p.header > kMaxHeader || p.header >= total) return false;
    if (frame[p.l4 + 13] & (kSyn | kRst)) return false;
    const uint32_t room = p.header - p.l3 < mtu ? mtu - (p.header - p.l3) : 0u;
    p.mss = mss < room ? mss : room;
    if (!p.mss) return false;
    p.payload = total - p.header;
    p.segments = (p.payload + p.mss - 1u) / p.mss;
    p.pseudo = 6u;
    for (uint32_t i = first; i < last; i += 2u)
        p.pseudo += get16(ip + i);
    p.pseudo = fold(p.pseudo);
    return true;
}

/* Payload bytes in frame `index`. */
constexpr uint32_t segment_size(const Plan &p, uint32_t index) noexcept {
    const uint32_t at = index * p.mss;
    return p.payload - at < p.mss ? p.payload - at : p.mss;
}

/* Writes the header of frame `index` (p.header bytes) from the original one. */
constexpr void write_header(const Plan &p, const uint8_t *frame, uint32_t index, uint8_t *out) noexcept {
    for (uint32_t i = 0; i < p.header; ++i)
        out[i] = frame[i];
    const uint32_t at = index * p.mss, size = segment_size(p, index);
    const uint32_t tcp_length = p.header - p.l4 + size;
    uint8_t *ip = out + p.l3, *tcp = out + p.l4;
    if (p.v6) {
        put16(ip + 4, tcp_length);
    } else {
        put16(ip + 2, p.l4 - p.l3 + tcp_length);
        put16(ip + 4, get16(ip + 4) + index);
        put16(ip + 10, 0u); /* the GEM writes it */
    }
    put32(tcp + 4, get32(tcp + 4) + at);
    uint32_t flags = tcp[13];
    if (index) flags &= ~static_cast<uint32_t>(kCwr);
    if (index + 1u < p.segments) flags &= ~static_cast<uint32_t>(kFin | kPsh);
    if (flags & kUrg) {
        const uint32_t urgent = get16(tcp + 18);
        if (urgent <= at) flags &= ~static_cast<uint32_t>(kUrg);
        put16(tcp + 18, urgent > at ? urgent - at : 0u);
    }
    tcp[13] = static_cast<uint8_t>(flags);
    put16(tcp + 16, fold(p.pseudo + tcp_length)); /* what macOS leaves there in an ordinary frame */
}

} // namespace malum::eth_gso
