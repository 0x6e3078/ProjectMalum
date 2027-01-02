// SPDX-License-Identifier: MIT
/* The whole driver for the SFP28 ports, sfp_altra.cpp and bnxt.hpp, against a model of the BCM57414: its firmware, rings and offloads
 * as FreeBSD's sys/dev/bnxt/bnxt_en describes them. Stand-ins for the kernel functions it calls; real threads. The model is ours, so
 * this shows that the driver does what we read, not that the chip does.
 *
 * Usage: bnxt_model traffic | single | short | trouble | refuse COMMAND | silent COMMAND | missing | smmu | bridge | dies */
#include "bnxt.hpp"
#include "sfp_altra.hpp"
#include "sfp_list_altra.hpp"
#include "vma2_kpi.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace malum {
struct mbuf {
    std::vector<uint8_t> room;
    uint8_t *data, *header;
    size_t length, packet;
    mbuf *next, *next_packet;
    uint32_t tso, mss, sums;
};
struct ifnet {
    ifnet_init_params init;
    std::atomic<uint16_t> flags;
    std::atomic<bool> attached, link;
    std::atomic<uint64_t> baud, out_errors, out_packets;
    uint32_t mtu, offload, tso_mtu;
    uint8_t mac[6];
};
struct IOLock {
    std::mutex m;
};
struct IOBufferMemoryDescriptor {
    uint8_t *data;
    size_t size;
};
} // namespace malum
using namespace malum;

namespace {

constexpr uint64_t kEcam = 0x23fff0000000, kSmmu = 0x23ffe0000000, kDmaOffset = 0x80000000000;
constexpr uint64_t kCfg[2] = {3u << 20, 3u << 20 | 1u << 12}, kBridge = 3u << 15, kBridgeId = 0xE1031DEFu;
constexpr uint64_t kRegs[2] = {0x200000210000, 0x200000200000}, kBells[2] = {0x200000100000, 0x200000000000};
constexpr uint8_t kMac[2][6] = {{2, 0x11, 0x22, 0x33, 0x44, 0x50}, {2, 0x11, 0x22, 0x33, 0x44, 0x51}};

std::string g_mode;
int g_arg = -1;
std::atomic<bool> g_dead;     /* the firmware has stopped */
std::atomic<bool> g_hold;     /* the card sends nothing */
std::atomic<bool> g_bad_wire; /* one frame in 13 has a bad CRC */
std::atomic<bool> g_no_mbufs; /* one in 7 is refused */
std::atomic<bool> g_slow;     /* the stack takes longer than the wire */
std::atomic<uint32_t> g_refused, g_errors_in, g_dropped;
std::atomic<int> g_link_mbps{25000};
std::atomic<int> g_mbufs, g_taps_in, g_taps_out;
bool g_no_join;
std::atomic<uint64_t> g_joined; /* packets made of more than one frame */
std::mutex g_log_lock;
std::string g_log;

[[noreturn]] void finish(const char *what, long long n = 0) {
    std::lock_guard<std::mutex> l(g_log_lock);
    if (!strcmp(what, "PASS"))
        printf("PASS\n");
    else
        printf("%sFAIL %s %lld (%#llx)\n", g_log.c_str(), what, n, n);
    fflush(stdout);
    _exit(strcmp(what, "PASS") != 0);
}
void check(bool ok, const char *what, long long n = 0) {
    if (!ok) finish(what, n);
}
bool logged(const char *text) {
    std::lock_guard<std::mutex> l(g_log_lock);
    return g_log.find(text) != std::string::npos;
}
uint64_t micros() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000u + static_cast<uint64_t>(t.tv_nsec) / 1000u;
}
template <typename F> void wait_for(F &&ready, const char *what, uint32_t ms = 20000u) {
    for (const uint64_t end = micros() + ms * 1000ull; !ready(); usleep(500))
        if (micros() > end) finish(what);
}

/* ---- DMA memory: its physical addresses are not its virtual ones ---- */

std::mutex g_dma_lock;
std::vector<IOBufferMemoryDescriptor *> g_dma;
uint8_t *dma(uint64_t pa, size_t bytes) {
    auto *p = reinterpret_cast<uint8_t *>(pa - kDmaOffset);
    std::lock_guard<std::mutex> l(g_dma_lock);
    for (const auto *d : g_dma)
        if (p >= d->data && p + bytes <= d->data + d->size) return p;
    finish("DMA outside the driver's memory", static_cast<long long>(pa));
}

/* ---- Checksums ---- */

uint32_t add(const uint8_t *p, size_t n, uint32_t sum = 0) {
    for (size_t i = 0; i < n; ++i)
        sum += i % 2u ? p[i] : static_cast<uint32_t>(p[i]) << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum;
}
struct Headers {
    bool v6, tcp, ip;
    uint32_t l4, end; /* offsets */
};
Headers parse(const std::vector<uint8_t> &f) {
    Headers h{};
    if (f[12] == 8 && f[13] == 0) {
        h = {false, f[23] == 6, f[23] == 6 || f[23] == 17, 14u + (f[14] & 15u) * 4u,
             14u + f[16] * 256u + f[17]};
    } else if (f[12] == 0x86 && f[13] == 0xDD) {
        h = {true, f[20] == 6, f[20] == 6 || f[20] == 17, 54u, 54u + f[18] * 256u + f[19]};
    }
    return h;
}
uint32_t l4_sum(const std::vector<uint8_t> &f, const Headers &h) { /* 0xFFFF when right */
    const uint32_t n = h.end - h.l4;
    uint32_t sum = h.v6 ? add(&f[22], 32) : add(&f[26], 8);
    sum += n + (h.tcp ? 6u : 17u);
    return add(&f[h.l4], n, sum);
}
void set_sum(uint8_t *at, uint32_t sum) {
    sum = ~sum & 0xFFFFu;
    at[0] = static_cast<uint8_t>(sum >> 8);
    at[1] = static_cast<uint8_t>(sum);
}
void fill_sums(std::vector<uint8_t> &f, bool ip, bool l4) {
    const Headers h = parse(f);
    if (ip) {
        check(!h.v6 && h.l4 != 0, "IP checksum asked for on another protocol");
        f[24] = f[25] = 0;
        set_sum(&f[24], add(&f[14], h.l4 - 14u));
    }
    if (l4) {
        check(h.ip, "TCP/UDP checksum asked for on another protocol");
        uint8_t *at = &f[h.l4 + (h.tcp ? 16u : 6u)];
        at[0] = at[1] = 0;
        set_sum(at, l4_sum(f, h));
    }
}

/* ---- The card ---- */

struct Completions {
    uint64_t pa = 0;
    uint32_t slots = 0, put = 0, seen = 0, bell = 0;
    void write(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        check(put - seen < slots, "completion ring overrun");
        auto *w = reinterpret_cast<uint32_t *>(dma(pa + put % slots * 16u, 16u));
        w[0] = a, w[1] = b, w[3] = d;
        __atomic_store_n(&w[2], (c & ~1u) | (put / slots % 2u ? 0u : 1u), __ATOMIC_RELEASE);
        ++put;
    }
};

struct Card {
    uint32_t unit;
    alignas(16384) uint8_t regs[0x10000], bells[0x4000], cfg[0x4000];
    bool registered, vnic_set, filter, stat[2];
    uint8_t mac[6];
    uint32_t mask, commands;
    Completions done[2]; /* by doorbell - 1 */
    uint64_t rx = 0, tx = 0, stats = 0;
    uint32_t rx_slots, tx_slots, rx_seen, tx_seen, held, held_type;
    std::atomic<uint64_t> frames, segments, missed, bad;
    std::vector<uint32_t> seen_commands;

    uint32_t bell(uint32_t which, uint32_t key) const {
        /* A ring and its completion ring share a doorbell, so the last write may hide the other. kpi_ml_io_map gives the
         * driver this memory, and watch() below copies each write out by key. */
        return __atomic_load_n(&last[which][key], __ATOMIC_ACQUIRE);
    }
    uint32_t last[3][3];
};
Card g_card[2];
alignas(16384) uint32_t g_smmu_page[4096], g_bridge_page[4096];

uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | p[1] << 8);
}
uint32_t rd32(const uint8_t *p) {
    return rd16(p) | static_cast<uint32_t>(rd16(p + 2)) << 16;
}
uint64_t rd64(const uint8_t *p) {
    return rd32(p) | static_cast<uint64_t>(rd32(p + 4)) << 32;
}
void wr16(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v), p[1] = static_cast<uint8_t>(v >> 8);
}
void wr32(uint8_t *p, uint32_t v) {
    wr16(p, v), wr16(p + 2, v >> 16);
}

/* The firmware's IDs are not the numbers the driver chose. */
constexpr uint32_t kStatId = 40u, kDoneId = 100u, kRxId = 200u, kTxId = 210u, kGroupId = 300u, kVnicId = 55u,
                   kQueue = 5u;

uint16_t answer(Card &c, uint32_t type, const uint8_t *q, uint8_t *r, uint32_t *length) {
    *length = 16;
    switch (type) {
    case 0x00: /* VER_GET */
        *length = 176;
        r[8] = 1, r[9] = 10, r[10] = 2;
        r[12] = 218, r[13] = 0, r[14] = 219;
        wr32(r + 24, g_mode == "short" ? 0xCu : 0x4u);
        wr16(r + 112, 0x16D7);
        wr16(r + 118, 128);
        wr16(r + 122, 500);
        r[124] = c.commands < 3u; /* not ready at first */
        return 0;
    case 0x11: /* FUNC_RESET */
        c.registered = c.vnic_set = c.filter = c.stat[0] = c.stat[1] = false;
        c.done[0] = c.done[1] = {};
        c.rx = c.tx = 0;
        c.mask = 0;
        return 0;
    case 0x1D: /* FUNC_DRV_RGTR */
        c.registered = true;
        return (rd32(q + 20) & ~3u) != 0u;
    case 0x15: /* FUNC_QCAPS */
        *length = 144;
        if (rd16(q + 16) != 0xFFFF) return 2;
        memcpy(r + 16, kMac[c.unit], 6);
        return 0;
    case 0x30: /* QUEUE_QPORTCFG */
        *length = 168;
        r[8] = 8, r[15] = kQueue;
        return 0;
    case 0x17: /* FUNC_CFG */
        return rd16(q + 16) != 0xFFFF || rd32(q + 24) != 0x801B8u ? 2 : 0;
    case 0xB0: { /* STAT_CTX_ALLOC */
        const uint32_t n = c.stat[0] ? 1u : 0u;
        if (c.stat[n] || rd16(q + 30) != 160u || rd64(q + 16) % 16u) return 2;
        if (n == 0u) c.stats = rd64(q + 16);
        dma(rd64(q + 16), 160u);
        c.stat[n] = true;
        wr32(r + 8, kStatId + n);
        return 0;
    }
    case 0x50: { /* RING_ALLOC */
        const uint64_t pa = rd64(q + 24);
        const uint32_t slots = rd32(q + 40), bell = rd16(q + 44);
        if (slots < 16u || (slots & (slots - 1u)) || pa % 4096u || q[37] != 0u || bell == 0u || bell > 2u)
            return 2;
        dma(pa, slots * 16ull);
        if (q[20] == 0u) {
            if (q[76] != 2u) return 2;
            c.done[bell - 1u] = {pa, slots, 0, 0, bell};
            wr16(r + 8, kDoneId + bell);
        } else if (q[20] == 2u) {
            c.rx = pa, c.rx_slots = slots, c.rx_seen = 0;
            wr16(r + 8, kRxId);
        } else if (q[20] == 1u) {
            if (rd32(q + 16) != 8u || rd16(q + 46) != kDoneId + 2u || rd16(q + 48) != kQueue ||
                rd32(q + 64) != kStatId + 1u)
                return 2;
            c.tx = pa, c.tx_slots = slots, c.tx_seen = c.held = 0;
            wr16(r + 8, kTxId);
        } else {
            return 2;
        }
        return 0;
    }
    case 0x60: /* RING_GRP_ALLOC */
        if (rd16(q + 16) != kDoneId + 1u || rd16(q + 18) != kRxId || rd16(q + 20) != 0xFFFF ||
            rd16(q + 22) != kStatId)
            return 2;
        wr32(r + 8, kGroupId);
        return 0;
    case 0x40: /* VNIC_ALLOC */
        wr32(r + 8, kVnicId);
        return 0;
    case 0x42: /* VNIC_CFG */
        if (rd16(q + 24) != kVnicId || rd16(q + 26) != kGroupId || rd32(q + 20) != 0x11u ||
            rd16(q + 34) != 9022u)
            return 2;
        c.vnic_set = true;
        return 0;
    case 0x90: /* CFA_L2_FILTER_ALLOC */
        *length = 24;
        if (!c.vnic_set || rd32(q + 16) != 1u || rd32(q + 20) != 0x8003u || rd16(q + 78) != kVnicId) return 2;
        for (int i = 0; i < 6; ++i)
            if (q[32 + i] != 0xFF) return 2;
        memcpy(c.mac, q + 24, 6);
        c.filter = true;
        return 0;
    case 0x93: /* CFA_L2_SET_RX_MASK */
        if (rd32(q + 16) != kVnicId) return 2;
        c.mask = rd32(q + 20);
        return 0;
    case 0x27: /* PORT_PHY_QCFG */
        *length = 112;
        r[8] = g_link_mbps ? 2 : 0;
        wr16(r + 10, static_cast<uint32_t>(g_link_mbps / 100));
        r[27] = g_link_mbps ? 0 : 4;
        return 0;
    default:
        return 0xFFFF;
    }
}

void firmware(Card &c) {
    if (__atomic_load_n(reinterpret_cast<uint32_t *>(c.regs + 0x100), __ATOMIC_ACQUIRE) != 1u) return;
    uint8_t q[128], r[4096] = {};
    memcpy(q, c.regs, 128);
    __atomic_store_n(reinterpret_cast<uint32_t *>(c.regs + 0x100), 0u, __ATOMIC_RELEASE);
    if (g_dead) return;
    const bool is_short = rd16(q + 2) == 0x4321u;
    if (is_short) {
        const uint32_t bytes = rd16(q + 6);
        const uint32_t type = rd16(q);
        check(bytes == 128u, "short command's size", bytes);
        memcpy(q, dma(rd64(q + 8), bytes), bytes);
        check(rd16(q) == type, "short command's type", type);
    }
    const uint32_t type = rd16(q);
    check(type == 0u || is_short == (g_mode == "short"), "command form", type);
    check(rd16(q + 2) == 0xFFFFu && rd16(q + 6) == 0xFFFFu, "command header", type);
    ++c.commands;
    c.seen_commands.push_back(type);
    if (g_mode == "silent" && static_cast<int>(type) == g_arg) return;
    uint32_t length = 16;
    uint16_t error = answer(c, type, q, r, &length);
    if (g_mode == "refuse" && static_cast<int>(type) == g_arg)
        error = 4;
    else
        check(error == 0u, "the firmware refuses command", type);
    wr16(r, error);
    memcpy(r + 2, q, 2);
    memcpy(r + 4, q + 4, 2);
    wr16(r + 6, length);
    uint8_t *to = dma(rd64(q + 8), 4096u);
    memcpy(to, r, length - 1u);
    __atomic_store_n(to + length - 1u, 1u, __ATOMIC_RELEASE);
}

/* A frame from the wire */
void deliver(Card &c, const std::vector<uint8_t> &f) {
    const bool ours = !memcmp(&f[0], c.mac, 6), group = f[0] & 1u, all = f[0] == 0xFF;
    if (!((ours && c.filter && c.mask) || (all ? c.mask & 8u : group && c.mask & 4u) || c.mask & 16u)) return;
    if ((c.bell(1, 1) & 0xFFFFFFu) == c.rx_seen % c.rx_slots) { /* no buffer */
        ++c.missed;
        __atomic_store_n(reinterpret_cast<uint64_t *>(dma(c.stats + 24u, 8u)), c.missed.load(),
                         __ATOMIC_RELEASE);
        return;
    }
    const uint8_t *d = dma(c.rx + c.rx_seen % c.rx_slots * 16u, 16u);
    ++c.rx_seen;
    check(rd16(d) == 4u, "receive entry's type", rd16(d));
    const bool fits = f.size() <= rd16(d + 2);
    if (fits) memcpy(dma(rd64(d + 8), rd16(d + 2)), f.data(), f.size());
    const Headers h = parse(f);
    uint32_t checked = 0, errors = fits ? 0u : 2u;
    if (h.l4 && !h.v6) checked |= 1u, errors |= add(&f[14], h.l4 - 14u) == 0xFFFFu ? 0u : 0x10u;
    if (h.ip) checked |= 2u, errors |= l4_sum(f, h) == 0xFFFFu ? 0u : 0x20u;
    if (c.rx_seen % 97u == 0u) c.done[0].write(0x20u, 0, 0, 0); /* some other completion now and then */
    if (g_bad_wire && c.rx_seen % 13u == 0u) errors |= 0x100u, ++c.bad;
    c.done[0].write(0x11u | static_cast<uint32_t>(f.size()) << 16, rd32(d + 4), 0, 0);
    c.done[0].write(checked, 0, errors, 0);
}

/* The other end of the wire: returns each frame to its sender */
void echo(Card &c, std::vector<uint8_t> f) {
    ++c.segments;
    for (int i = 0; i < 6; ++i)
        std::swap(f[i], f[6 + i]);
    deliver(c, f);
}

void transmit(Card &c) {
    if (!c.tx) return;
    const uint32_t put = c.bell(2, 0) & 0xFFFFFFu;
    check(put < c.tx_slots, "transmit doorbell", put);
    while (c.tx_seen % c.tx_slots != put) {
        const auto entry = [&](uint32_t i) { return dma(c.tx + (c.tx_seen + i) % c.tx_slots * 16u, 16u); };
        const uint8_t *d = entry(0), *e = entry(1);
        const uint32_t flags = rd16(d), count = flags >> 8 & 31u, hint = flags >> 13 & 3u,
                       opaque = rd32(d + 4);
        check((flags & 0x3Fu) == 0x10u && count >= 2u && !(flags & 0x80u), "first transmit entry", flags);
        std::vector<uint8_t> f;
        for (uint32_t i = 0; i < count; i += i ? 1u : 2u) {
            const uint8_t *p = entry(i);
            check(i == 0u || (rd16(p) & 0x3Fu) == 0u, "further transmit entry", rd16(p));
            check(((rd16(p) & 0x40u) != 0u) == (i + (i ? 1u : 2u) == count), "end of frame", rd16(p));
            const uint8_t *from = dma(rd64(p + 8), rd16(p + 2));
            f.insert(f.end(), from, from + rd16(p + 2));
        }
        check(hint == (f.size() < 512    ? 0u
                       : f.size() < 1024 ? 1u
                       : f.size() < 2048 ? 2u
                                         : 3u),
              "length hint", hint);
        check(f.size() >= 60u, "short frame", static_cast<long long>(f.size()));
        c.tx_seen += count;
        ++c.frames;
        const uint32_t how = rd16(e), header = rd16(e + 2) * 2u, mss = rd32(e + 4);
        if (how & 0x20u) {
            const Headers h = parse(f);
            check(f.size() > header + mss, "large send of one segment: the card leaves out its checksums",
                  mss);
            check(h.tcp && header == h.l4 + (f[h.l4 + 12] >> 4) * 4u && how == 0x20u, "large send", header);
            uint32_t pseudo = add(&f[h.v6 ? 22 : 26], h.v6 ? 32 : 8, 6u);
            check((f[h.l4 + 16] << 8 | f[h.l4 + 17]) == static_cast<int>(pseudo), "large send's checksum",
                  pseudo);
            const uint32_t sequence = add(&f[h.l4 + 4], 2) << 16 | add(&f[h.l4 + 6], 2);
            for (size_t at = header; at < f.size(); at += mss) {
                std::vector<uint8_t> s(f.begin(), f.begin() + header);
                s.insert(s.end(), f.begin() + static_cast<long>(at),
                         f.begin() + static_cast<long>(std::min(f.size(), at + mss)));
                const uint32_t n = sequence + static_cast<uint32_t>(at - header);
                const uint32_t total = static_cast<uint32_t>(s.size()) - (h.v6 ? 54u : 14u);
                uint8_t *len = &s[h.v6 ? 18 : 16];
                len[0] = static_cast<uint8_t>(total >> 8), len[1] = static_cast<uint8_t>(total);
                for (int i = 0; i < 4; ++i)
                    s[h.l4 + 4u + i] = static_cast<uint8_t>(n >> (24 - 8 * i));
                fill_sums(s, !h.v6, true);
                echo(c, s);
            }
        } else {
            const Headers h = parse(f);
            const uint32_t given = h.tcp ? static_cast<uint32_t>(f[h.l4 + 16] << 8 | f[h.l4 + 17]) : 0u;
            if (given != 0u)
                check(given == add(&f[h.v6 ? 22 : 26], h.v6 ? 32 : 8, 6u + h.end - h.l4),
                      "checksum to go on from", given);
            fill_sums(f, how & 2u, how & 1u);
            echo(c, f);
        }
        c.done[1].write(0u, opaque, 0, 0);
    }
}

/* Splits doorbell writes by key: the driver writes 32 bits, each time to the same few addresses. */
void ring_bell(Card &c, uint32_t at, uint32_t value) {
    const uint32_t which = at / 0x80u, key = value >> 28;
    check(at % 0x80u == 0u && (which == 1u || which == 2u) && key <= 2u, "doorbell", value);
    check(key == 2u || (which == 1u) == (key == 1u), "doorbell's key", value);
    if (key == 2u) check(value & 1u << 27, "interrupt armed", value);
    __atomic_store_n(&c.last[which][key], value, __ATOMIC_RELEASE);
}

void *card_thread(void *arg) {
    Card &c = *static_cast<Card *>(arg);
    for (;;) {
        firmware(c);
        for (uint32_t i = 0; i < 2u; ++i) { /* completions the driver has handled */
            Completions &d = c.done[i];
            const uint32_t v = c.bell(i + 1u, 2);
            if (d.pa && v & 1u << 26) d.seen += ((v & 0xFFFFFFu) + 1u - d.seen) % d.slots;
        }
        if (!g_dead && !g_hold) transmit(c);
        usleep(20);
    }
}

/* ---- The stack ---- */

ifnet *g_if[2];
struct Expected {
    std::mutex lock;
    std::vector<uint8_t> stream;          /* TCP payload to come back, in order */
    std::deque<uint32_t> segments;        /* TCP payload of each frame on the wire */
    size_t got = 0, frames = 0, good = 0; /* good: with the checksums found right */
} g_expect[2];

mbuf *new_mbuf(size_t bytes) {
    auto *m = new mbuf{};
    m->room.assign(bytes, 0xEE);
    m->data = m->room.data();
    ++g_mbufs;
    return m;
}

/* A frame as the stack makes it: no checksums. kind: 0 TCP/IPv4, 1 TCP/IPv6, 2 UDP/IPv4, 3 ARP */
std::vector<uint8_t> make(uint32_t unit, uint32_t kind, uint32_t payload, uint32_t sequence) {
    const bool v6 = kind == 1u;
    std::vector<uint8_t> f(14);
    const uint8_t peer[6] = {2, 0, 0, 0, 0, 9};
    memcpy(&f[0], peer, 6);
    memcpy(&f[6], kMac[unit], 6);
    if (kind == 3u) {
        f[12] = 8, f[13] = 6;
        f.resize(42, static_cast<uint8_t>(sequence));
        return f;
    }
    const uint32_t l4 = kind == 2u ? 8u : 32u; /* TCP with 12 bytes of options */
    f[12] = v6 ? 0x86 : 8, f[13] = v6 ? 0xDD : 0;
    f.resize(14u + (v6 ? 40u : 20u) + l4 + payload);
    uint8_t *ip = &f[14];
    const uint32_t total = static_cast<uint32_t>(f.size()) - 14u - (v6 ? 40u : 0u);
    if (v6) {
        ip[0] = 0x60, ip[4] = static_cast<uint8_t>(total >> 8), ip[5] = static_cast<uint8_t>(total),
        ip[6] = 6, ip[7] = 64;
        for (uint32_t i = 8; i < 40u; ++i)
            ip[i] = static_cast<uint8_t>(i * 7u);
    } else {
        ip[0] = 0x45, ip[2] = static_cast<uint8_t>(total >> 8), ip[3] = static_cast<uint8_t>(total),
        ip[8] = 64;
        ip[9] = kind == 2u ? 17 : 6;
        const uint8_t a[8] = {10, 9, 8, 7, 10, 9, 8, 200};
        memcpy(ip + 12, a, 8);
    }
    uint8_t *t = ip + (v6 ? 40 : 20);
    if (kind == 2u) {
        t[4] = static_cast<uint8_t>((8u + payload) >> 8), t[5] = static_cast<uint8_t>(8u + payload);
        t[0] = 1, t[2] = 2;
    } else {
        for (int i = 0; i < 4; ++i)
            t[4 + i] = static_cast<uint8_t>(sequence >> (24 - 8 * i));
        t[12] = 0x80, t[13] = 0x10;
    }
    for (uint32_t i = 0; i < payload; ++i)
        t[l4 + i] = static_cast<uint8_t>((sequence + i) * 131u >> 3);
    return f;
}

errno_t send(uint32_t unit, const std::vector<uint8_t> &f, uint32_t tso = 0, uint32_t mss = 0) {
    mbuf *h = new_mbuf(64),
         *b = new_mbuf(f.size()); /* the Ethernet header in one mbuf, the rest in a second */
    memcpy(h->data, f.data(), 14);
    memcpy(b->data, f.data() + 14, f.size() - 14);
    h->length = 14, b->length = f.size() - 14, h->packet = f.size(), h->next = b;
    h->tso = tso, h->mss = mss;
    return g_if[unit]->init.output(g_if[unit], h);
}

void flags(uint32_t unit, uint16_t f) {
    ifnet *i = g_if[unit];
    i->flags = static_cast<uint16_t>((i->flags & 0x40u) | f);
    check(i->init.ioctl(i, 0x80206910ul, nullptr) == 0, "SIOCSIFFLAGS");
    check(((i->flags & 0x40u) != 0u) == ((f & 1u) != 0u), "IFF_RUNNING", f);
}

size_t frames_in(uint32_t unit) {
    std::lock_guard<std::mutex> l(g_expect[unit].lock);
    return g_expect[unit].frames;
}

/* Lost frames, each kind counted, and the port works after each */
void trouble() {
    Card &c = g_card[0];
    const auto f = make(0, 2, 1000, 0);
    const auto burst = [&](uint32_t n) {
        const uint64_t start = c.segments;
        /* A busy computer may not run the card's thread for longer than the driver waits. */
        for (uint32_t i = 0; i < n; ++i)
            while (send(0, f) != 0)
                usleep(100);
        wait_for([&] { return c.segments == start + n; }, "burst not sent");
    };
    size_t before = frames_in(0);
    g_bad_wire = g_no_mbufs = true;
    for (uint32_t i = 0; i < 20u; ++i) {
        burst(100);
        wait_for([&] { return frames_in(0) == before + c.segments - c.bad - g_refused; }, "frames lost");
    }
    g_bad_wire = g_no_mbufs = false;
    check(c.bad > 100u && g_refused > 100u, "nothing went wrong");
    burst(1);
    wait_for([&] { return frames_in(0) == before + c.segments - c.bad - g_refused; }, "last frame lost");
    check(g_errors_in == c.bad && g_dropped == g_refused, "loss counters", g_errors_in);
    check(logged("no mbuf"), "no message about mbufs");

    g_slow = true; /* more than the receive ring holds */
    burst(6000);
    g_slow = false;
    check(c.missed > 0u, "nothing missed");
    wait_for([&] { return frames_in(0) == before + c.segments - c.bad - g_refused - c.missed; },
             "frames lost after an overrun");
    wait_for([] { return logged("polled too late"); }, "no message about missed frames");

    g_hold = true; /* more than the transmit ring holds */
    uint32_t sent = 0;
    while (send(0, f) == 0)
        check(++sent < 2048u, "transmit ring never full");
    check(sent > 600u && logged("transmit ring full"), "ring full too soon", sent);
    wait_for([] { return logged("transmit stuck"); }, "no message about the stuck ring");
    const uint64_t start = c.segments;
    g_hold = false;
    wait_for([&] { return c.segments == start + sent; }, "frames lost in a full ring");
    burst(100);
    wait_for([&] { return frames_in(0) == before + c.segments - c.bad - g_refused - c.missed; },
             "frames lost after a full ring");
    check(g_mbufs == 0, "mbufs leaked", g_mbufs);
    finish("PASS");
}

void *traffic(void *arg) {
    const auto unit = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    Expected &x = g_expect[unit];
    Card &c = g_card[unit];
    uint32_t sequence = 0xFFFF0000u; /* wraps */
    size_t frames = 0, full = 0;
    for (uint32_t i = 0; i < 6000u; ++i) {
        const uint32_t kind = i % 50u == 0u ? 3u : i % 7u == 0u ? 2u : i % 2u;
        const bool large = i % 11u == 3u && kind < 2u;
        const uint32_t mss = (i % 3u ? 1448u : 8948u) - (kind == 1u ? 20u : 0u);
        const uint32_t most = kind == 1u ? 65535u - 72u : 65535u - 52u;
        const bool single = i % 13u == 5u && kind < 2u && !large; /* a large send that fits in one segment */
        const uint32_t payload = kind == 3u ? 0u
                                 : single   ? 1u + i * 37u % mss
                                 : large    ? mss + 1u + (i * 7919u) % (most - mss)
                                            : i * 37u % 8900u;
        const auto f = make(unit, kind, payload, sequence);
        {
            std::lock_guard<std::mutex> l(x.lock);
            if (kind < 2u) {
                x.stream.insert(x.stream.end(), f.end() - payload, f.end());
                for (uint32_t left = payload; large && left > mss; left -= mss)
                    x.segments.push_back(mss);
                x.segments.push_back(large ? (payload - 1u) % mss + 1u : payload);
            }
        }
        if (kind < 2u) sequence += payload;
        frames += large ? (payload + mss - 1u) / mss : 1u;
        for (;; ++full) { /* a busy machine may not run the card's thread for longer than the driver waits */
            const errno_t e = send(unit, f,
                                   !large && !single ? 0u
                                   : kind            ? 0x200000u
                                                     : 0x100000u,
                                   large || single ? mss : 0u);
            if (e == 0) break;
            check(e == 55, "output", e);
        }
        /* no more in flight than there are buffers: a lost frame is a failure here */
        wait_for(
            [&] {
                std::lock_guard<std::mutex> l(x.lock);
                return frames - x.frames < 1500u;
            },
            "no progress");
    }
    wait_for(
        [&] {
            std::lock_guard<std::mutex> l(x.lock);
            return x.frames == frames;
        },
        "frames missing");
    check(x.got == x.stream.size(), "bytes missing", static_cast<long long>(x.stream.size() - x.got));
    check(x.good == frames - 6000u / 50u, "checksums not found right", static_cast<long long>(x.good));
    check(c.missed == 0u, "frames missed by the card");
    check(g_if[unit]->out_packets == frames && g_if[unit]->out_errors == full, "output counters");
    return nullptr;
}

} // namespace

/* ---- Kernel stand-ins ---- */

extern "C" {

void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count) {
    std::string s;
    size_t n = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            s += *p;
            continue;
        }
        std::string spec = "%";
        while (*++p && !strchr("xuds", *p))
            if (*p != 'l') spec += *p;
        check(n < count, "too few log arguments");
        char b[256];
        if (*p == 's')
            snprintf(b, sizeof(b), "%s", reinterpret_cast<const char *>(args[n++]));
        else
            snprintf(b, sizeof(b), (spec + "ll" + *p).c_str(), static_cast<long long>(args[n++]));
        s += b;
    }
    check(n == count, "too many log arguments");
    std::lock_guard<std::mutex> l(g_log_lock);
    g_log += s;
}

uintptr_t kpi_ml_io_map(uint64_t pa, uint64_t) {
    const auto at = [](void *p) { return reinterpret_cast<uintptr_t>(p); };
    if (pa == kSmmu) return at(g_smmu_page);
    if (pa == kEcam + kBridge) return at(g_bridge_page);
    if (pa == kEcam + (kCfg[0] & ~0x3FFFull))
        return at(g_card[0].cfg); /* both functions, 4 KiB each, in one page */
    for (Card &c : g_card) {
        if (pa == kRegs[c.unit]) return at(c.regs);
        if (pa == kBells[c.unit]) return at(c.bells);
    }
    finish("maps", static_cast<long long>(pa));
}
bool kpi_PE_get_default(const char *name, void *to, unsigned int size) {
    const uint64_t place[] = {kEcam,    kSmmu,     kBridge, kBridgeId, 2u,       kCfg[0],
                              kRegs[0], kBells[0], kCfg[1], kRegs[1],  kBells[1]};
    check(!strcmp(name, "malum-altra-sfp") && size == sizeof(place), "device tree", size);
    if (g_mode == "missing") return false;
    memcpy(to, place, size);
    return true;
}
void kpi_OSObject_release(const OSObject *) {}
int kpi_copyout(const void *from, uint64_t to, size_t size) {
    memcpy(reinterpret_cast<void *>(to), from, size);
    return 0;
}
int kpi_PE_parse_boot_argn(const char *name, void *value, int) {
    if (!g_no_join || !strcmp(name, "malum_sfp")) return 0;
    *static_cast<uint32_t *>(value) = 0u;
    return 1;
}
void kpi_bzero(void *to, size_t size) {
    memset(to, 0, size);
}
void *kpi_IOMallocData(size_t size) {
    return memset(aligned_alloc(16, (size + 15u) & ~15ull), 0xA5, size);
}
IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(uint32_t, size_t size, size_t align) {
    auto *d = new IOBufferMemoryDescriptor{static_cast<uint8_t *>(aligned_alloc(align, size)), size};
    std::lock_guard<std::mutex> l(g_dma_lock);
    g_dma.push_back(d);
    return d;
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    return 0;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    return 0;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *d, IOByteCount,
                                                          IOByteCount *length, IOOptionBits) {
    *length = reinterpret_cast<IOBufferMemoryDescriptor *>(d)->size;
    return reinterpret_cast<uint64_t>(reinterpret_cast<IOBufferMemoryDescriptor *>(d)->data) + kDmaOffset;
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *d) {
    return d->data;
}
IOLock *kpi_IOLockAlloc(void) {
    return new IOLock;
}
void kpi_IOLockLock(IOLock *l) {
    l->m.lock();
}
void kpi_IOLockUnlock(IOLock *l) {
    l->m.unlock();
}
void kpi_IOSleep(unsigned int ms) {
    usleep(ms * 1000u);
}
void *kpi_IOCreateThread(IOThreadFunc fn, void *arg) {
    struct Start {
        IOThreadFunc fn;
        void *arg;
    };
    pthread_t t;
    pthread_create(
        &t, nullptr,
        [](void *p) -> void * {
            const Start s = *static_cast<Start *>(p);
            s.fn(s.arg);
            return nullptr;
        },
        new Start{fn, arg});
    return nullptr;
}
void *kpi_current_thread(void) {
    return nullptr;
}
int kpi_thread_policy_set(void *, uint32_t, const uint32_t *, uint32_t) {
    return 0;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = micros() * 1000u;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}

errno_t kpi_ifnet_allocate(const ifnet_init_params *init, ifnet_t *out) {
    check(init->unit < 2u && !g_if[init->unit] && !strcmp(init->name, "bnxt"), "interface name", init->unit);
    *out = g_if[init->unit] = new ifnet{};
    (*out)->init = *init;
    return 0;
}
errno_t kpi_ifnet_attach(ifnet_t i, const sockaddr_dl *a) {
    memcpy(i->mac, a->sdl_data, 6);
    check(!memcmp(i->mac, kMac[i->init.unit], 6) && a->sdl_alen == 6u, "MAC address");
    check(i->offload == 0x600067u && i->mtu == 1500u, "offloads", i->offload);
    i->attached = true;
    return 0;
}
errno_t kpi_ifnet_event(ifnet_t i, void *event) {
    const auto *e = static_cast<const uint32_t *>(event);
    check(e[0] == 48u && e[1] == 1u && e[2] == 1u && e[3] == 2u && e[7] == i->init.unit, "event", e[0]);
    i->link = e[5] == 13u;
    return 0;
}
void *kpi_ifnet_softc(ifnet_t i) {
    return i->init.softc;
}
uint16_t kpi_ifnet_flags(ifnet_t i) {
    return i->flags;
}
errno_t kpi_ifnet_set_flags(ifnet_t i, uint16_t f, uint16_t mask) {
    i->flags = static_cast<uint16_t>((i->flags & ~mask) | (f & mask));
    return 0;
}
errno_t kpi_ifnet_set_mtu(ifnet_t i, uint32_t mtu) {
    i->mtu = mtu;
    return 0;
}
errno_t kpi_ifnet_set_tso_mtu(ifnet_t, uint32_t, uint32_t) {
    return 0;
}
errno_t kpi_ifnet_set_offload(ifnet_t i, ifnet_offload_t o) {
    i->offload = o;
    return 0;
}
errno_t kpi_ifnet_set_addrlen(ifnet_t, uint8_t) {
    return 0;
}
errno_t kpi_ifnet_set_hdrlen(ifnet_t, uint8_t) {
    return 0;
}
errno_t kpi_ifnet_set_baudrate(ifnet_t i, uint64_t b) {
    i->baud = b;
    return 0;
}
errno_t kpi_ifnet_stat_increment_out(ifnet_t i, uint64_t packets, uint64_t, uint64_t errors) {
    i->out_packets += packets;
    i->out_errors += errors;
    return 0;
}
void kpi_bpfattach(ifnet_t, uint32_t, uint32_t) {}
void kpi_bpf_tap_in(ifnet_t, uint32_t, mbuf_t, void *, size_t) {
    ++g_taps_in;
}
void kpi_bpf_tap_out(ifnet_t, uint32_t, mbuf_t, void *, size_t) {
    ++g_taps_out;
}
errno_t kpi_ether_demux(ifnet_t, mbuf_t, char *, protocol_family_t *) {
    return 0;
}
errno_t kpi_ether_frameout(ifnet_t, mbuf_t *, const sockaddr *, const char *, const char *, uint32_t *,
                           uint32_t *) {
    return 0;
}
errno_t kpi_ether_add_proto(ifnet_t, protocol_family_t, const void *, uint32_t) {
    return 0;
}
errno_t kpi_ether_del_proto(ifnet_t, protocol_family_t) {
    return 0;
}
errno_t kpi_ether_check_multi(ifnet_t, const sockaddr *) {
    return 0;
}
errno_t kpi_ether_ioctl(ifnet_t, uint32_t, void *) {
    return 102;
}

errno_t kpi_mbuf_allocpacket(mbuf_how_t how, size_t size, unsigned int *chunks, mbuf_t *out) {
    check(how == 1u && *chunks == 1u, "mbuf_allocpacket");
    static std::atomic<uint32_t> n;
    if (g_slow) usleep(100);
    if (g_no_mbufs && ++n % 7u == 0u) {
        ++g_refused;
        *out = nullptr;
        return 55;
    }
    *out = new_mbuf(size);
    return 0;
}
void kpi_mbuf_freem(mbuf_t m) {
    for (mbuf *next; m; m = next) {
        next = m->next;
        delete m;
        --g_mbufs;
    }
}
void *kpi_mbuf_data(mbuf_t m) {
    return m->data;
}
errno_t kpi_mbuf_setdata(mbuf_t m, void *data, size_t length) {
    auto *p = static_cast<uint8_t *>(data);
    check(p >= m->room.data() && p + length <= m->room.data() + m->room.size(), "mbuf_setdata");
    m->data = p;
    m->length = length;
    return 0;
}
size_t kpi_mbuf_pkthdr_len(const mbuf_t m) {
    return m->packet;
}
void kpi_mbuf_pkthdr_setlen(mbuf_t m, size_t length) {
    m->packet = length;
}
errno_t kpi_mbuf_pkthdr_setrcvif(mbuf_t, ifnet_t) {
    return 0;
}
void kpi_mbuf_pkthdr_setheader(mbuf_t m, void *header) {
    m->header = static_cast<uint8_t *>(header);
}
errno_t kpi_mbuf_setnextpkt(mbuf_t m, mbuf_t next) {
    m->next_packet = next;
    return 0;
}
errno_t kpi_mbuf_set_csum_performed(mbuf_t m, mbuf_csum_performed_flags_t f, uint32_t value) {
    check(!(f & 0x400u) || value == 0xFFFFu, "checksum value", value);
    m->sums = f;
    return 0;
}
errno_t kpi_mbuf_get_tso_requested(mbuf_t m, uint32_t *request, uint32_t *value) {
    *request = m->tso;
    *value = m->mss;
    return 0;
}
errno_t kpi_mbuf_copydata(const mbuf_t m, size_t, size_t length, void *out) {
    auto *to = static_cast<uint8_t *>(out);
    for (const mbuf *b = m; b; b = b->next) {
        memcpy(to, b->data, b->length);
        to += b->length;
    }
    check(static_cast<size_t>(to - static_cast<uint8_t *>(out)) == length, "mbuf_copydata");
    return 0;
}
errno_t kpi_ifnet_input_extended(ifnet_t i, mbuf_t first, mbuf_t last,
                                 const ifnet_stat_increment_param *stats) {
    uint32_t n = 0;
    Expected &x = g_expect[i->init.unit];
    std::lock_guard<std::mutex> l(x.lock);
    for (mbuf *m = first, *next; m; m = next, ++n) {
        next = m->next_packet;
        check(next || m == last, "packet list");
        check(m->data == m->header + 14 && m->length == m->packet, "header");
        const std::vector<uint8_t> f(m->header, m->header + 14 + m->length);
        const Headers h = parse(f);
        if (h.ip) {
            check(m->sums == (h.v6 ? 0xC00u : 0xF00u), "checksum result", m->sums);
            check(h.v6 || add(&f[14], h.l4 - 14u) == 0xFFFFu, "wrong IP checksum");
        }
        size_t joined = 1;
        if (h.tcp) {
            const size_t at = h.l4 + 32u, bytes = h.end - at;
            check(h.end == f.size() && f.size() <= 16366u, "joined packet's length",
                  static_cast<long long>(f.size()));
            size_t left = bytes; /* only whole frames */
            for (joined = 0; joined == 0 || left != 0u; ++joined) {
                check(!x.segments.empty() && x.segments.front() <= left, "joined part of a frame",
                      static_cast<long long>(left));
                left -= x.segments.front();
                x.segments.pop_front();
            }
            if (joined > 1u) ++g_joined;
            check(x.got + bytes <= x.stream.size() && !memcmp(&f[at], &x.stream[x.got], bytes), "data",
                  static_cast<long long>(x.got));
            x.got += bytes;
        }
        if (h.ip) {
            check(joined > 1u || l4_sum(f, h) == 0xFFFFu,
                  "wrong checksum"); /* a joined packet keeps the first frame's */
            x.good += joined;
        }
        x.frames += joined;
        kpi_mbuf_freem(m);
    }
    check(n == stats->packets_in, "counters", n);
    g_errors_in += stats->errors_in;
    g_dropped += stats->dropped;
    return 0;
}

} // extern "C"

/* sfp_list_altra.cpp */
struct sfp_altra::ListedPort {
    std::atomic<uint64_t> speed;
    std::atomic<bool> up;
};
sfp_altra::ListedPort g_listed[2];
sfp_altra::ListedPort *sfp_altra::list_port(void *i, const char *prefix, uint32_t unit,
                                            const uint8_t mac[6]) noexcept {
    check(unit < 2u && i == g_if[unit] && g_if[unit]->attached && !strcmp(prefix, "bnxt") &&
              !memcmp(mac, g_if[unit]->mac, 6u),
          "listed port", unit);
    return &g_listed[unit];
}
void sfp_altra::list_link(ListedPort *p, bool up, uint64_t bits_per_second) noexcept {
    p->speed = bits_per_second;
    p->up = up;
}

void model_delay(uint32_t us) {
    for (const uint64_t end = micros() + us; micros() < end;)
        ;
}

/* The driver's 32-bit register writes (bnxt_model_io.hpp) */
void model_wr32(volatile uint8_t *at, uint32_t value) {
    for (Card &c : g_card)
        if (at >= c.bells && at < c.bells + sizeof(c.bells)) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            return ring_bell(c, static_cast<uint32_t>(at - c.bells), value);
        }
    __atomic_store_n(reinterpret_cast<volatile uint32_t *>(at), value, __ATOMIC_SEQ_CST);
}

int main(int argc, char **argv) {
    g_mode = argc > 1 ? argv[1] : "traffic";
    g_no_join = g_mode == "single";
    if (argc > 2) g_arg = static_cast<int>(strtol(argv[2], nullptr, 0));
    g_bridge_page[0] = kBridgeId, g_bridge_page[1] = 0x00100101u,
    g_bridge_page[6] = g_mode == "bridge" ? 0x00040400u : 0x00030300u;
    if (g_mode == "smmu") g_smmu_page[8] = 1u;
    for (uint32_t u = 0; u < 2u; ++u) {
        g_card[u].unit = u;
        uint8_t *f = g_card[0].cfg + 4096u * u;
        wr32(f, bnxt::kId), wr32(f + 4, 0x00100002u);
        wr32(f + 0x10, static_cast<uint32_t>(kRegs[u]) | 0xCu),
            wr32(f + 0x14, static_cast<uint32_t>(kRegs[u] >> 32));
        wr32(f + 0x18, static_cast<uint32_t>(kBells[u]) | 0xCu),
            wr32(f + 0x1C, static_cast<uint32_t>(kBells[u] >> 32));
        wr32(f + 0x34, 0x48u), wr32(f + 0x48, 0xAC01u), wr32(f + 0xAC, 0x0010u), wr32(f + 0xB4, 0x2830u);
        pthread_t t;
        pthread_create(&t, nullptr, card_thread, &g_card[u]);
    }
    sfp_altra::start();

    if (g_mode == "missing" || g_mode == "smmu" || g_mode == "bridge") { /* the ports must be left alone */
        usleep(300000);
        check(!g_if[0] && !g_card[0].commands && rd32(g_card[0].cfg + 4) == 0x00100002u, "not left alone");
        check(g_log.empty() == (g_mode == "missing"), "log");
        finish("PASS");
    }
    if (g_mode == "refuse" || g_mode == "silent") {
        char text[32];
        snprintf(text, sizeof(text), "command %#x: error %#x", g_arg, g_mode == "refuse" ? 4 : 0xFFFE);
        if (g_arg == 0x17) { /* the one the driver can do without */
            wait_for([] { return g_if[0] && g_if[0]->attached; }, "gave up without its rings reserved");
            finish("PASS");
        }
        if (g_arg == 0) snprintf(text, sizeof(text), "command 0: error %#x", g_mode == "refuse" ? 4 : 0xFFFE);
        wait_for([&] { return logged(text); }, "no message");
        check(!g_if[0], "attached");
        finish("PASS");
    }

    wait_for([] { return g_if[0] && g_if[1] && g_if[0]->link && g_if[1]->link; }, "no link");
    wait_for([] { return g_listed[0].up && g_listed[1].up && g_listed[0].speed == 25000000000ull; },
             "link not listed");
    check((g_bridge_page[1] & 0xFFFFu) == 0x0107u, "bridge command", g_bridge_page[1]);
    for (uint32_t u = 0; u < 2u; ++u) {
        const uint8_t *f = g_card[0].cfg + 4096u * u;
        check(rd16(f + 4) == 0x0406u && rd16(f + 0xB4) == 0x2020u, "config space", rd32(f + 4));
        check(g_if[u]->baud == 25000000000ull, "speed");
        check(g_card[u].mask == 0u, "listening before it is up");
        const auto drop = make(u, 0, 100, 0); /* before the interface is up: dropped, not queued */
        send(u, drop);
        check(g_card[u].frames == 0u, "sent while down");
        flags(u, 1);
        wait_for([&] { return g_card[u].mask == 0xCu; }, "receive mask");
        flags(u, 0x101);
        wait_for([&] { return g_card[u].mask == 0x1Cu; }, "promiscuous mask");
        flags(u, 1);
        wait_for([&] { return g_card[u].mask == 0xCu; }, "receive mask");
        struct {
            char name[16];
            int mtu;
        } mtu{{}, 9000};
        check(g_if[u]->init.ioctl(g_if[u], 0x80206934ul, &mtu) == 0 && g_if[u]->mtu == 9000u, "MTU 9000");
        mtu.mtu = 9001;
        check(g_if[u]->init.ioctl(g_if[u], 0x80206934ul, &mtu) != 0, "MTU 9001 taken");
        for (const unsigned long command : {0xC02C6938ul, 0xC0306938ul, 0xC02C6948ul, 0xC0306948ul}) {
            uint8_t media[48] = {};
            int kinds[2] = {-1, -1}, *list = kinds;
            media[32] = 2; /* room in the list */
            memcpy(media + ((command >> 16 & 0xFFu) == 0x30u ? 40 : 36), &list, sizeof(list));
            check(g_if[u]->init.ioctl(g_if[u], command, media) == 0, "media",
                  static_cast<long long>(command));
            check(rd32(media + 24) == 3u && rd32(media + 28) == 0x100020u && rd32(media + 32) == 1u,
                  "media's state");
            check(kinds[0] == 0x20 && kinds[1] == -1, "list of media", kinds[0]);
        }
        g_if[u]->out_packets = 0;
    }
    if (g_mode == "trouble") trouble();
    pthread_t t[2];
    for (uintptr_t u = 0; u < 2u; ++u)
        pthread_create(&t[u], nullptr, traffic, reinterpret_cast<void *>(u));
    for (pthread_t &p : t)
        pthread_join(p, nullptr);
    check(g_mbufs == 0, "mbufs leaked", g_mbufs);
    check(!logged("stuck") && !logged("missed"), "warnings");
    check((g_joined > 100u) != g_no_join, "joined packets", static_cast<long long>(g_joined));

    g_link_mbps = 0; /* the cable is pulled, and put back */
    wait_for([] { return !g_if[0]->link; }, "link still up");
    send(0, make(0, 0, 100, 0));
    check(g_mbufs == 0, "mbuf leaked while the link is down", g_mbufs);
    g_link_mbps = 10000;
    wait_for([] { return g_if[0]->link && g_if[0]->baud == 10000000000ull; }, "link still down");

    if (g_mode == "dies") {
        g_dead = true;
        wait_for([] { return logged("bnxt0: stopped") && logged("bnxt1: stopped"); }, "not stopped");
        check(!g_if[0]->link, "link up on a dead card");
        send(0, make(0, 0, 100, 0));
        check(g_mbufs == 0, "mbuf leaked on a dead card", g_mbufs);
    }
    finish("PASS");
}
