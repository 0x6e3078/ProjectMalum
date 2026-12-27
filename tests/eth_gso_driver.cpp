// SPDX-License-Identifier: MIT
/* Host test for large TCP frames. It compiles the driver's own transmit functions (cut out of eth_rp1_macb.cpp by
 * test_eth_gso.py) against a model of the GEM that collects what goes on the wire, puts the payload together
 * again as a receiver would, and counts buffers that are freed twice, too early or never. */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "eth_gso.hpp"
#include "eth_tx.hpp"

namespace eth_tx = malum::eth_tx;
namespace eth_gso = malum::eth_gso;

namespace {

int g_failures = 0;
const char *g_case = "";
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s [%s]\n", __FILE__, __LINE__, #cond, g_case);                \
            if (++g_failures > 20) std::exit(1);                                                             \
        }                                                                                                    \
    } while (0)

constexpr uint32_t kTxRingSize = eth_tx::kTxRingSize, kTxMaxSegs = eth_tx::kTxMaxSegs;
constexpr uint32_t kTxCtrlLast = eth_tx::kTxCtrlLast, kTxCtrlWrap = eth_tx::kTxCtrlWrap,
                   kTxCtrlUsed = eth_tx::kTxCtrlUsed;
constexpr size_t kHostPageSize = 16384u;
constexpr uint32_t kDltEn10mb = 1u, kThreadUnint = 0u;
using errno_t = int;
struct ifnet {};
using ifnet_t = ifnet *;

struct mbuf {
    std::vector<uint8_t> room;
    size_t start = 0, len = 0;
    mbuf *next = nullptr;
    bool freed = false;
};
using mbuf_t = mbuf *;
int g_freed;
void kpi_mbuf_freem(mbuf_t m) {
    for (; m; m = m->next) {
        CHECK(!m->freed);
        m->freed = true;
        std::fill(m->room.begin(), m->room.end(), 0xDD); /* sending it from now on shows */
    }
    ++g_freed;
}
size_t kpi_mbuf_len(mbuf_t m) {
    return m->len;
}
void *kpi_mbuf_data(mbuf_t m) {
    return m->room.data() + m->start;
}
mbuf_t kpi_mbuf_next(mbuf_t m) {
    return m->next;
}
int kpi_mbuf_copydata(mbuf_t m, size_t off, size_t len, void *out) {
    auto *p = static_cast<uint8_t *>(out);
    for (; m && len; m = m->next) {
        if (off >= m->len) {
            off -= m->len;
            continue;
        }
        const size_t n = std::min(len, m->len - off);
        std::memcpy(p, m->room.data() + m->start + off, n);
        p += n;
        len -= n;
        off = 0;
    }
    return len ? 22 : 0;
}
uint64_t kpi_mbuf_data_to_physical(void *p) {
    return reinterpret_cast<uint64_t>(p);
}
uint64_t to_rp1_dma(uint64_t pa) {
    return pa;
}
void kpi_bpf_tap_out(ifnet_t, uint32_t, mbuf_t, void *, uint32_t) {}
uint64_t g_out_packets, g_out_bytes, g_out_errors;
void kpi_ifnet_stat_increment_out(ifnet_t, uint64_t p, uint64_t b, uint64_t e) {
    g_out_packets += p;
    g_out_bytes += b;
    g_out_errors += e;
}
void cpu_cache_clean(void *, size_t) {}
uint64_t now_usec() {
    return 0;
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = 0;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns;
}
template <typename... A> void klog(const char *, A...) {}

struct IOLock {
    int held;
};
struct IOBufferMemoryDescriptor {
    uint8_t *bytes;
};
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *d) {
    return d->bytes;
}
namespace platform {
struct DeviceDmaRegion {
    IOBufferMemoryDescriptor *desc;
    uint64_t phys;
};
struct ScopedIoLock {
    IOLock *l;
    explicit ScopedIoLock(IOLock *k) : l(k) { CHECK(l->held++ == 0); }
    ~ScopedIoLock() { --l->held; }
};
template <typename P> bool wait_us_until(uint64_t, uint32_t, P &&done) {
    return done();
}
} // namespace platform

#include "eth_gso_types.inc"

GemDesc64 g_ring[kTxRingSize];
struct Gem {
    uint32_t next = 0;
    int budget = 0; /* frames it may send in one sleep; -1: all of them, at the doorbell */
    bool kicked = false;
    std::vector<std::vector<uint8_t>> wire;

    void send(int frames) {
        while (frames-- != 0 && !(g_ring[next].ctrl & kTxCtrlUsed)) {
            std::vector<uint8_t> f;
            uint32_t i = next;
            for (;;) {
                const auto &d = g_ring[i];
                CHECK(!(d.ctrl & kTxCtrlUsed));
                CHECK(((d.ctrl & kTxCtrlWrap) != 0u) == (i == kTxRingSize - 1u));
                const auto *p = reinterpret_cast<const uint8_t *>(d.addr | (uint64_t(d.addrh) << 32));
                f.insert(f.end(), p, p + (d.ctrl & 0x3FFFu));
                const bool last = d.ctrl & kTxCtrlLast;
                i = (i + 1u) % kTxRingSize;
                if (last) break;
            }
            g_ring[next].ctrl = g_ring[next].ctrl | kTxCtrlUsed;
            next = i;
            wire.push_back(f);
        }
    }
} g_gem;

struct MmioRegion {
    uint32_t rd32(uint32_t) const { return 0u; }
    void wr32(uint32_t off, uint32_t v) const {
        if (off != kRegNcr) return;
        if (!(v & kNcrTe)) g_gem.next = 0;
        if (v & kNcrTstart) {
            g_gem.kicked = true;
            if (g_gem.budget < 0) g_gem.send(-1);
        }
    }
};

struct DriverState {
    uint32_t tx_waiters = 0u;
    MmioRegion mmio;
    IOLock *tx_lock;
    GemDesc64 *tx_ring;
    uint64_t tx_ring_pa, tx_lin_pa;
    uint8_t *tx_lin_va;
    eth_tx::BouncePool tx_lin_pool;
    TxSlotMeta tx_meta[kTxRingSize];
    uint32_t tx_head, tx_tail, raw_used, tx_bytes, tx_wait, mtu, speed_mbps;
    uint64_t tx_queued, tx_done, tx_packets, tx_drops, last_activity_us;
    bool running, stopped, raw_on, tx_kick;
    eth_tx::Counters tx_counters;
    platform::DeviceDmaRegion gso_headers;
};
IOLock g_lock;
DriverState g_state, *g_drv = &g_state;
void kpi_IOLockLock(IOLock *l) {
    CHECK(l->held++ == 0);
}
void kpi_IOLockWakeup(IOLock *, void *, bool) {}
void kpi_IOLockUnlock(IOLock *l) {
    CHECK(--l->held == 0);
}
void set_running(bool up) noexcept;
int g_sleeps, g_down_at;
int kpi_IOLockSleepDeadline(IOLock *l, void *, uint64_t, uint32_t) {
    CHECK(l->held == 1);
    CHECK(g_gem.kicked); /* never sleep on frames the GEM was not told about */
    ++g_sleeps;
    if (g_gem.budget > 0) g_gem.send(g_gem.budget);
    if (g_down_at && g_sleeps == g_down_at) {
        --l->held;
        set_running(false);
        ++l->held;
    }
    return 1;
}

#include "eth_gso.inc"

ifnet g_if;
alignas(16384) uint8_t g_headers[kTxRingSize * eth_gso::kMaxHeader],
    g_bounce[eth_tx::kTxLinSlots * eth_tx::kTxLinSlotSize];
IOBufferMemoryDescriptor g_headers_md{g_headers};
std::mt19937 g_random(1);
uint32_t pick(uint32_t lo, uint32_t hi) {
    return lo + g_random() % (hi - lo + 1u);
}

void reset(const char *name, int budget) {
    g_case = name;
    g_state = {};
    g_state.tx_lock = &g_lock;
    g_state.tx_ring = g_ring;
    g_state.tx_lin_va = g_bounce;
    g_state.tx_lin_pa = reinterpret_cast<uint64_t>(g_bounce);
    g_state.gso_headers = {&g_headers_md, reinterpret_cast<uint64_t>(g_headers)};
    g_state.mtu = 1500;
    g_state.speed_mbps = 1000;
    g_gem = {};
    g_gem.budget = budget;
    g_freed = g_sleeps = g_down_at = 0;
    g_out_packets = g_out_bytes = g_out_errors = 0;
    for (uint32_t i = 0; i < kTxRingSize; ++i) {
        g_ring[i].ctrl = kTxCtrlUsed | (i == kTxRingSize - 1u ? kTxCtrlWrap : 0u);
        g_state.tx_meta[i] = {nullptr, 0u, 0u, eth_tx::kTxLinNoSlot};
    }
    set_running(true);
}

struct Frame {
    std::vector<uint8_t> bytes;
    uint32_t header, l3, l4;
    bool v6;
};

Frame make_frame(bool v6, bool vlan, uint32_t options, uint32_t payload, uint8_t flags, uint32_t seq,
                 uint32_t ip_options = 0) {
    Frame f;
    f.v6 = v6;
    f.l3 = vlan ? 18 : 14;
    f.l4 = f.l3 + (v6 ? 40 : 20 + ip_options);
    f.header = f.l4 + 20 + options;
    f.bytes.resize(f.header + payload);
    auto *b = f.bytes.data();
    for (uint32_t i = 0; i < f.header; ++i)
        b[i] = uint8_t(pick(0, 255));
    if (vlan) eth_gso::put16(b + 12, 0x8100);
    eth_gso::put16(b + f.l3 - 2, v6 ? 0x86DD : 0x0800);
    auto *ip = b + f.l3;
    if (v6) {
        ip[0] = 0x60;
        ip[6] = 6;
    } else {
        ip[0] = uint8_t(0x45 + ip_options / 4);
        ip[9] = 6;
        ip[6] = 0x40;
        ip[7] = 0;
        eth_gso::put16(ip + 4, 0xFFFE); /* the identification wraps */
    }
    auto *tcp = b + f.l4;
    eth_gso::put32(tcp + 4, seq);
    tcp[12] = uint8_t((20 + options) / 4 << 4);
    tcp[13] = flags;
    for (uint32_t i = 0; i < payload; ++i)
        b[f.header + i] = uint8_t(g_random());
    return f;
}

std::vector<std::unique_ptr<mbuf>> g_all;
mbuf_t make_chain(const std::vector<uint8_t> &bytes, uint32_t header, uint32_t lo, uint32_t hi) {
    mbuf_t head = nullptr, *link = &head;
    size_t at = 0;
    while (at < bytes.size()) {
        const size_t n =
            std::min<size_t>(bytes.size() - at, at ? pick(lo, hi) : header + pick(0, 1) * pick(0, 99));
        auto m = std::make_unique<mbuf>();
        m->start = pick(0, 64);
        m->room.resize(m->start + n + 1);
        m->len = n;
        std::memcpy(m->room.data() + m->start, bytes.data() + at, n);
        at += n;
        *link = m.get();
        link = &m->next;
        g_all.push_back(std::move(m));
        if (pick(0, 9) == 0) { /* an empty one in between */
            g_all.push_back(std::make_unique<mbuf>());
            g_all.back()->room.resize(1);
            *link = g_all.back().get();
            link = &g_all.back()->next;
        }
    }
    return head;
}

uint32_t sum16(const uint8_t *p, size_t n) {
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        s += eth_gso::get16(p + i);
    return s;
}

/* Checks the frames as a receiver would. */
void check_wire(const Frame &f, uint32_t mss, size_t from = 0) {
    const uint32_t payload = uint32_t(f.bytes.size()) - f.header;
    uint32_t at = 0, i = 0;
    for (size_t k = from; k < g_gem.wire.size() && at < payload; ++k, ++i) {
        const auto &w = g_gem.wire[k];
        CHECK(w.size() > f.header && w.size() - f.l3 <= 1500u);
        const uint32_t size = uint32_t(w.size()) - f.header;
        const bool last = at + size == payload;
        CHECK(size == mss || last);
        CHECK(!std::memcmp(w.data() + f.header, f.bytes.data() + f.header + at, size));
        CHECK(!std::memcmp(w.data(), f.bytes.data(), f.l3));
        const uint8_t *ip = w.data() + f.l3, *tcp = w.data() + f.l4, *was = f.bytes.data() + f.l4;
        if (f.v6) {
            CHECK(eth_gso::get16(ip + 4) == w.size() - f.l4);
        } else {
            CHECK(eth_gso::get16(ip + 2) == w.size() - f.l3);
            CHECK(eth_gso::get16(ip + 4) == ((0xFFFEu + i) & 0xFFFFu) && !eth_gso::get16(ip + 10));
        }
        CHECK(eth_gso::get32(tcp + 4) == uint32_t(eth_gso::get32(was + 4) + at));
        CHECK(!std::memcmp(tcp + 8, was + 8, 5)); /* acknowledgement and header length */
        CHECK(!std::memcmp(tcp + 20, was + 20, f.header - f.l4 - 20));
        uint8_t flags = was[13];
        if (i) flags &= uint8_t(~eth_gso::kCwr);
        if (!last) flags &= uint8_t(~(eth_gso::kFin | eth_gso::kPsh));
        CHECK(tcp[13] == flags);
        const uint32_t n = f.v6 ? 32 : 8;
        CHECK(eth_gso::get16(tcp + 16) ==
              eth_gso::fold(sum16(ip + (f.v6 ? 8 : 12), n) + 6u + uint32_t(w.size()) - f.l4));
        at += size;
    }
    CHECK(at == payload);
}

void finish() {
    g_gem.send(-1);
    set_running(false);
    set_running(true);
    CHECK(!g_drv->tx_bytes && !g_drv->tx_lin_pool.in_use() && g_drv->tx_done == g_drv->tx_queued);
}

void all_shapes() {
    reset("all shapes", -1);
    int frames = 0;
    for (uint32_t n = 0; n < 3000; ++n) {
        const bool v6 = n & 1, vlan = n % 5 == 0;
        const uint32_t options = pick(0, 10) * 4, room = 1500 - (v6 ? 40 : 20) - 20 - options;
        const uint32_t mss = n % 7 == 0 ? 9000 : pick(500, room);
        const auto f =
            make_frame(v6, vlan, options, pick(1, 65000), n % 3 ? 0x98 : 0x11, uint32_t(g_random()));
        const size_t from = g_gem.wire.size();
        mbuf_t m =
            n % 11 == 0 ? make_chain(f.bytes, f.header, 1, 60) : make_chain(f.bytes, f.header, 100, 16000);
        CHECK(output_large(&g_if, m, uint32_t(f.bytes.size()), v6, mss) == 0);
        check_wire(f, std::min(mss, room), from);
        g_gem.wire.clear();
        ++frames;
    }
    CHECK(g_drv->tx_counters.submit_linear > 100u); /* chains of small pieces were copied */
    finish();
    CHECK(g_freed == frames && !g_out_errors);
    g_all.clear();
}

/* The longest headers there are: 60 bytes each for IPv4 and TCP. */
void long_headers() {
    reset("long headers", -1);
    for (uint32_t n = 0; n < 2 * 11 * 11; ++n) {
        const uint32_t ip_options = n / 2 % 11 * 4, options = n / 22 * 4;
        const uint32_t mss = 1500 - 40 - ip_options - options;
        const auto f = make_frame(false, n & 1, options, 20000, 0x18, n, ip_options);
        CHECK(output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()), false,
                           mss) == 0);
        check_wire(f, mss);
        g_gem.wire.clear();
    }
    finish();
    CHECK(!g_out_errors);
    g_all.clear();
}

/* The wire is slower than the sender: it has to sleep, nothing is lost, and the queue stays short. */
void slow_wire() {
    reset("slow wire", 41); /* 500 us at 1 Gbit/s */
    std::vector<Frame> sent;
    for (int n = 0; n < 60; ++n) {
        sent.push_back(make_frame(n & 1, false, 12, 64000, 0x10, uint32_t(n)));
        const auto &f = sent.back();
        CHECK(output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()), n & 1,
                           1428) == 0);
        CHECK(g_drv->tx_bytes <= eth_tx::queue_limit(1000));
    }
    CHECK(g_sleeps > 20);
    g_gem.send(-1);
    size_t from = 0;
    for (const auto &f : sent) {
        check_wire(f, 1428, from);
        from += (f.bytes.size() - f.header + 1427) / 1428;
    }
    CHECK(from == g_gem.wire.size() && g_out_packets == from);
    finish();
    CHECK(g_freed == 60 && !g_out_errors);
    g_all.clear();
}

/* The GEM stands still: the sender gives up, and the half-sent buffer is freed once, after its last use. */
void stuck() {
    reset("stuck", 0);
    std::vector<Frame> sent;
    int refused = 0;
    for (int n = 0; n < 8; ++n) {
        sent.push_back(make_frame(false, false, 12, 64000, 0x10, uint32_t(n)));
        const auto &f = sent.back();
        const int e = output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()),
                                   false, 1448);
        CHECK(e == 0 || e == 55);
        refused += e == 55;
    }
    CHECK(refused >= 4 && g_out_errors == uint64_t(refused));
    CHECK(g_freed == refused - 1); /* one was partly queued: still in use */
    g_gem.send(-1);                /* the model reads every buffer now; a freed one would be full of 0xDD */
    size_t from = 0;
    for (int n = 0; n < 8 - refused; ++n) {
        check_wire(sent[size_t(n)], 1448, from);
        from += 45;
    }
    const auto &half = sent[size_t(8 - refused)];
    for (size_t k = from, at = half.header; k < g_gem.wire.size(); ++k, at += 1448)
        CHECK(!std::memcmp(g_gem.wire[k].data() + half.header, half.bytes.data() + at,
                           g_gem.wire[k].size() - half.header));
    finish();
    CHECK(g_freed == 8);
    g_all.clear();
}

/* en0 goes down while a sender sleeps. */
void down_while_waiting() {
    for (int at = 1; at < 6; ++at) {
        reset("down while waiting", 3);
        g_down_at = at;
        int n = 0;
        for (; n < 40 && g_drv->running; ++n) {
            const auto f = make_frame(false, false, 12, 64000, 0x10, uint32_t(n));
            CHECK(output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()),
                               false, 1448) == 0);
        }
        CHECK(!g_drv->running && g_freed == n && !g_drv->tx_bytes && !g_lock.held);
        g_all.clear();
    }
}

void refused() {
    reset("refused", -1);
    auto bad = [&](auto change, uint32_t mss) {
        auto f = make_frame(false, false, 0, 5000, 0x10, 1);
        change(f);
        const int before = g_freed;
        CHECK(output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()), false,
                           mss) == 22);
        CHECK(g_freed == before + 1);
    };
    bad([](Frame &) {}, 0);
    bad([](Frame &f) { f.bytes[f.l3 + 9] = 17; }, 1448);
    bad([](Frame &f) { f.bytes[f.l3] = 0x44; }, 1448);
    bad([](Frame &f) { f.bytes[f.l3 + 6] = 0x20; }, 1448);
    bad([](Frame &f) { f.bytes[f.l4 + 12] = 0x40; }, 1448);
    bad([](Frame &f) { f.bytes[f.l4 + 13] = 0x02; }, 1448);
    bad([](Frame &f) { f.bytes[13] = 6; }, 1448);
    CHECK(g_gem.wire.empty() && g_drv->tx_counters.gso_refused == 7u);
    /* Urgent data: the pointer counts from each frame's own start. */
    auto f = make_frame(false, false, 0, 4000, 0x30, 1);
    eth_gso::put16(f.bytes.data() + f.l4 + 18, 2000);
    CHECK(output_large(&g_if, make_chain(f.bytes, f.header, 2048, 4096), uint32_t(f.bytes.size()), false,
                       1460) == 0);
    CHECK(g_gem.wire.size() == 3u);
    const uint32_t want[] = {2000, 540, 0};
    for (size_t i = 0; i < 3 && i < g_gem.wire.size(); ++i) {
        const auto *tcp = g_gem.wire[i].data() + f.l4;
        CHECK(eth_gso::get16(tcp + 18) == want[i] && ((tcp[13] & 0x20) != 0) == (want[i] != 0));
    }
    finish();
    g_all.clear();
}

} // namespace

int main() {
    all_shapes();
    long_headers();
    slow_wire();
    stuck();
    down_while_waiting();
    refused();
    if (g_failures) return 1;
    std::puts("eth large frames: OK");
    return 0;
}
