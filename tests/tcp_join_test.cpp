// SPDX-License-Identifier: MIT
/* malum-kext/tcp_join.hpp against random traffic: interleaved connections, and frames that must not be joined.
 * Each connection's frames must come out in order, with every byte, flag and option change kept. */
#include "tcp_join.hpp"

#include <deque>
#include <map>
#include <random>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using namespace malum;
using Bytes = std::vector<uint8_t>;

namespace {

void check(bool ok, const char *what) {
    if (ok) return;
    printf("FAIL %s\n", what);
    exit(1);
}
void put16(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 8), p[1] = static_cast<uint8_t>(v);
}
void put32(uint8_t *p, uint32_t v) {
    put16(p, v >> 16), put16(p + 2, v);
}
uint32_t get16(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) << 8 | p[1];
}
uint32_t get32(const uint8_t *p) {
    return get16(p) << 16 | get16(p + 2);
}
uint32_t ip_sum(const uint8_t *ip) {
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2)
        sum += get16(ip + i);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}

struct Frame {
    Bytes f;
    bool good;
};
struct Flow {
    bool v6;
    uint32_t port, sequence, ack, window, stamp;
};

Bytes make(const Flow &w, uint32_t payload, uint32_t flags, uint32_t tos, uint32_t ttl, uint32_t id) {
    const uint32_t l4 = w.v6 ? 54u : 34u, header = l4 + 32u;
    Bytes f(header + payload);
    memset(f.data(), 2, 12);
    put16(&f[12], w.v6 ? 0x86DDu : 0x0800u);
    if (w.v6) {
        put32(&f[14], 6u << 28 | tos << 20);
        put16(&f[18], 32u + payload);
        f[20] = 6, f[21] = static_cast<uint8_t>(ttl);
        for (uint32_t i = 22; i < 54u; ++i)
            f[i] = static_cast<uint8_t>(i);
    } else {
        f[14] = 0x45, f[15] = static_cast<uint8_t>(tos);
        put16(&f[16], 52u + payload);
        put16(&f[18], id);
        f[20] = 0x40, f[22] = static_cast<uint8_t>(ttl), f[23] = 6;
        put32(&f[26], 0x0A000001), put32(&f[30], 0x0A000002);
        put16(&f[24], ~ip_sum(&f[14]) & 0xFFFFu);
    }
    uint8_t *t = &f[l4];
    put16(t, w.port), put16(t + 2, 5201), put32(t + 4, w.sequence), put32(t + 8, w.ack);
    t[12] = 0x80, t[13] = static_cast<uint8_t>(flags);
    put16(t + 14, w.window);
    t[20] = t[21] = 1, t[22] = 8, t[23] = 10;
    put32(t + 24, w.stamp);
    for (uint32_t i = 0; i < payload; ++i)
        f[header + i] = static_cast<uint8_t>((w.sequence + i) * 167u >> 5 ^ w.port);
    return f;
}

/* What must be equal in all frames of a packet: all headers but lengths, ID, IP checksum, sequence, PSH, TCP checksum */
Bytes fixed(const Bytes &f) {
    const bool v6 = f[12] == 0x86;
    const uint32_t l4 = v6 ? 54u : 34u;
    Bytes h(f.begin(), f.begin() + l4 + 32u);
    if (v6)
        h[18] = h[19] = 0;
    else
        h[16] = h[17] = h[18] = h[19] = h[24] = h[25] = 0;
    memset(&h[l4 + 4u], 0, 4);
    h[l4 + 13u] &= 0xF7u;
    h[l4 + 16u] = h[l4 + 17u] = 0;
    return h;
}

} // namespace

int main() {
    std::mt19937 r(174);
    uint32_t calm = 1; /* half the rounds have few oddities, as real traffic does */
    const auto one_in = [&](uint32_t n) { return r() % (n * calm) == 0u; };
    static tcp_join::Batch batch; /* zeroed, as in the driver */
    std::vector<Flow> flows;
    for (uint32_t i = 0; i < 20u; ++i)
        flows.push_back({i % 2u != 0u, 4000u + i, static_cast<uint32_t>(0u - r() % 200000u), 1, 500, 7});
    uint64_t frames = 0, packets = 0;
    for (uint32_t round = 0; round < 12000u; ++round) {
        calm = round % 2u ? 30u : 1u;
        std::vector<Frame> in;
        const uint32_t n = 1u + r() % tcp_join::kFrames, active = round % 3u == 0u   ? 1u
                                                                  : round % 3u == 1u ? 4u
                                                                                     : 20u;
        const uint32_t mss = one_in(10) ? 8928u : 1428u;
        while (in.size() < n) {
            Flow &w = flows[r() % active];
            uint32_t payload = one_in(20) ? r() % mss : mss, flags = 0x10, tos = 0, ttl = 64;
            if (one_in(30)) w.ack += 1000;
            if (one_in(60)) ++w.window;
            if (one_in(60)) ++w.stamp;
            if (one_in(40)) flags |= 8u;
            if (one_in(60)) flags |= 1u << (r() % 8u);
            if (one_in(60)) tos = 3;
            if (one_in(60)) ttl = 63;
            if (one_in(60)) payload = 0;
            if (one_in(80)) w.sequence += 100; /* a lost frame */
            Bytes f = make(w, payload, flags, tos, ttl, r());
            w.sequence += payload;
            if (one_in(80)) f[20] = f[12] == 8 ? 0x20 : 17; /* a fragment; another protocol */
            if (one_in(80)) f.resize(f.size() + 4u, 0);     /* padding */
            in.push_back({f, !one_in(80)});
        }
        const bool join = !one_in(20);
        batch.clear();
        for (Frame &x : in) {
            check(!batch.full(), "full too soon");
            batch.add(x.f.data(), static_cast<uint32_t>(x.f.size()), x.good, x.good, join);
        }
        /* By connection, so that packets are compared with the frames they must hold. Port and version name it. */
        std::map<uint32_t, std::deque<const Frame *>> want;
        const auto key = [](const Bytes &f) { return f[12] == 8 ? get16(&f[34]) : get16(&f[54]); };
        for (const Frame &x : in)
            want[key(x.f)].push_back(&x);
        for (uint32_t i = 0; i < batch.count; ++i) {
            const tcp_join::Packet &p = batch.packets[i];
            Bytes out(p.bytes + 15u, 0xEE);
            batch.write(p, out.data(),
                        [](uint8_t *to, const uint8_t *from, uint32_t length) { memcpy(to, from, length); });
            check(Bytes(out.begin() + p.bytes, out.end()) == Bytes(15, 0xEE), "written past the end");
            out.resize(p.bytes);
            check(p.bytes <= (p.frames == 1u ? 9018u : tcp_join::kPacketMax), "too long");
            check(join || p.frames == 1u, "joined though it was told not to");
            auto &q = want[key(out)];
            check(q.size() >= p.frames, "too many frames");
            if (p.frames == 1u) {
                check(out == q.front()->f && p.ip_good == q.front()->good && p.l4_good == q.front()->good,
                      "changed or out of order");
            } else {
                const bool v6 = out[12] == 0x86;
                const uint32_t l4 = v6 ? 54u : 34u, header = l4 + 32u;
                const uint32_t first = get32(&out[l4 + 4u]);
                Bytes data;
                for (uint32_t k = 0; k < p.frames; ++k) {
                    const Bytes &f = q[k]->f;
                    check(q[k]->good && p.ip_good && p.l4_good, "bad frame joined");
                    check(fixed(f) == fixed(out), "headers differ");
                    check((f[l4 + 13u] & 0xF7u) == 0x10u && f.size() > header, "flags");
                    check(get32(&f[l4 + 4u]) == static_cast<uint32_t>(first + data.size()), "sequence");
                    check(!(f[l4 + 13u] & 8u) || k + 1u == p.frames, "PSH in the middle");
                    check(k == 0u || f.size() <= q[0]->f.size(), "longer than the first");
                    data.insert(data.end(), f.begin() + header, f.end());
                }
                check((out[l4 + 13u] & 8u) == (q[p.frames - 1u]->f[l4 + 13u] & 8u), "PSH lost");
                check(Bytes(out.begin() + header, out.end()) == data, "data");
                check((v6 ? 54u + get16(&out[18]) : 14u + get16(&out[16])) == p.bytes, "length");
                check(v6 || ip_sum(&out[14]) == 0xFFFFu, "IP checksum");
            }
            q.erase(q.begin(), q.begin() + p.frames);
        }
        for (const auto &w : want)
            check(w.second.empty(), "frame lost");
        if (join) frames += in.size(), packets += batch.count;
    }
    check(frames > 2u * packets, "hardly anything joined");
    /* The case it is for: one connection, full frames */
    Flow w{false, 1, 0, 1, 500, 7};
    std::vector<Bytes> run;
    batch.clear();
    for (uint32_t i = 0; i < tcp_join::kFrames; ++i, w.sequence += 1448u)
        run.push_back(make(w, 1448, 0x10, 0, 64, i));
    for (const Bytes &f : run)
        batch.add(f.data(), 1514u, true, true, true);
    check(batch.full() && batch.count == 6u && batch.packets[0].frames == 11u, "full frames");
    printf("PASS\n");
}
