/* SPDX-License-Identifier: MIT */
/* Host test: the RK3588 GMAC driver (rk3588_gmac.cpp and its core) against a model of the MAC and its PHY on plain
 * memory. The model moves whenever the driver waits, so there are no threads and time is simulated. */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "malum_platform.hpp"
#include "rk3588_eth.hpp"
#include "rk3588_gmac_core.hpp"

using namespace malum;
using namespace malum::rk3588_gmac;
using Bytes = std::vector<uint8_t>;

namespace malum {
struct mbuf {
    Bytes storage = Bytes(2048);
    uint8_t *data = storage.data(), *header = nullptr;
    size_t length = 0;
    mbuf *next = nullptr;
};
namespace rk3588_gmac {
bool register_ethernet() noexcept;
void quiesce_ethernet() noexcept;
} // namespace rk3588_gmac
} // namespace malum

namespace {

int g_failures = 0;
std::string g_log;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL line %d: %s\n%s", __LINE__, #cond, g_log.c_str());                    \
            g_log.clear();                                                                                   \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

uint64_t g_now_us = 1'000'000;
std::string g_failure;
unsigned g_prepared, g_allocated;
uint64_t g_user;
int g_media;
bool g_attach_fails = false, g_locked = false, g_exhausted = false;
int g_mbufs = 0;

/* ---- hardware ---- */

std::map<uint64_t, std::vector<uint32_t>> g_pages;
uint32_t &reg(uint64_t phys) {
    auto &page = g_pages[phys & ~0x3FFFULL];
    page.resize(0x10000 / 4);
    return page[(phys & 0x3FFF) / 4];
}
uint32_t &mac(uint32_t offset) {
    return reg(kMacPhys + offset);
}

Bytes g_arena(kArenaBytes);
constexpr uint32_t kArenaPhys = 0x48000000u;

struct Phy8531 {
    uint16_t regs[32] = {};
    std::map<uint16_t, uint16_t> ext;
    bool answers = true;
} g_phy;

struct Model {
    uint32_t tx = 0, rx = 0, resets = 0, mdio_early = 0;
    bool rx_clock = true, tx_stuck = false, bus_error = false, tx_errors = false;
    std::vector<Bytes> sent;
    struct Incoming {
        Bytes frame;
        uint32_t des2, des3;
    };
    std::deque<Incoming> incoming;
    uint32_t overflows = 0;
} hw;

void plug(uint32_t speed, bool full, bool connected = true) {
    const uint16_t code = speed == 1000 ? 2 : speed == 100 ? 1 : 0;
    g_phy.regs[17] = connected ? static_cast<uint16_t>(code << 14 | full << 13 | 1 << 11 | 1 << 10) : 0;
}

void mdio() {
    const uint32_t command = mac(kMacMdioAddr);
    if (!(command & kMdioGb) || !g_phy.answers) return;
    if (reg(kCruPhys + kCruGateCon32) != 0x0AB30000u) ++hw.mdio_early;
    CHECK((command >> 21 & 31) == 1 && (command >> 8 & 15) == 4);
    const uint32_t r = command >> 16 & 31;
    uint16_t &target = r == 31 ? g_phy.ext[g_phy.regs[30]] : g_phy.regs[r];
    if ((command >> 2 & 3) == 1)
        target = static_cast<uint16_t>(mac(kMacMdioData));
    else
        mac(kMacMdioData) = target;
    mac(kMacMdioAddr) = command & ~kMdioGb;
}

uint8_t *dma(uint32_t phys, uint32_t length) {
    const uint32_t offset = phys - kArenaPhys;
    if (offset > kArenaBytes || length > kArenaBytes - offset) {
        std::fprintf(stderr, "DMA outside the driver's memory: %#x + %u\n", phys, length);
        std::exit(2);
    }
    return g_arena.data() + offset;
}
uint32_t *descriptor(uint32_t base, uint32_t i) {
    return reinterpret_cast<uint32_t *>(dma(base + i * 16, 16));
}

void hardware() {
    mdio();
    if ((mac(kDmaMode) & kDmaModeSwr) && hw.rx_clock) {
        ++hw.resets;
        const uint32_t version = mac(kVersion), f0 = mac(kHwFeature0), f1 = mac(kHwFeature1),
                       address = mac(kMacMdioAddr);
        for (uint32_t i = 0; i < 0x2000; i += 4)
            mac(i) = 0;
        mac(kVersion) = version, mac(kHwFeature0) = f0, mac(kHwFeature1) = f1, mac(kMacMdioAddr) = address;
        hw.tx = hw.rx = 0;
        hw.bus_error = false;
    }
    mac(kDmaCh0Status) = hw.bus_error ? kDmaStatFbe : 0;
    if (hw.bus_error) return;

    if ((mac(kDmaCh0TxControl) & kDmaTxSt) && (mac(kMacConfig) & kMacTe) && !hw.tx_stuck) {
        const uint32_t base = mac(kDmaCh0TxListAddr), size = mac(kDmaCh0TxRingLen) + 1;
        for (; base + hw.tx * 16 != mac(kDmaCh0TxTailPtr); hw.tx = (hw.tx + 1) % size) {
            uint32_t *d = descriptor(base, hw.tx);
            CHECK((d[3] & (kRdes3Own | kRdes3Fd | kRdes3Ld)) == (kRdes3Own | kRdes3Fd | kRdes3Ld) &&
                  d[1] == 0);
            CHECK((d[3] & 0x7FFF) == d[2] && d[2] >= 14 && d[2] <= 1518);
            const uint8_t *frame = dma(d[0], d[2]);
            hw.sent.emplace_back(frame, frame + d[2]);
            d[3] = kRdes3Fd | kRdes3Ld | (hw.tx_errors ? kRdes3Es : 0);
        }
    }
    if ((mac(kDmaCh0RxControl) & kDmaTxSt) && (mac(kMacConfig) & kMacRe)) {
        const uint32_t base = mac(kDmaCh0RxListAddr), size = mac(kDmaCh0RxRingLen) + 1;
        for (; !hw.incoming.empty(); hw.incoming.pop_front()) {
            if (base + hw.rx * 16 == mac(kDmaCh0RxTailPtr)) {
                ++hw.overflows;
                continue;
            }
            const auto &in = hw.incoming.front();
            uint32_t *d = descriptor(base, hw.rx);
            CHECK(d[3] == (kRdes3Own | kRdes3Buf1v));
            std::memcpy(dma(d[0], 2048), in.frame.data(), in.frame.size());
            d[0] = d[1] = 0xDEAD;
            d[2] = in.des2;
            d[3] = in.des3;
            hw.rx = (hw.rx + 1) % size;
        }
    }
}

/* ---- the world outside, run while the driver sleeps ---- */

std::deque<std::pair<uint64_t, std::function<void()>>> g_events;

void pass(uint64_t us) {
    g_now_us += us;
    hardware();
    static bool inside = false;
    if (inside || g_locked) return;
    inside = true;
    while (!g_events.empty() && g_events.front().first <= g_now_us) {
        const auto event = g_events.front().second;
        g_events.pop_front();
        event();
    }
    inside = false;
}

/* ---- macOS ---- */

struct Mac0S {
    rk3588_eth::Interface config{};
    uint8_t mac[6] = {};
    uint16_t flags = 0;
    uint64_t baudrate = 0;
    int entries = 0, placeholders = 0;
    std::vector<uint32_t> link_events;
    std::vector<Bytes> received;
    uint32_t rx_errors = 0, rx_dropped = 0, tx_ok = 0, tx_errors = 0;
    void (*worker)(void *) = nullptr;
} os;

Bytes frame(size_t length, uint8_t seed) {
    Bytes f(length);
    for (size_t i = 0; i < length; ++i)
        f[i] = static_cast<uint8_t>(seed + i * 7);
    return f;
}
errno_t send(const Bytes &data) {
    auto *m = new mbuf;
    ++g_mbufs;
    m->storage = data;
    m->data = m->storage.data();
    m->length = data.size();
    return os.config.output(nullptr, m);
}
void arrive(const Bytes &data, uint32_t des3 = kRdes3Fd | kRdes3Ld, uint32_t des2 = 0) {
    Bytes with_fcs = data;
    with_fcs.resize(std::min<size_t>(data.size() + 4, 2048), 0xFC);
    hw.incoming.push_back({with_fcs, des2, des3 | static_cast<uint32_t>(data.size() + 4)});
}
void set_flags(uint16_t flags) {
    os.flags = flags;
    CHECK(os.config.ioctl(nullptr, rk3588_eth::kSiocSifFlags, nullptr) == 0);
}
bool logged(const char *text) {
    return g_log.find(text) != std::string::npos;
}

/* The device tree that rk3588_loader.c keeps: /ethernet@fe1c0000 with `mac-address` and `tx_delay`, and
 * `serial-number` in the root. */
Bytes device_tree(const Bytes &address, const std::string &serial, const Bytes &tx_delay) {
    Bytes strings, tree;
    auto word = [](Bytes &b, uint32_t v) {
        for (int s = 24; s >= 0; s -= 8)
            b.push_back(static_cast<uint8_t>(v >> s));
    };
    auto pad = [&] {
        while (tree.size() % 4)
            tree.push_back(0);
    };
    auto property = [&](const char *name, const Bytes &value) {
        word(tree, 3), word(tree, static_cast<uint32_t>(value.size())),
            word(tree, static_cast<uint32_t>(strings.size()));
        tree.insert(tree.end(), value.begin(), value.end());
        pad();
        strings.insert(strings.end(), name, name + std::strlen(name) + 1);
    };
    auto node = [&](const char *name) {
        word(tree, 1);
        tree.insert(tree.end(), name, name + std::strlen(name) + 1);
        pad();
    };
    node("");
    property("serial-number", Bytes(serial.c_str(), serial.c_str() + serial.size() + 1));
    node("ethernet@fe1c0000");
    property("mac-address", address);
    if (!tx_delay.empty()) property("tx_delay", tx_delay);
    word(tree, 2), word(tree, 2), word(tree, 9);
    Bytes out;
    const uint32_t body = static_cast<uint32_t>(tree.size()), names = static_cast<uint32_t>(strings.size());
    for (uint32_t v : {0xD00DFEEDu, 40 + body + names, 40u, 40 + body, 0u, 17u, 16u, 0u, names, body})
        word(out, v);
    out.insert(out.end(), tree.begin(), tree.end());
    out.insert(out.end(), strings.begin(), strings.end());
    return out;
}
const Bytes kTreeAddress = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
const char kTreeSerial[] = "0123456789abcdef";
Bytes g_tree = device_tree(kTreeAddress, kTreeSerial, {0, 0, 0, 66});
constexpr uint64_t kTreePhys = platform::kFirmwareFdtPhys;

} // namespace

/* ---- kernel functions ---- */

int g_thread_exits = 0;
extern "C" {
task_t kpi_kernel_task = nullptr;
uintptr_t kpi_ml_io_map(uint64_t phys, uint64_t) {
    if (phys == kTreePhys) {
        (void)reg(phys);
        std::memcpy(g_pages[phys].data(), g_tree.data(), g_tree.size());
    }
    (void)reg(phys);
    return reinterpret_cast<uintptr_t>(g_pages[phys].data());
}
void kpi_IODelay(unsigned us) {
    pass(us);
}
void kpi_IOSleep(unsigned ms) {
    pass(ms * 1000ull);
}
void kpi_clock_get_uptime(uint64_t *t) {
    *t = ++g_now_us;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {
    *ns = t * 1000;
}
void kpi_nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {
    *t = ns / 1000;
}
void *kpi_current_thread() {
    return nullptr;
}
int kpi_thread_policy_set(void *, uint32_t, const uint32_t *, uint32_t) {
    return 0;
}
void kpi_IOExitThread(void) {
    ++g_thread_exits;
}
void *kpi_IOCreateThread(IOThreadFunc fn, void *) {
    if (g_failure == "worker") return nullptr;
    os.worker = fn;
    return &os;
}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
IOLock *kpi_IOLockAlloc() {
    return reinterpret_cast<IOLock *>(&g_locked);
}
void kpi_IOLockFree(IOLock *) {}
void kpi_IOLockLock(IOLock *) {
    CHECK(!g_locked);
    g_locked = true;
}
void kpi_IOLockUnlock(IOLock *) {
    CHECK(g_locked);
    g_locked = false;
}

IOBufferMemoryDescriptor *kpi_IOBufferMemoryDescriptor_withOptions(IOOptionBits options, size_t size,
                                                                   size_t) {
    CHECK(size >= kArenaBytes && size < kArenaBytes + kHostPageSize && (options & 0x10));
    ++g_allocated;
    return reinterpret_cast<IOBufferMemoryDescriptor *>(size);
}
IOReturn kpi_IOGeneralMemoryDescriptor_prepare(IOMemoryDescriptor *, IODirection) {
    if (g_failure == "prepare") return kIOReturnIOError;
    ++g_prepared;
    return kIOReturnSuccess;
}
IOReturn kpi_IOGeneralMemoryDescriptor_complete(IOMemoryDescriptor *, IODirection) {
    CHECK(g_prepared != 0);
    --g_prepared;
    return kIOReturnSuccess;
}
addr64_t kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(IOMemoryDescriptor *md, IOByteCount,
                                                          IOByteCount *length, IOOptionBits) {
    *length = reinterpret_cast<size_t>(md);
    if (g_failure == "segment") return 0;
    return g_failure == "high" ? 0x100000000ULL - *length + kHostPageSize : kArenaPhys;
}
void *kpi_IOBufferMemoryDescriptor_getBytesNoCopy(IOBufferMemoryDescriptor *) {
    return g_arena.data();
}
IOReturn kpi_IOSetProcessorCacheMode(task_t, uintptr_t, uint64_t size, uint32_t mode) {
    CHECK(mode == 4 && size >= kArenaBytes);
    if (size % kHostPageSize != 0) return kIOReturnIOError; /* as macOS does */
    return g_failure == "cache" ? kIOReturnIOError : kIOReturnSuccess;
}
void kpi_OSObject_release(const OSObject *) {
    CHECK(g_allocated != 0);
    --g_allocated;
}

int kpi_copyout(const void *src, uint64_t dst, size_t size) {
    CHECK(!g_locked && size == sizeof(int));
    if (dst != g_user) return 14;
    std::memcpy(&g_media, src, sizeof(g_media));
    return 0;
}
errno_t kpi_ifnet_stat_increment(ifnet_t, const ifnet_stat_increment_param *stats) {
    CHECK(!g_locked && stats->packets_in == 0);
    os.rx_errors += stats->errors_in;
    os.rx_dropped += stats->dropped;
    return 0;
}

errno_t kpi_ifnet_set_baudrate(ifnet_t, uint64_t rate) {
    os.baudrate = rate;
    return 0;
}
errno_t kpi_ifnet_event(ifnet_t, void *event) {
    os.link_events.push_back(static_cast<uint32_t *>(event)[5]);
    return 0;
}
uint16_t kpi_ifnet_flags(ifnet_t) {
    return os.flags;
}
errno_t kpi_ifnet_set_flags(ifnet_t, uint16_t, uint16_t) {
    return 0;
}
errno_t kpi_ifnet_set_mtu(ifnet_t, uint32_t) {
    return 0;
}
errno_t kpi_ifnet_set_lladdr(ifnet_t, const void *, size_t) {
    return g_failure == "lladdr" ? 12 : 0;
}
errno_t kpi_ether_ioctl(ifnet_t, uint32_t, void *) {
    return 45;
}
errno_t kpi_ifnet_stat_increment_out(ifnet_t, uint64_t ok, uint64_t, uint64_t errors) {
    os.tx_ok += static_cast<uint32_t>(ok);
    os.tx_errors += static_cast<uint32_t>(errors);
    return 0;
}
errno_t kpi_ifnet_input_extended(ifnet_t, mbuf_t m, mbuf_t last, const ifnet_stat_increment_param *stats) {
    uint32_t n = 0;
    for (; m; ++n) {
        CHECK(m->data == m->header + 14 && reinterpret_cast<uintptr_t>(m->data) % 4 == 0);
        os.received.emplace_back(m->header, m->data + m->length);
        mbuf *next = m->next;
        CHECK((m == last) == !next);
        delete m;
        --g_mbufs;
        m = next;
    }
    CHECK(stats->packets_in == n);
    os.rx_errors += stats->errors_in;
    os.rx_dropped += stats->dropped;
    return 0;
}
errno_t kpi_mbuf_allocpacket(mbuf_how_t, size_t size, unsigned *, mbuf_t *m) {
    if (g_exhausted) return 12;
    CHECK(size == 2048);
    *m = new mbuf;
    ++g_mbufs;
    return 0;
}
void kpi_mbuf_freem(mbuf_t m) {
    delete m;
    --g_mbufs;
}
void *kpi_mbuf_data(mbuf_t m) {
    return m->data;
}
errno_t kpi_mbuf_setdata(mbuf_t m, void *data, size_t length) {
    m->data = static_cast<uint8_t *>(data);
    m->length = length;
    CHECK(m->data + length <= m->storage.data() + m->storage.size());
    return 0;
}
errno_t kpi_mbuf_setnextpkt(mbuf_t m, mbuf_t next) {
    m->next = next;
    return 0;
}
size_t kpi_mbuf_pkthdr_len(const mbuf_t m) {
    return m->length;
}
void kpi_mbuf_pkthdr_setlen(mbuf_t m, size_t length) {
    CHECK(m->length == length);
}
errno_t kpi_mbuf_pkthdr_setrcvif(mbuf_t, ifnet_t) {
    return 0;
}
void kpi_mbuf_pkthdr_setheader(mbuf_t m, void *header) {
    m->header = static_cast<uint8_t *>(header);
}
errno_t kpi_mbuf_copydata(const mbuf_t m, size_t offset, size_t length, void *out) {
    if (offset + length > m->length) return 22;
    std::memcpy(out, m->data + offset, length);
    return 0;
}
void kpi_bpf_tap_in(ifnet_t, uint32_t, mbuf_t, void *, size_t) {}
void kpi_bpf_tap_out(ifnet_t, uint32_t, mbuf_t, void *, size_t) {}

void malum_darwin_iolog_tramp(const char *format, const uint64_t *args, size_t count) {
    std::string spec;
    for (size_t n = 0; *format; ++format) {
        if (*format != '%') {
            g_log += *format;
            continue;
        }
        for (spec = "%"; !std::strchr("sduxp", *++format);)
            spec += *format;
        spec += *format;
        CHECK(n < count);
        char text[256];
        const uint64_t value = args[n++];
        if (*format == 's')
            std::snprintf(text, sizeof(text), spec.c_str(), reinterpret_cast<const char *>(value));
        else
            std::snprintf(text, sizeof(text), spec.c_str(), static_cast<unsigned>(value));
        g_log += text;
    }
}
}

namespace malum::rk3588_eth {
bool attach_en0(const Interface &config, ifnet_t &ifp) noexcept {
    os.config = config;
    std::memcpy(os.mac, config.mac, 6);
    ifp = reinterpret_cast<ifnet_t>(&os);
    return !g_attach_fails;
}
bool register_io_ethernet_registry(ifnet_t ifp, const uint8_t *mac) noexcept {
    std::memcpy(os.mac, mac, 6);
    ++(ifp ? os.entries : os.placeholders);
    return true;
}
void update_registry_link(bool, uint32_t) noexcept {}
void update_registry_mac(const uint8_t *) noexcept {}
} // namespace malum::rk3588_eth

namespace {

/* As the vendor U-Boot leaves the clocks: CPLL at 1500 MHz. The PHY is a YT8531 unless a test says otherwise. */
void power_on() {
    reg(kCruPhys + 0x280) = 0x504;
    reg(kCruPhys + 0x1A0) = 250;
    reg(kCruPhys + 0x1A4) = 2 | 1 << 6;
    reg(kCruPhys + 0x1B8) = 1 << 15; /* locked */
    mac(kVersion) = 0x3051;
    mac(kHwFeature0) = 0x181173F3;
    mac(kHwFeature1) = 0x111E01E8;
    g_phy.regs[kPhyId1] = 0x4F51;
    g_phy.regs[kPhyId2] = 0xE91B;
    g_phy.ext[0xA001] = 0x8120;
    g_phy.ext[0xA003] = 0x00F1;
}

/* Registers whose upper half authorises changes of the lower half. */
struct MaskedRegs {
    uint16_t *at;
    void wr32(uint32_t offset, uint32_t value) const {
        const uint32_t mask = value >> 16;
        at[offset / 4] = static_cast<uint16_t>((at[offset / 4] & ~mask) | (value & mask));
    }
};

void check_rgmii() {
    for (uint16_t before : {0x0000, 0xFFFF}) {
        std::vector<uint16_t> sys(0x400, before), php(0x400, before);
        const MaskedRegs sys_grf{sys.data()}, php_grf{php.data()};
        auto rest_kept = [&](uint16_t now, uint32_t ours) { return ((now ^ before) & ~ours & 0xFFFF) == 0; };
        select_rgmii(sys_grf, php_grf, 66);
        const uint16_t &interface = php[0x08 / 4], &clock = php[0x70 / 4];
        const uint16_t &enable = sys[0x31C / 4], &length = sys[0x324 / 4];
        CHECK((interface >> 9 & 7) == 1 && rest_kept(interface, 7 << 9));
        CHECK((clock >> 9 & 1) == 1 && (clock >> 5 & 1) == 0);
        CHECK((enable >> 4 & 3) == 1 && rest_kept(enable, 3 << 4)); /* transmit on, receive off */
        CHECK((length & 0xFF) == 66 && rest_kept(length, 0xFF));
        set_tx_clock(php_grf, 10);
        CHECK((clock >> 7 & 3) == 2);
        set_tx_clock(php_grf, 100);
        CHECK((clock >> 7 & 3) == 3);
        set_tx_clock(php_grf, 1000);
        CHECK((clock >> 7 & 3) < 2);
        CHECK((clock >> 9 & 1) == 1 && (clock >> 5 & 1) == 0 && rest_kept(clock, 1 << 9 | 3 << 7 | 1 << 5));
    }
}

void check_link_and_delay() {
    constexpr uint32_t kUp = 1 << 11 | 1 << 10;
    CHECK((decode_link(2 << 14 | 1 << 13 | kUp) == Link{true, 1000, true}));
    CHECK((decode_link(1 << 14 | kUp) == Link{true, 100, false}));
    CHECK((decode_link(1 << 13 | kUp | 7 << 7) == Link{true, 10, true})); /* bits 9:7 are reserved */
    /* the reserved speed, not resolved, no link now */
    for (uint32_t none : {3u << 14 | kUp, 2u << 14 | 1u << 10, 2u << 14 | 1u << 11, 0u, 0xFFFFu})
        CHECK(decode_link(none) == Link{});

    uint32_t delay = 99;
    const uint8_t given[] = {0, 0, 0, 66, 0}, zero[4] = {}, most[] = {0, 0, 0, 112};
    const uint8_t over[] = {0, 0, 0, 113}, high[] = {0, 0, 1, 66};
    CHECK(choose_tx_delay(given, 4, delay) && delay == 66);
    CHECK(choose_tx_delay(zero, 4, delay) && delay == 0 && choose_tx_delay(most, 4, delay) && delay == 112);
    CHECK(!choose_tx_delay(nullptr, 0, delay) && delay == 0);
    CHECK(!choose_tx_delay(over, 4, delay) && delay == 0 && !choose_tx_delay(high, 4, delay) && delay == 0);
    CHECK(!choose_tx_delay(given, 3, delay) && delay == 0 && !choose_tx_delay(given, 5, delay) && delay == 0);
}

void check_pure_parts() {
    check_rgmii();
    check_link_and_delay();
    uint32_t n = 0;
    constexpr uint32_t kWhole = kRdes3Fd | kRdes3Ld;
    CHECK(decode_rx(0, kWhole | 64, false, n) == Rx::kFrame && n == 60);
    CHECK(decode_rx(0, kWhole | 1522, false, n) == Rx::kFrame && n == 1518);
    CHECK(decode_rx(0, kWhole | 18, false, n) == Rx::kFrame && n == 14);
    CHECK(decode_rx(0, kRdes3Own | kWhole | 64, false, n) == Rx::kNone && n == 0);
    for (uint32_t des3 : {kRdes3Ctxt | kWhole | 64, kRdes3Es | kWhole | 64, kRdes3Fd | 64, kRdes3Ld | 64,
                          kWhole | 17, kWhole, kWhole | 1523, kWhole | 0x7FFF})
        CHECK(decode_rx(0, des3, false, n) == Rx::kBad && n == 0);
    /* Not for us, which only counts when des3 says that des2 is valid, and not in promiscuous mode. */
    CHECK(decode_rx(kRdes2Daf, kRdes3Rs2v | kWhole | 64, false, n) == Rx::kBad);
    CHECK(decode_rx(kRdes2Daf, kRdes3Rs2v | kWhole | 64, true, n) == Rx::kFrame);
    CHECK(decode_rx(kRdes2Daf, kWhole | 64, false, n) == Rx::kFrame);

    /* 16 KiB to send and 32 KiB to receive, in blocks of 256 bytes less one. */
    CHECK(decode_mtl_tqs(0x1E8) == 63 && decode_mtl_rqs(0x1E8) == 127);
    CHECK(decode_mtl_tqs(~0u) <= 63 && decode_mtl_rqs(~0u) <= 127);

    constexpr uint32_t kLock = 1 << 15;
    CHECK(decode_cpll_hz(250, 2 | 1 << 6, 0, kLock, 0x504) == 1'500'000'000);
    CHECK(decode_cpll_hz(250, 2 | 1 << 6, 0, kLock, 0x404) == 0); /* not on its PLL */
    CHECK(decode_cpll_hz(250, 2 | 1 << 6, 0, 0, 0x504) == 0);     /* not locked */
    CHECK(decode_cpll_hz(0, 2, 0, kLock, 0x504) == 0 && decode_cpll_hz(250, 0, 0, kLock, 0x504) == 0);
    CHECK(choose_gmac_125m_div(1'500'000'000, n) && n == 11);
    CHECK(!choose_gmac_125m_div(1'506'000'000, n) && !choose_gmac_125m_div(0, n));

    uint8_t a[6], b[6];
    const uint8_t good[6] = {2, 1, 1, 1, 1, 1}, empty[6] = {}, group[6] = {3, 1, 1, 1, 1, 1};
    const uint8_t serial[] = "0123456789abcdef", other[] = "0123456789abcdee", zeros[] = "0000000000000000";
    CHECK(choose_mac(good, 6, serial, 17, a) == MacSource::kFirmware && std::memcmp(a, good, 6) == 0);
    for (const uint8_t *bad : {empty, group, static_cast<const uint8_t *>(nullptr)}) {
        CHECK(choose_mac(bad, bad ? 6 : 0, serial, 17, a) == MacSource::kSerial && (a[0] & 3) == 2);
        CHECK(choose_mac(bad, bad ? 6 : 0, other, 17, b) == MacSource::kSerial && std::memcmp(a, b, 6) != 0);
    }
    CHECK(choose_mac(good, 5, serial, 16, b) == MacSource::kSerial && std::memcmp(a, b, 6) == 0);
    CHECK(choose_mac(empty, 6, zeros, 17, a) == MacSource::kNone &&
          choose_mac(empty, 6, serial, 7, b) == MacSource::kNone);
    CHECK(choose_mac(empty, 6, nullptr, 0, b) == MacSource::kNone && std::memcmp(a, empty, 6) == 0 &&
          std::memcmp(b, empty, 6) == 0);
}

/* Each of them must leave the boot going, without en0. */
void check_no_ethernet(const char *mode) {
    power_on();
    const std::string which = mode;
    const char *why = "";
    if (which == "no-tx-delay") {
        g_tree = device_tree(kTreeAddress, kTreeSerial, {});
        why = "no valid /ethernet@fe1c0000 tx_delay";
    }
    if (which == "no-mac-addr") {
        g_tree = device_tree({}, "", {0, 0, 0, 66});
        why = "neither /ethernet@fe1c0000 mac-address nor serial-number";
    }
    if (which == "no-tree") {
        g_tree.assign(40, 0); /* what the loader leaves when U-Boot has passed none */
        why = "no valid /ethernet@fe1c0000 tx_delay";
    }
    if (which == "no-clock") reg(kCruPhys + 0x280) = 0x404, why = "CPLL is not running";
    if (which == "no-mac") mac(kVersion) = ~0u, why = "does not look like a DWC GMAC";
    if (which == "no-phy") g_phy.regs[2] = g_phy.regs[3] = 0xFFFF, why = "no PHY at MDIO address 1";
    if (which == "other-phy") g_phy.regs[3] = 0xE91A, why = "not a YT8531";
    if (which == "no-mdio") g_phy.answers = false, why = "MDIO does not answer";
    if (which == "worker") {
        g_failure = which;
        CHECK(!rk3588_gmac::register_ethernet() && logged("cannot start its thread") && !os.worker);
        CHECK(reg(kCruPhys + kCruSoftrstCon32) == 0x08000800u && (mac(kMacConfig) & 3u) == 0);
        CHECK(g_prepared == 0 && g_allocated == 0);
        return;
    }
    if (which == "no-ifnet") {
        g_attach_fails = true;
        why = "cannot attach en0";
    }
    if (which == "prepare" || which == "segment" || which == "high" || which == "cache") {
        g_failure = which;
        why = "no DMA memory below 4 GiB";
    }
    CHECK(!rk3588_gmac::register_ethernet() && logged(why) && os.entries == 0);
    if (g_attach_fails && os.worker) {
        CHECK(reg(kCruPhys + kCruSoftrstCon32) == 0x08000800u && (mac(kMacConfig) & 3u) == 0);
        os.worker(nullptr); // aborted before touching reclaimed state
        CHECK(g_thread_exits == 1);
    } else
        CHECK(!os.worker);
    CHECK(g_prepared == 0 && g_allocated == 0);
    CHECK(g_now_us < 1'500'000);
    if (which == "no-clock" || which == "no-tx-delay" || which == "no-mac-addr" || which == "no-tree")
        CHECK(mac(kMacMdioAddr) == 0 && reg(kCruPhys + kCruGateCon32) == 0);
}

void at(uint64_t us, std::function<void()> f) {
    static uint64_t time = 2'000'000;
    g_events.emplace_back(time += us, std::move(f));
}

void check_media() {
    using namespace rk3588_eth;
    for (unsigned long cmd :
         {0xC0286938ul, 0xC02C6938ul, 0xC0306938ul, 0xC0286948ul, 0xC02C6948ul, 0xC0306948ul}) {
        const size_t size = (cmd >> 16) & 0xff;
        const size_t width = size == 40 ? 4 : 8;
        Bytes request(size);
        auto query = [&](int count, uint64_t user, int expected) {
            std::memcpy(request.data() + 32, &count, 4);
            std::memcpy(request.data() + size - width, &user, width);
            g_media = -1;
            CHECK(os.config.ioctl(nullptr, cmd, request.data()) == expected);
            std::memcpy(&count, request.data() + 32, 4);
            return count;
        };
        g_user = width == 4 ? 0xf1234000u : 0x1234f1234000ULL;
        CHECK(query(0, 0, 0) == 1 && g_media == -1);
        CHECK(query(1, g_user, 0) == 1 && g_media == (kIfmEther | kIfmAuto));
        CHECK(query(100, g_user, 0) == 1 && g_media == kIfmEther);
        query(-1, g_user, 22);
        query(1, g_user + 4, 14);
    }
}

/* The transmit clock's field in the last word written, which has to authorise it. */
uint32_t tx_clock_field() {
    const uint32_t word = reg(kPhpGrfPhys + kPhpClkCon1);
    CHECK((word >> 23 & 3) == 3);
    return word >> 7 & 3;
}

void check_driver() {
    using namespace rk3588_eth;
    power_on();
    const auto phy_delays = g_phy.ext;
    plug(0, false, false);
    CHECK(rk3588_gmac::register_ethernet() && os.worker && hw.mdio_early == 0 && os.entries == 1);
    CHECK(logged("MAC 02:11:22:33:44:55 from U-Boot") && logged("PHY id 4f51e91b"));
    CHECK((reg(kSysGrfPhys + kSysDelayLength) & 0xFF) == 66u && g_phy.ext == phy_delays);
    CHECK(logged("transmit delay 66 from the device tree"));
    CHECK(reg(kCruPhys + kCruClkselCon83) == 0xFF008B00u && reg(kCruPhys + kCruSoftrstCon32) == 0x08000000u);
    CHECK(reg(kGpio3Phys) == 0x04000400u && reg(kGpio3Phys + 8) == 0x04000400u);
    CHECK(g_phy.regs[kPhyGbcr] == 0x200 && g_phy.regs[kPhyAnar] == 0x1E1 && g_phy.regs[kPhyBmcr] == 0x1200);

    check_media();
    int media[8] = {};
    media[4] = kIfmEther;
    CHECK(os.config.ioctl(nullptr, kSiocSifMedia, media) == 0);
    media[4] |= kIfm100Tx;
    CHECK(os.config.ioctl(nullptr, kSiocSifMedia, media) == 45);
    /* Without a cable or before `ifconfig up` the MAC stays off. */
    at(0, [] {
        CHECK(send(frame(60, 1)) == 50 && hw.resets == 0);
        plug(1000, true);
    });
    at(1'000'000, [] {
        CHECK(logged("en0 link up: 1000 Mbps full-duplex") && os.link_events == std::vector<uint32_t>{13});
        CHECK(os.baudrate == 1'000'000'000 && hw.resets == 0 && send(frame(60, 1)) == 50);
        set_flags(kIffUp);
    });
    at(20'000, [] {
        CHECK(hw.resets == 1 && mac(kMacConfig) == (kMacDm | 3u));
        CHECK(tx_clock_field() < 2 && mac(kDmaSysBusMode) == 0x0001100Fu);
        CHECK(mac(kDmaCh0TxListAddr) == kArenaPhys && mac(kDmaCh0RxListAddr) == kArenaPhys + kRxRingOffset);
        CHECK(mac(kDmaCh0RxControl) == (16u << 16 | 4096u | 1u) && mac(kDmaCh0IntrEnable) == 0);
        CHECK(mac(kMacAddr0Low) == 0x33221102u && mac(kMacAddr0High) == 0x80005544u &&
              mac(kMacPacketFilter) == 0x10u);
        /* Sizes at and past the limits. */
        os.tx_ok = os.tx_errors = 0;
        CHECK(send(frame(14, 1)) == 0 && send(frame(1518, 2)) == 0 && send(frame(13, 3)) == 22 &&
              send(frame(1519, 4)) == 22);
        CHECK(os.tx_ok == 2 && os.tx_errors == 2);
        for (uint32_t i = 0; i < 700; ++i) {
            CHECK(send(frame(60 + i, static_cast<uint8_t>(i))) == 0);
            if (i % 200 == 0) pass(10);
        }
    });
    at(20'000, [] {
        CHECK(hw.sent.size() == 702 && hw.sent[0] == frame(14, 1) && hw.sent[1] == frame(1518, 2));
        for (uint32_t i = 0; i < 700 && i + 2 < hw.sent.size(); ++i)
            CHECK(hw.sent[i + 2] == frame(60 + i, static_cast<uint8_t>(i)));
        /* A mixed batch, then a batch with no deliverable frame. */
        arrive(frame(60, 9), kRdes3Fd | kRdes3Ld | kRdes3Es);
        arrive(frame(60, 9), kRdes3Fd);
        arrive(frame(60, 9), kRdes3Ld);
        arrive(frame(60, 9), kRdes3Fd | kRdes3Ld | kRdes3Ctxt);
        arrive(frame(2000, 9));
        arrive(frame(13, 9));
        arrive(frame(60, 9), kRdes3Fd | kRdes3Ld | kRdes3Rs2v, kRdes2Daf);
        arrive(frame(1518, 5));
    });
    at(20'000, [] {
        CHECK(os.received == std::vector<Bytes>{frame(1518, 5)} && os.rx_errors == 7 && os.rx_dropped == 0);
        os.received.clear();
        g_exhausted = true;
        arrive(frame(60, 9), kRdes3Fd | kRdes3Ld | kRdes3Es);
        arrive(frame(100, 1));
    });
    at(20'000, [] {
        CHECK(os.received.empty() && os.rx_errors == 8 && os.rx_dropped == 1);
        g_exhausted = false;
        for (uint32_t i = 0; i < 255; ++i)
            arrive(frame(60 + i, static_cast<uint8_t>(i)));
    });
    for (uint32_t round = 0; round < 4; ++round)
        at(20'000, [] {
            for (uint32_t i = 0; i < 255; ++i)
                arrive(frame(60 + i, static_cast<uint8_t>(i)));
        });
    at(20'000, [] {
        CHECK(os.received.size() == 5 * 255 && hw.overflows == 0 && os.rx_dropped == 1);
        for (uint32_t i = 0; i < os.received.size(); ++i)
            CHECK(os.received[i] == frame(60 + i % 255, static_cast<uint8_t>(i % 255)));
        for (uint32_t i = 0; i < 300; ++i) /* more than fits: lost, but the ring goes on */
            arrive(frame(60, 1));
    });
    at(20'000, [] {
        CHECK(os.received.size() == 6 * 255 && hw.overflows == 45);
        os.received.clear();
        arrive(frame(99, 1));
        hw.tx_errors = true;
        os.tx_errors = 0;
        CHECK(send(frame(60, 1)) == 0);
    });
    at(20'000, [] {
        CHECK(os.received.size() == 1 && os.tx_errors == 1);
        hw.tx_errors = false;
        IfMediaReq64 media{};
        CHECK(os.config.ioctl(nullptr, kSiocGifMedia64, &media) == 0 && media.ifm_status == 3);
        CHECK(media.ifm_active == (kIfmEther | kIfm1000T | kIfmFdx));
        IfReqMtu mtu{{}, 1501};
        CHECK(os.config.ioctl(nullptr, kSiocSifMtu, &mtu) == 22);
        IfReqLladdr address{{}, 8, 18, {3, 1, 2, 3, 4, 5}};
        CHECK(os.config.ioctl(nullptr, kSiocSifLladdr, &address) == 22 && mac(kMacAddr0Low) == 0x33221102u);
        address.sa_data[0] = 2;
        CHECK(os.config.ioctl(nullptr, kSiocSifLladdr, &address) == 22); /* no length */
        address.sa_len = 6;
        g_failure = "lladdr"; /* macOS refuses: the MAC keeps its address */
        CHECK(os.config.ioctl(nullptr, kSiocSifLladdr, &address) == 12 && mac(kMacAddr0Low) == 0x33221102u);
        g_failure.clear();
        CHECK(os.config.ioctl(nullptr, kSiocSifLladdr, &address) == 0 && mac(kMacAddr0Low) == 0x03020102u);
        set_flags(kIffUp | kIffPromisc);
        CHECK(mac(kMacPacketFilter) == 0x80000001u);
        os.received.clear();
        arrive(frame(81, 9), kRdes3Fd | kRdes3Ld | (1u << 27), 1u << 17);
        arrive(frame(81, 8), kRdes3Fd | kRdes3Ld | kRdes3Es, 1u << 17);
        /* The transmitter stops. The sender waits a little, then the driver starts the MAC again. */
        hw.tx_stuck = true;
        for (uint32_t i = 0; i < 255; ++i)
            CHECK(send(frame(60, 1)) == 0);
        const uint64_t before = g_now_us;
        CHECK(send(frame(60, 1)) == 55 && g_now_us - before < 2000);
    });
    at(3'000'000, [] {
        CHECK(os.received == std::vector<Bytes>{frame(81, 9)});
        CHECK(logged("does not transmit (1 of 5)") && hw.resets == 2 && !logged("link down"));
        CHECK(mac(kMacPacketFilter) == 0x80000001u && mac(kMacAddr0Low) == 0x03020102u);
        hw.tx_stuck = false;
        hw.sent.clear();
        CHECK(send(frame(77, 7)) == 0);
    });
    at(20'000, [] {
        CHECK(hw.sent == std::vector<Bytes>{frame(77, 7)});
        hw.bus_error = true;
    });
    at(1'000'000, [] {
        CHECK(logged("reports a bus error (1 of 5)") && hw.resets == 3 && send(frame(60, 1)) == 0);
        hw.tx_stuck = true;
        for (unsigned i = 0; i < 100; ++i)
            CHECK(send(frame(80, 1)) == 0);
        plug(0, false, false);
    });
    at(1'000'000, [] {
        hw.tx_stuck = false;
        CHECK(logged("en0 link down") && os.link_events.back() == 12 && os.baudrate == 0 &&
              send(frame(60, 1)) == 50);
        CHECK((mac(kMacConfig) & 3u) == 0 && (mac(kDmaCh0TxControl) & 1u) == 0 &&
              (mac(kDmaCh0RxControl) & 1u) == 0);
        plug(100, false);
    });
    at(1'000'000, [] {
        CHECK(logged("en0 link up: 100 Mbps half-duplex") && hw.resets == 4);
        CHECK(mac(kMacConfig) == (3u << 14 | 1u << 10 | 3u) && tx_clock_field() == 3);
        plug(10, true);
    });
    at(1'000'000, [] {
        CHECK(logged("en0 link up: 10 Mbps full-duplex") && hw.resets == 5);
        CHECK(mac(kMacConfig) == (1u << 15 | 1u << 13 | 3u) && tx_clock_field() == 2);
        /* The reset never ends: a few tries, then macOS sees no link until an administrative restart. */
        plug(1000, true);
        hw.rx_clock = false;
        g_log.clear();
    });
    at(8'000'000, [] {
        CHECK(!logged("en0 link up"));
        CHECK(logged("reset does not end") && logged("(5 of 5)") && !logged("(6 of 5)") && hw.resets == 5);
        CHECK(os.link_events.back() == 12 && os.baudrate == 0 && send(frame(60, 1)) == 50);
        IfMediaReq64 media{};
        CHECK(os.config.ioctl(nullptr, kSiocGifMedia64, &media) == 0 && media.ifm_status == 1);
        hw.rx_clock = true;
        mac(kDmaMode) = 0;
        set_flags(0);
        set_flags(kIffUp);
    });
    at(1'000'000, [] {
        CHECK(hw.resets == 6 && os.link_events.back() == 13 && send(frame(60, 1)) == 0);
        g_phy.answers = false;
    });
    at(1'000'000, [] {
        CHECK(logged("PHY does not answer") && os.link_events.back() == 12 && send(frame(60, 1)) == 50);
        g_phy.answers = true;
    });
    at(1'000'000, [] {
        CHECK(logged("PHY answers again") && os.link_events.back() == 13 && send(frame(60, 1)) == 0);
        set_flags(0);
        CHECK(send(frame(60, 1)) == 50);
    });
    at(20'000, [] {
        CHECK(send(frame(60, 1)) == 50 && (mac(kMacConfig) & 3u) == 0 && os.link_events.back() == 13);
        set_flags(kIffUp);
    });
    at(20'000, [] {
        CHECK((mac(kMacConfig) & 3u) == 3u && (mac(kDmaCh0TxControl) & 1u) != 0 &&
              (mac(kDmaCh0RxControl) & 1u) != 0);
        rk3588_gmac::quiesce_ethernet();
        CHECK(logged("GMAC1 quiesced"));
        CHECK((mac(kMacConfig) & 3u) == 0 && (mac(kDmaCh0TxControl) & 1u) == 0 &&
              (mac(kDmaCh0RxControl) & 1u) == 0);
        CHECK(send(frame(60, 1)) == 50);
        CHECK(g_mbufs == 0);
    });
    os.worker(nullptr); /* worker exits cleanly once halting is set */
    CHECK(g_thread_exits == 1);
    CHECK((mac(kMacConfig) & 3u) == 0 && (mac(kDmaCh0TxControl) & 1u) == 0 &&
          (mac(kDmaCh0RxControl) & 1u) == 0);
}

} // namespace

int main(int argc, char **argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "pure")
        check_pure_parts();
    else if (mode == "driver")
        check_driver();
    else
        check_no_ethernet(mode.c_str());
    return g_failures != 0;
}
