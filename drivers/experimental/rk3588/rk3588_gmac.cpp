/* SPDX-License-Identifier: MIT */
/* en0 on RK3588 GMAC1 (Orange Pi 5): memory, thread and the macOS network interface around rk3588_gmac_core.hpp.
 *
 * The MAC's DMA is used with 32-bit addresses, so every frame is copied through 1 MiB of uncached memory below 4 GiB. All
 * of the kernel's memory is there for now. A thread polls the MAC. */

#include "ethernet_link.hpp"
#include "firmware_fdt.hpp"
#include "malum_platform.hpp"
#include "rk3588_eth.hpp"
#include "rk3588_gmac_core.hpp"

extern "C" malum::IOReturn kpi_IOSetProcessorCacheMode(malum::task_t task, uintptr_t address, uint64_t length,
                                                       uint32_t cache_mode);
extern "C" malum::task_t kpi_kernel_task;

namespace malum::rk3588_gmac {

using namespace rk3588_eth;

namespace {

constexpr int kErrorNetDown = 50, kErrorNoBuffers = 55, kErrorNoDevice = 19, kErrorInvalid = 22;
constexpr uint32_t kMaxFailures = 5u;
constexpr uint64_t kTransmitTimeoutUs = 2'000'000u;

void wait_us(uint32_t us) noexcept {
    if (us >= 1000u)
        kpi_IOSleep(us / 1000u);
    else
        kpi_IODelay(us);
}
using Mac = Core<MmioRegion, void (*)(uint32_t) noexcept>;

struct State {
    Mac mac;
    MmioRegion php_grf;
    /* Only the worker changes running and link, or consumes RX. The lock
     * serializes transitions with output, flag/address changes and media snapshots. */
    IOLock *lock;
    ifnet_t ifp;
    bool admin_up;
    bool promiscuous;
    bool running;
    uint8_t address[6];
    Link link;
    bool phy_silent;
    uint32_t failures;
    uint32_t generation; /* invalidate a sender sleeping across a stop */
    uint64_t sent_at_us;
    bool look_now;
    Link reported;

    /* Show physical carrier for discovery while down. Once up, require a working MAC. */
    Link public_link() const noexcept { return !admin_up || running ? link : Link{}; }
};
State *g = nullptr;
// One boot attempt. The worker touches no allocated state until attach has committed.
enum Startup : unsigned { Pending, Ready, Aborted };
unsigned g_startup = Pending;
bool g_halting = false, g_worker_gone = false;

/* kern_event_msg with net_event_data. Without it configd keeps the old address when the cable is moved. */
struct LinkEvent {
    uint32_t total_size, vendor, event_class, subclass, id, code;
    uint32_t family, unit;
    char name[16];
};
constexpr uint32_t kEventLinkOff = 12u, kEventLinkOn = 13u;

/* Consumes the reference on failure. Only a successful prepare needs a complete. */
uint64_t wire(IOBufferMemoryDescriptor *buffer, IOByteCount &length) noexcept {
    auto *md = reinterpret_cast<IOMemoryDescriptor *>(buffer);
    if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess) {
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &length, 0u);
        if (pa) return pa;
        (void)kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
    return 0u;
}
void release(IOBufferMemoryDescriptor *buffer) noexcept {
    (void)kpi_IOGeneralMemoryDescriptor_complete(reinterpret_cast<IOMemoryDescriptor *>(buffer),
                                                 kIODirectionInOut);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(buffer));
}

/* 1 MiB that the MAC can address, uncached. */
struct Arena {
    uint8_t *va;
    uint32_t phys;
    IOBufferMemoryDescriptor *buffer;
};

bool allocate_arena(Arena &arena) noexcept {
    /* Whole pages: the cache mode belongs to a page. */
    constexpr uint32_t kBytes = (kArenaBytes + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
    constexpr uint64_t k4GiB = 0x100000000ULL;
    constexpr IOOptionBits kContiguous = 0x10u;
    constexpr uint32_t kWriteCombine = 4u;
    auto *buffer =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut | kContiguous, kBytes, kHostPageSize);
    if (!buffer) return false;
    IOByteCount length = 0u;
    const uint64_t pa = wire(buffer, length);
    if (pa == 0u) return false;
    void *bytes = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buffer);
    if (bytes && length >= kBytes && pa <= k4GiB - kBytes) {
        cpu_cache_clean_inv(bytes, kBytes);
        if (kpi_IOSetProcessorCacheMode(kpi_kernel_task, reinterpret_cast<uintptr_t>(bytes), kBytes,
                                        kWriteCombine) == kIOReturnSuccess) {
            cpu_cache_clean_inv(bytes, kBytes);
            arena = {static_cast<uint8_t *>(bytes), static_cast<uint32_t>(pa), buffer};
            return true;
        }
    }
    release(buffer);
    return false;
}

struct BoardSettings {
    uint8_t address[6];
    MacSource source;
    uint32_t tx_delay;
    bool tx_delay_given;
};

/* From the copy of U-Boot's device tree that rk3588_loader.c leaves. */
BoardSettings read_settings() noexcept {
    firmware::FdtValue address, serial, tx_delay;
    MmioRegion region;
    uint8_t *copy = nullptr;
    uint32_t size = 0u;
    if (region.map(platform::kFirmwareFdtPhys, platform::kFirmwareFdtMaxBytes))
        size = __builtin_bswap32(region.rd32(4u));
    const uint32_t words = (size + 3u) / 4u;
    if (firmware::range_valid(platform::kFirmwareFdtPhys, size))
        copy = static_cast<uint8_t *>(kpi_IOMallocData(words * 4u));
    if (copy) {
        for (uint32_t i = 0u; i < words; ++i) {
            const uint32_t word = region.rd32(4u * i);
            mem_copy(copy + 4u * i, &word, 4u);
        }
        const firmware::Tree tree(copy, size);
        address = tree.get("/ethernet@fe1c0000", "mac-address");
        tx_delay = tree.get("/ethernet@fe1c0000", "tx_delay");
        serial = tree.get("", "serial-number");
    }
    BoardSettings board{};
    board.source = choose_mac(address.bytes, address.size, serial.bytes, serial.size, board.address);
    board.tx_delay_given = choose_tx_delay(tx_delay.bytes, tx_delay.size, board.tx_delay);
    if (copy) kpi_IOFreeData(copy, words * 4u);
    return board;
}

void report_link(Link l) noexcept {
    kpi_ifnet_set_baudrate(g->ifp, static_cast<uint64_t>(l.speed_mbps) * 1000000u);
    update_registry_link(l.up, l.speed_mbps);
    LinkEvent event{sizeof(LinkEvent), 1u, 1u,  2u, 0u, l.up ? kEventLinkOn : kEventLinkOff,
                    kIfnetFamilyEther, 0u, "en"};
    (void)kpi_ifnet_event(g->ifp, &event);
    if (l.up)
        klog("[RK3588-ETH] en0 link up: %u Mbps %s-duplex\n", l.speed_mbps, l.full_duplex ? "full" : "half");
    else
        klog("[RK3588-ETH] en0 link down\n");
}

/* MDIO can sleep. Only the worker touches it. Recheck admin state under the
 * lock before starting DMA, and publish a coherent link after releasing it. */
void look_after() noexcept {
    Link link;
    const bool silent = !g->mac.read_link(link);
    if (silent != g->phy_silent) klog("[RK3588-ETH] PHY %s\n", silent ? "does not answer" : "answers again");
    g->phy_silent = silent;

    kpi_IOLockLock(g->lock);
    const bool halting = __atomic_load_n(&g_halting, __ATOMIC_ACQUIRE);
    const Link before = g->reported;
    const bool changed = !(link == g->link);
    const char *failure = nullptr;
    if (changed) {
        g->link = link;
        g->failures = 0u;
    } else if (g->running && g->admin_up && !halting) {
        if (g->mac.bus_error())
            failure = "reports a bus error";
        else if (g->mac.tx_queued() && now_usec() - g->sent_at_us >= kTransmitTimeoutUs)
            failure = "does not transmit";
        if (failure)
            ++g->failures;
        else if (!g->mac.tx_queued())
            g->failures = 0u;
    }
    if (g->running && (halting || changed || failure || !g->admin_up)) {
        g->mac.stop();
        g->running = false;
        ++g->generation;
    }
    if (!halting && !g->running && g->admin_up && link.up && g->failures < kMaxFailures) {
        set_tx_clock(g->php_grf, link.speed_mbps);
        /* Reset is bounded to 100 ms. No sender may reuse a descriptor until it completes. */
        g->running = g->mac.start(g->address, g->promiscuous, link);
        if (!g->running) {
            failure = "reset does not end, no receive clock from the PHY?";
            ++g->failures;
        }
    }
    const Link after = g->public_link();
    g->reported = after;
    const uint32_t failures = g->failures;
    kpi_IOLockUnlock(g->lock);
    if (failure) klog("[RK3588-ETH] GMAC1 %s (%u of %u)\n", failure, failures, kMaxFailures);
    if (!(before == after)) report_link(after);
}

uint32_t receive(bool promiscuous) noexcept {
    mbuf_t head = nullptr, tail = nullptr;
    ifnet_stat_increment_param stats{};
    uint32_t n = 0u;
    for (; n < kRing; ++n) {
        const uint8_t *frame = nullptr;
        uint32_t length = 0u;
        const Mac::Rx kind = g->mac.rx_peek(frame, length, promiscuous);
        if (kind == Mac::Rx::kNone) break;
        mbuf_t m = nullptr;
        unsigned int chunks = 1u;
        if (kind == Mac::Rx::kBad) {
            ++stats.errors_in;
        } else if (kpi_mbuf_allocpacket(kMbufDontWait, kBuffer, &chunks, &m) != 0 || !m) {
            m = nullptr;
            ++stats.dropped;
        } else {
            constexpr uint32_t kAlignIp = 2u; /* puts the IP header behind the 14 bytes on a multiple of 4 */
            auto *data = static_cast<uint8_t *>(kpi_mbuf_data(m)) + kAlignIp;
            ram_copy(data, frame, length);
            kpi_mbuf_pkthdr_setheader(m, data);
            kpi_mbuf_setdata(m, data + kHeader, length - kHeader);
            kpi_mbuf_pkthdr_setlen(m, length - kHeader);
            kpi_mbuf_pkthdr_setrcvif(m, g->ifp);
            kpi_mbuf_setnextpkt(m, nullptr);
            kpi_bpf_tap_in(g->ifp, kDltEn10mb, m, data, kHeader);
            if (tail)
                kpi_mbuf_setnextpkt(tail, m);
            else
                head = m;
            tail = m;
            ++stats.packets_in;
            stats.bytes_in += length;
        }
        g->mac.rx_release();
    }
    if (n != 0u) g->mac.rx_resume();
    if (head)
        kpi_ifnet_input_extended(g->ifp, head, tail, &stats);
    else if (n)
        kpi_ifnet_stat_increment(g->ifp, &stats);
    return n;
}

/* The caller holds the lock. */
uint32_t reclaim(uint32_t &errors) noexcept {
    const uint32_t done = g->mac.tx_reclaim(errors);
    if (done != 0u) {
        g->sent_at_us = now_usec();
        if (!errors) g->failures = 0u;
    }
    return done;
}

errno_t output(ifnet_t ifp, mbuf_t m) noexcept {
    if (!m) return 0;
    const size_t length = kpi_mbuf_pkthdr_len(m);
    errno_t error = 0;
    if (length < kHeader || length > kMaxFrame) error = kErrorInvalid;
    if (error == 0) kpi_bpf_tap_out(ifp, kDltEn10mb, m, nullptr, 0u);

    kpi_IOLockLock(g->lock);
    uint32_t errors = 0;
    const uint32_t generation = g->generation;
    if (error == 0 && (!g->running || !g->admin_up)) error = kErrorNetDown;
    if (error == 0) {
        uint8_t *buffer = g->mac.tx_buffer();
        /* A full ring holds 3 ms of traffic at 1 Gbit/s. TCP slows down a lot after an error, so wait a little. */
        for (uint32_t i = 0u; !buffer && g->running && i < 250u; ++i) {
            if (reclaim(errors) == 0u) {
                kpi_IOLockUnlock(g->lock);
                kpi_IODelay(2u);
                kpi_IOLockLock(g->lock);
            }
            if (!g->admin_up || !g->running || generation != g->generation) {
                error = kErrorNetDown;
                break;
            }
            buffer = g->mac.tx_buffer();
        }
        if (!buffer) {
            if (!error) error = kErrorNoBuffers;
        } else if (kpi_mbuf_copydata(m, 0u, length, buffer) != 0)
            error = kErrorInvalid;
        else {
            if (g->mac.tx_queued() == 0u) g->sent_at_us = now_usec();
            if (!g->mac.tx_send(static_cast<uint32_t>(length))) error = kErrorNoBuffers;
        }
    }
    kpi_IOLockUnlock(g->lock);
    kpi_mbuf_freem(m);
    kpi_ifnet_stat_increment_out(ifp, error ? 0u : 1u, error ? 0u : static_cast<uint32_t>(length),
                                 errors + (error ? 1u : 0u));
    return error;
}

errno_t ioctl(ifnet_t ifp, unsigned long command, void *data) noexcept {
    if (!g) return kErrorNoDevice;
    switch (command) {
    case kSiocSifFlags: {
        const uint16_t flags = kpi_ifnet_flags(ifp);
        kpi_IOLockLock(g->lock);
        if (!g->admin_up && (flags & kIffUp)) g->failures = 0u;
        g->admin_up = (flags & kIffUp) != 0u;
        g->promiscuous = (flags & kIffPromisc) != 0u;
        if (g->running) g->mac.set_filter(g->promiscuous);
        kpi_IOLockUnlock(g->lock);
        kpi_ifnet_set_flags(ifp, (flags & kIffUp) ? kIffRunning : 0u, kIffRunning);
        __atomic_store_n(&g->look_now, true, __ATOMIC_RELEASE);
        return 0;
    }
    case kSiocAddMulti:
    case kSiocDelMulti:
        return 0; /* the MAC passes on all multicast frames, macOS sorts them */
    case kSiocSifMtu: {
        if (!data) return kErrorInvalid;
        const int mtu = static_cast<const IfReqMtu *>(data)->ifr_mtu;
        if (mtu < 68 || mtu > 1500) return kErrorInvalid;
        return kpi_ifnet_set_mtu(ifp, static_cast<uint32_t>(mtu));
    }
    case kSiocSifLladdr: {
        if (!data) return kErrorInvalid;
        const auto *request = static_cast<const IfReqLladdr *>(data);
        if (request->sa_len != 6u || !is_valid_unicast_mac(request->sa_data)) return kErrorInvalid;
        if (const errno_t error = kpi_ifnet_set_lladdr(ifp, request->sa_data, 6u)) return error;
        kpi_IOLockLock(g->lock);
        mem_copy(g->address, request->sa_data, 6u);
        if (g->running) g->mac.set_address(g->address);
        kpi_IOLockUnlock(g->lock);
        update_registry_mac(request->sa_data);
        return 0;
    }
    case kSiocSifMedia:
        return set_media(data);
    case kSiocGifMedia:
    case kSiocGifXMedia:
    case kSiocGifMedia64:
    case kSiocGifMedia32:
    case kSiocGifXMedia32:
    case kSiocGifXMedia64: {
        kpi_IOLockLock(g->lock);
        const Link l = g->public_link();
        kpi_IOLockUnlock(g->lock);
        return fill_media(command, data, l.up, l.speed_mbps, l.full_duplex, false);
    }
    default:
        return kpi_ether_ioctl(ifp, static_cast<uint32_t>(command), data);
    }
}

void worker(void *) {
    const int kr = make_current_thread_realtime(2000u, 500u);
    if (kr != 0) klog("[RK3588-ETH] real-time policy failed (%d), en0 may be slow under load\n", kr);
    uint64_t looked = 0u;
    for (;;) {
        const unsigned startup = __atomic_load_n(&g_startup, __ATOMIC_ACQUIRE);
        if (startup == Aborted) break;
        if (startup == Pending) {
            kpi_IOSleep(1u);
            continue;
        }
        uint32_t errors = 0u;
        bool rx_ready = false, promiscuous = false, link_up = false;
        kpi_IOLockLock(g->lock);
        const bool halting = __atomic_load_n(&g_halting, __ATOMIC_ACQUIRE);
        if (!halting && g->running) {
            rx_ready = g->admin_up;
            promiscuous = g->promiscuous;
            (void)reclaim(errors);
        }
        link_up = g->link.up;
        kpi_IOLockUnlock(g->lock);
        if (halting) {
            __atomic_store_n(&g_worker_gone, true, __ATOMIC_RELEASE);
            break;
        }
        if (errors) kpi_ifnet_stat_increment_out(g->ifp, 0u, 0u, errors);
        if (rx_ready) (void)receive(promiscuous);
        const uint64_t now = now_usec();
        if (now - looked >= link::poll_interval_us(link_up) ||
            __atomic_exchange_n(&g->look_now, false, __ATOMIC_ACQ_REL)) {
            look_after();
            looked = now_usec();
        }
        /* Always, however much there is to do: with one core nobody else would run. The ring holds 3 ms of full frames at
         * 1 Gbit/s; of more than 255 small ones in 1 ms the rest is lost. */
        kpi_IOSleep(1u);
    }
    kpi_IOExitThread();
}

} // namespace

/* Boot thread only. The caller has checked the power domain. */
bool register_ethernet() noexcept {
    if (g) return true;
    if (__atomic_load_n(&g_startup, __ATOMIC_ACQUIRE) == Aborted) return false;
    const auto off = [](const char *why) noexcept {
        klog("[RK3588-ETH] GMAC1 not usable: %s\n", why);
        return false;
    };
    const BoardSettings board = read_settings();
    if (!board.tx_delay_given) return off("firmware device tree has no valid /ethernet@fe1c0000 tx_delay");
    if (board.source == MacSource::kNone)
        return off("firmware device tree has neither /ethernet@fe1c0000 mac-address nor serial-number");

    MmioRegion regs, cru, sys_grf, php_grf, bus_ioc, vccio_ioc, gpio3;
    if (!regs.map(kMacPhys, kMacSize) || !cru.map(kCruPhys, 0x1000u) || !sys_grf.map(kSysGrfPhys, 0x1000u) ||
        !php_grf.map(kPhpGrfPhys, 0x1000u) || !bus_ioc.map(kBusIocPhys, 0x1000u) ||
        !vccio_ioc.map(kVccio35IocPhys, 0x1000u) || !gpio3.map(kGpio3Phys, 0x1000u))
        return off("cannot map its registers");
    klog("[RK3588-ETH] transmit delay %u from the device tree\n", board.tx_delay);
    if (const char *why = start_clocks(cru, sys_grf, php_grf, bus_ioc, vccio_ioc, board.tx_delay, wait_us))
        return off(why);
    const uint32_t version = regs.rd32(kVersion), feature0 = regs.rd32(kHwFeature0),
                   feature1 = regs.rd32(kHwFeature1);
    klog("[RK3588-ETH] GMAC1 version %08x features %08x %08x\n", version, feature0, feature1);
    if (version == 0u || version == 0xFFFFFFFFu || (feature0 & 2u) == 0u)
        return off("it does not look like a DWC GMAC");
    reset_phy(cru, bus_ioc, gpio3, wait_us);

    Mac mac(regs, wait_us);
    uint32_t phy_id = 0u;
    const char *why = mac.start_phy(phy_id);
    klog("[RK3588-ETH] PHY id %08x\n", phy_id);
    if (why) return off(why);

    Arena arena{};
    auto *state = static_cast<State *>(kpi_IOMallocData(sizeof(State)));
    if (!state) {
        mac.stop();
        return off("out of memory");
    }
    IOLock *lock = kpi_IOLockAlloc();
    if (!lock || !allocate_arena(arena)) {
        mac.stop();
        if (lock) kpi_IOLockFree(lock);
        kpi_IOFreeData(state, sizeof(State));
        return off("no DMA memory below 4 GiB");
    }
    mac.use_memory(arena.va, arena.phys);
    *state = State{mac, php_grf, lock, nullptr, false, false, false, {}, {}, false, 0u, 0u, 0u, false, {}};
    mem_copy(state->address, board.address, sizeof(state->address));
    g = state;
    const Interface en0{"rk3588-gmac-en0", g, output, ioctl, g->address, 1500u, 0u};
    const bool started = kpi_IOCreateThread(worker, nullptr) != nullptr;
    if (!started || !attach_en0(en0, g->ifp)) {
        __atomic_store_n(&g_startup, Aborted, __ATOMIC_RELEASE);
        state->mac.stop();
        hold_in_reset(cru); /* before its memory goes */
        wait_us(10u);
        g = nullptr;
        release(arena.buffer);
        kpi_IOLockFree(lock);
        kpi_IOFreeData(state, sizeof(State));
        return off(started ? "cannot attach en0" : "cannot start its thread");
    }
    if (!register_io_ethernet_registry(g->ifp, g->address))
        klog("[RK3588-ETH] en0 is not in the IORegistry: no DHCP, set its address by hand\n");
    __atomic_store_n(&g_startup, Ready, __ATOMIC_RELEASE);

    const uint8_t *a = g->address;
    klog("[RK3588-ETH] en0 is GMAC1, MAC %02x:%02x:%02x:%02x:%02x:%02x from %s, buffers at %#x\n", a[0], a[1],
         a[2], a[3], a[4], a[5],
         board.source == MacSource::kFirmware ? "U-Boot" : "the board's serial number (locally administered)",
         arena.phys);
    return true;
}

void quiesce_ethernet() noexcept {
    __atomic_store_n(&g_halting, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&g_startup, __ATOMIC_ACQUIRE) != Ready) return;
    /* The worker uses the rings without the lock. It wakes up every millisecond, and starting the MAC takes 100 at most. */
    for (uint32_t i = 0u; i < 200u && !__atomic_load_n(&g_worker_gone, __ATOMIC_ACQUIRE); ++i)
        kpi_IOSleep(1u);
    kpi_IOLockLock(g->lock);
    g->admin_up = false;
    g->mac.stop();
    g->running = false;
    ++g->generation;
    kpi_IOLockUnlock(g->lock);
    wait_us(100u);
    klog("[RK3588-ETH] GMAC1 quiesced\n");
}

} // namespace malum::rk3588_gmac
