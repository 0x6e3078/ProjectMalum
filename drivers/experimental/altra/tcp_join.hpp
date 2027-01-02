// SPDX-License-Identifier: MIT
#pragma once
/* Joins received TCP frames that follow each other into larger packets, so that XNU's one input thread for each interface has fewer to
 * handle. No kernel calls, so that tests/tcp_join_test.cpp can run it. Nothing is copied before write(): until then the frames stay
 * in the driver's receive buffers. */

#include <stddef.h>
#include <stdint.h>

namespace malum::tcp_join {

inline constexpr uint32_t kFrames = 64u; /* in one batch */
inline constexpr uint32_t kPacketMax =
    16384u - 18u;                          /* one 16 KiB mbuf, less what the driver leaves free in it */
inline constexpr uint32_t kLookBack = 16u; /* packets searched for a frame's connection */

struct Packet {
    uint32_t bytes; /* with the Ethernet header */
    uint32_t frames;
    bool ip_good, l4_good; /* the card's word on the checksums; joined frames had them all right */
    /* add()'s own */
    bool v6, tcp;           /* tcp: the connection is known */
    bool open;              /* takes more frames */
    uint32_t first, last;   /* frames */
    uint32_t l4, header;    /* length of the headers before TCP's, and with it */
    uint32_t segment, next; /* bytes of data per frame, and the sequence number after them */
};

class Batch {
  public:
    Packet packets[kFrames]; /* in the order of their first frames */
    uint32_t count;

    void clear() { count = used_ = 0u; }
    bool full() const { return used_ == kFrames; }

    /* Not when full(). The frame must stay as it is until clear(). */
    void add(const uint8_t *f, uint32_t length, bool ip_good, bool l4_good, bool join) {
        Packet p{};
        p.bytes = length;
        p.frames = 1u;
        p.ip_good = ip_good;
        p.l4_good = l4_good;
        p.first = p.last = used_;
        const bool fits = join && parse(f, &p) && l4_good && (ip_good || p.v6);
        frames_[used_] = {f, p.segment, 0u};
        for (uint32_t i = count, tries = 0; fits && i > 0u && tries < kLookBack; ++tries) {
            Packet &q = packets[--i];
            if (!q.tcp) break; /* could be of the same connection, so nothing may pass it */
            const uint8_t *g = frames_[q.first].at;
            if (!same_connection(g, q, f, p)) continue;
            if (!q.open || !continues(g, q, f, p)) break;
            frames_[q.last].next = used_;
            q.last = used_++;
            q.bytes += p.segment;
            q.next += p.segment;
            ++q.frames;
            q.open = p.segment == q.segment && !pushed(f, p);
            return;
        }
        p.open = fits && !pushed(f, p);
        packets[count++] = p;
        ++used_;
    }

    /* Writes a packet, with copy(to, from, length) */
    template <typename Copy> void write(const Packet &p, uint8_t *to, Copy &&copy) const {
        const Frame *f = &frames_[p.first];
        if (p.frames == 1u) {
            copy(to, f->at, p.bytes);
            return;
        }
        uint32_t at = p.header + f->data;
        copy(to, f->at, at);
        for (uint32_t i = 1; i < p.frames; ++i) {
            f = &frames_[f->next];
            copy(to + at, f->at + p.header, f->data);
            at += f->data;
        }
        to[p.l4 + 13u] |= f->at[p.l4 + 13u] & kPush;
        const uint32_t total = p.bytes - (p.v6 ? 54u : 14u);
        uint8_t *length = to + (p.v6 ? 18u : 16u);
        length[0] = static_cast<uint8_t>(total >> 8);
        length[1] = static_cast<uint8_t>(total);
        if (p.v6) return;
        to[24] = to[25] = 0u;
        uint32_t sum = 0;
        for (uint32_t i = 14u; i < 34u; i += 2u)
            sum += be16(to + i);
        while (sum >> 16)
            sum = (sum & 0xFFFFu) + (sum >> 16);
        to[24] = static_cast<uint8_t>(~sum >> 8);
        to[25] = static_cast<uint8_t>(~sum);
        /* TCP's checksum stays the first frame's: XNU is told that it was checked */
    }

  private:
    struct Frame {
        const uint8_t *at;
        uint32_t data, next; /* next: of the same packet */
    } frames_[kFrames];
    uint32_t used_;

    static constexpr uint8_t kPush = 0x08u, kAck = 0x10u;

    static uint32_t be16(const uint8_t *p) { return static_cast<uint32_t>(p[0]) << 8 | p[1]; }
    static uint32_t be32(const uint8_t *p) { return be16(p) << 16 | be16(p + 2); }
    static bool same(const uint8_t *a, const uint8_t *b, uint32_t from, uint32_t to) {
        uint32_t differ = 0;
        for (uint32_t i = from; i < to; ++i)
            differ |= a[i] ^ b[i];
        return differ == 0u;
    }
    static bool pushed(const uint8_t *f, const Packet &p) { return (f[p.l4 + 13u] & kPush) != 0u; }

    /* Finds TCP's header. True if the frame may be joined: only data, with no flag but ACK and PSH, no IP options or
     * fragments, and no padding. */
    static bool parse(const uint8_t *f, Packet *p) {
        uint32_t end = 0;
        if (p->bytes >= 54u && f[12] == 0x08u && f[13] == 0x00u) {
            if (f[14] != 0x45u || f[23] != 6u || (f[20] & 0x3Fu) != 0u || f[21] != 0u) return false;
            p->l4 = 34u;
            end = 14u + be16(f + 16u);
        } else if (p->bytes >= 74u && f[12] == 0x86u && f[13] == 0xDDu) {
            if (f[14] >> 4 != 6u || f[20] != 6u) return false;
            p->v6 = true;
            p->l4 = 54u;
            end = 54u + be16(f + 18u);
        } else {
            return false;
        }
        p->tcp = true;
        p->header = p->l4 + (f[p->l4 + 12u] >> 4) * 4u;
        if (end != p->bytes || p->header < p->l4 + 20u || p->header >= end) return false;
        p->segment = end - p->header;
        p->next = be32(f + p->l4 + 4u) + p->segment;
        return (f[p->l4 + 12u] & 0xFu) == 0u && (f[p->l4 + 13u] & ~kPush) == kAck;
    }

    /* Addresses and ports */
    static bool same_connection(const uint8_t *g, const Packet &q, const uint8_t *f, const Packet &p) {
        return q.v6 == p.v6 && same(g, f, p.v6 ? 22u : 26u, p.l4 + 4u);
    }

    /* The next data, and headers that differ in nothing a joined packet would lose */
    static bool continues(const uint8_t *g, const Packet &q, const uint8_t *f, const Packet &p) {
        return p.header == q.header && p.segment <= q.segment && q.bytes + p.segment <= kPacketMax &&
               p.next - p.segment == q.next && same(g, f, 0u, 12u) &&
               (p.v6 ? same(g, f, 14u, 18u) && f[21] == g[21]
                     : same(g, f, 14u, 16u) && f[20] == g[20] && f[22] == g[22]) && /* class, DF, hop limit */
               same(g, f, p.l4 + 8u, p.l4 + 13u) &&
               same(g, f, p.l4 + 14u, p.l4 + 16u) && /* acknowledged, window */
               same(g, f, p.l4 + 18u, p.header);     /* options */
    }
};

} // namespace malum::tcp_join
