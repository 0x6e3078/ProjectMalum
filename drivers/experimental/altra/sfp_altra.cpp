// SPDX-License-Identifier: MIT
/* The two SFP28 ports of a Broadcom BCM57414 as the BSD interfaces bnxt0 and bnxt1. bnxt.hpp drives the hardware; this file finds the
 * ports, moves frames between them and XNU's network stack, and polls. The interface functions and the values they take follow
 * drivers/rp1/eth_rp1_macb.cpp. sfp_list_altra.cpp lists the ports for System Settings and configd, which asks for their addresses.
 *
 * Only if the device tree names the ports (altra_machine.py --sfp). The boot-arg malum_sfp=0 leaves them alone;
 * malum_sfp_join=0 passes every received TCP frame on by itself, and malum_sfp_send=0 sends without a thread of its own. */

#include "bnxt.hpp"
#include "malum_platform.hpp"
#include "pci_altra.hpp"
#include "sfp_altra.hpp"
#include "sfp_list_altra.hpp"
#include "tcp_join.hpp"
#include "vma2_kpi.hpp"

using namespace malum;

namespace {

constexpr uint32_t kPorts = 2u;

/* "malum-altra-sfp" in the device tree's /defaults, from altra_boot_data.py */
struct Place {
    uint64_t ecam, smmu;
    uint64_t root_port, root_port_id; /* functions are offsets in `ecam` */
    uint64_t count;
    struct {
        uint64_t function, regs, bells; /* BAR 0 and BAR 2 */
    } ports[kPorts];
};
static_assert(sizeof(Place) == 88u);

struct Io {
    MmioRegion regs, bells;
    uint32_t cmd_rd(uint32_t at) const { return regs.rd32(at); }
    void cmd(uint32_t at, uint32_t value) const { regs.wr32(at, value); }
    void bell(uint32_t at, uint32_t value) const { bells.wr32(at, value); }
    void sleep_ms(uint32_t ms) const { kpi_IOSleep(ms); }
    void delay_us(uint32_t us) const { udelay(us); }
};

struct Outgoing {
    mbuf_t m;
    uint32_t length, large, mss;
};

struct Port {
    bnxt::Nic<Io>
        nic; /* receive() in poll(), start(), link() and listen() in run(), reserve() and send() under lock */
    IOLock *lock;
    ifnet_t ifp;
    uint32_t unit;
    bnxt::Link link;
    bool up, promiscuous, dead; /* what the stack wants; dead: the card has failed, for good */
    uint32_t sends, tx_full, no_mbuf;
    /* From the stack to send_queued(). queue_lock guards these, and is never held together with lock. */
    IOLock *queue_lock;
    Outgoing *queue;
    uint32_t put, got, queued_bytes;
    bool threaded; /* send_queued() takes the frames; else the stack's threads send them themselves */
    sfp_altra::ListedPort *listed;      /* nullptr until list() is done */
    uint32_t errors_told, no_mbuf_told; /* what the stack's counters have */
    tcp_join::Batch batch;              /* receive()'s */
};

constexpr uint64_t kBusyUs = 1000u; /* after a frame, poll without sleeping for this long */
constexpr uint32_t kRxBudget = 128u;
constexpr uint32_t kGatherUs = 12u; /* between polls when frames come in numbers: 10 full ones at 10 Gbit/s */
static_assert(tcp_join::kFrames >= bnxt::kRxHeld);
constexpr uint32_t kQueue = 1024u, kQueueBytes = 4u << 20; /* frames, and their bytes: 3 ms at 10 Gbit/s */
constexpr uint32_t kManySends = 16u;             /* in about 1 ms: worth a thread that doesn't sleep */
constexpr uint32_t kNoWiredInterrupt = 1u << 10; /* in the PCI command register */

uint32_t g_join = 1u, g_send = 1u;

/* XNU: sys/sockio.h, net/if.h, net/if_media.h, net/kpi_interface.h, net/kpi_mbuf.h, net/net_kev.h, sys/kern_event.h */
constexpr uint32_t kEther = 6u, kFamilyEthernet = 2u, kDltEthernet = 1u, kInet = 2u, kInet6 = 30u;
constexpr uint16_t kUp = 0x1u, kBroadcast = 0x2u, kRunning = 0x40u, kPromiscuous = 0x100u, kSimplex = 0x800u;
constexpr uint16_t kMulticast = 0x8000u;
constexpr unsigned long kSetFlags = 0x80206910ul, kAddMulticast = 0x80206931ul, kDelMulticast = 0x80206932ul;
constexpr unsigned long kSetMtu = 0x80206934ul, kGetMedia32 = 0xC0286938ul, kGetMedia64 = 0xC0306938ul;
constexpr unsigned long kGetXMedia32 = 0xC0286948ul, kGetXMedia64 = 0xC0306948ul;
constexpr unsigned long kGetMedia = 0xC02C6938ul, kGetXMedia = 0xC02C6948ul;
constexpr errno_t kEinval = 22, kEnobufs = 55;
constexpr int kMediaEther = 0x20, kMediaFull = 0x100000, kMediaValid = 1, kMediaActive = 2;
constexpr uint32_t kOffloadSums =
    0x1u | 0x2u | 0x4u | 0x20u | 0x40u;                       /* IPv4, then TCP and UDP over IPv4 and IPv6 */
constexpr uint32_t kOffloadLargeSend = 0x200000u | 0x400000u; /* over IPv4 and IPv6 */
constexpr uint32_t kLargeSend4 = 0x100000u, kLargeSend6 = 0x200000u;             /* a packet's request */
constexpr uint32_t kSumIpGood = 0x100u | 0x200u, kSumDataDone = 0x400u | 0x800u; /* checked, and right */

struct MediaRequest { /* ifmediareq up to the address of its list */
    char name[16];
    int current, mask, status, active, count;
};
struct MtuRequest {
    char name[16];
    int mtu;
};
struct LinkEvent { /* kern_event_msg with a net_event_data */
    uint32_t size, vendor, event_class, subclass, id, code;
    uint32_t family, unit;
    char name[16];
};

bool worth_logging(uint32_t n) {
    return (n & (n - 1u)) == 0u;
} /* the 1st, 2nd, 4th, 8th... */

/* ---- Interface ---- */

/* Which checksums the card is to fill in. The stack leaves them all out (kOffloadSums), except in fragments. */
uint32_t sums_for(const uint8_t *f, uint32_t length) {
    if (length >= 34u && f[12] == 0x08u && f[13] == 0x00u) {
        const bool fragment = (f[20] & 0x3Fu) != 0u || f[21] != 0u;
        return bnxt::kTxSumIp | (!fragment && (f[23] == 6u || f[23] == 17u) ? bnxt::kTxSumL4 : 0u);
    }
    if (length >= 54u && f[12] == 0x86u && f[13] == 0xDDu && (f[20] == 6u || f[20] == 17u))
        return bnxt::kTxSumL4;
    return 0u;
}

/* For a large TCP frame the card cuts up: the length of its headers, or 0 if it isn't one. Sets the TCP checksum to
 * the pseudo-header's without a length, as FreeBSD's stack gives it to the card. */
uint32_t large_send_header(uint8_t *f, uint32_t length, bool v6) {
    uint32_t tcp = 0, from = 0, words = 0;
    if (v6) {
        if (length < 74u || f[12] != 0x86u || f[13] != 0xDDu || f[20] != 6u) return 0u;
        tcp = 54u, from = 22u, words = 16u;
    } else {
        if (length < 54u || f[12] != 0x08u || f[13] != 0x00u || f[23] != 6u) return 0u;
        tcp = 14u + (f[14] & 0xFu) * 4u, from = 26u, words = 4u;
    }
    if (tcp < 34u || tcp + 20u > length) return 0u;
    const uint32_t header = tcp + (f[tcp + 12u] >> 4) * 4u;
    if (header < tcp + 20u || header >= length) return 0u;
    uint32_t sum = 6u; /* TCP */
    for (uint32_t i = 0; i < words; ++i)
        sum += static_cast<uint32_t>(f[from + 2u * i]) << 8 | f[from + 2u * i + 1u];
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    f[tcp + 16u] = static_cast<uint8_t>(sum >> 8);
    f[tcp + 17u] = static_cast<uint8_t>(sum);
    return header;
}

/* Makes large_send_header()'s checksum the pseudo-header's of a frame sent whole, which has TCP's length in it. */
void add_tcp_length(uint8_t *f, uint32_t length, bool v6) {
    const uint32_t tcp = v6 ? 54u : 14u + (f[14] & 0xFu) * 4u;
    uint32_t sum = (static_cast<uint32_t>(f[tcp + 16u]) << 8 | f[tcp + 17u]) + length - tcp;
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    f[tcp + 16u] = static_cast<uint8_t>(sum >> 8);
    f[tcp + 17u] = static_cast<uint8_t>(sum);
}

/* Copies a frame for the card and sends it. False if there was no room, after waiting for it: with patience, as long as the link is up,
 * else for about as long as a full buffer takes to send at 25 Gbit/s. */
bool transmit(Port *p, const Outgoing &q, bool patient) {
    const uint32_t bytes = q.length < bnxt::kPadTo ? bnxt::kPadTo : q.length;
    kpi_IOLockLock(p->lock);
    uint8_t *buf = nullptr;
    bool open = false;
    for (uint32_t i = 0; patient || i < 100u; ++i) {
        open = p->up && p->link.up && !p->dead;
        buf = open ? p->nic.reserve(bytes) : nullptr;
        if (buf || !open) break;
        kpi_IOLockUnlock(p->lock);
        if (i < 100u)
            udelay(15u);
        else
            kpi_IOSleep(1u);
        kpi_IOLockLock(p->lock);
    }
    bool bad = false;
    uint32_t packets = 1u;
    if (buf) {
        kpi_mbuf_copydata(q.m, 0u, q.length, buf);
        for (uint32_t i = q.length; i < bytes; ++i)
            buf[i] = 0u;
        bnxt::Send how{};
        if (q.large != 0u) {
            how.header = large_send_header(buf, bytes, (q.large & kLargeSend6) != 0u);
            how.mss = q.mss;
            how.flags = bnxt::kTxLargeSend;
            bad = how.header == 0u || how.header + q.mss > bnxt::kRxFrameMax;
            if (!bad && q.length - how.header <= q.mss) {
                /* XNU also asks for large sends of one segment. The card sends those with the checksums left out. */
                add_tcp_length(buf, q.length, (q.large & kLargeSend6) != 0u);
                how = {};
                how.flags = sums_for(buf, bytes);
            } else if (!bad) {
                packets = (bytes - how.header + q.mss - 1u) / q.mss;
            }
        } else {
            how.flags = sums_for(buf, bytes);
        }
        if (!bad) p->nic.send(bytes, how);
        ++p->sends;
    }
    kpi_IOLockUnlock(p->lock);
    kpi_mbuf_freem(q.m);
    const bool full = open && !buf, sent = buf && !bad;
    kpi_ifnet_stat_increment_out(p->ifp, sent ? packets : 0u, sent ? q.length : 0u, full || bad ? 1u : 0u);
    return !full;
}

enum class Offer { taken, full, not_threaded };

Offer enqueue(Port *p, const Outgoing &q) {
    if (!__atomic_load_n(&p->threaded, __ATOMIC_ACQUIRE)) return Offer::not_threaded;
    kpi_IOLockLock(p->queue_lock);
    Offer offer = Offer::not_threaded;
    if (p->threaded) {
        offer = p->put - p->got < kQueue && p->queued_bytes + q.length <= kQueueBytes ? Offer::taken
                                                                                      : Offer::full;
        if (offer == Offer::taken) {
            p->queue[p->put++ % kQueue] = q;
            p->queued_bytes += q.length;
        }
    }
    kpi_IOLockUnlock(p->queue_lock);
    return offer;
}

errno_t output(ifnet_t ifp, mbuf_t m) {
    if (!m) return 0;
    auto *p = static_cast<Port *>(kpi_ifnet_softc(ifp));
    const size_t length = kpi_mbuf_pkthdr_len(m);
    uint32_t large = 0, mss = 0;
    if (kpi_mbuf_get_tso_requested(m, &large, &mss) != 0) large = 0u;
    large &= kLargeSend4 | kLargeSend6;
    if (length < bnxt::kFrameMin || length > (large ? bnxt::kTxFrameMax : bnxt::kRxFrameMax) ||
        (large != 0u && (mss == 0u || mss > bnxt::kMaxMtu))) {
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
        return 0;
    }
    kpi_bpf_tap_out(ifp, kDltEthernet, m, nullptr, 0u);
    const Outgoing q{m, static_cast<uint32_t>(length), large, mss};
    Offer offer = enqueue(p, q);
    /* The stack doesn't wait for room, so a burst longer than the queue does. */
    for (uint32_t i = 0; i < 100u && offer == Offer::full; ++i) {
        udelay(15u);
        offer = enqueue(p, q);
    }
    if (offer == Offer::taken) return 0;
    if (offer == Offer::full) {
        kpi_mbuf_freem(m);
        kpi_ifnet_stat_increment_out(ifp, 0u, 0u, 1u);
    } else if (transmit(p, q, false)) {
        return 0;
    }
    const uint32_t full = __atomic_add_fetch(&p->tx_full, 1u, __ATOMIC_RELAXED);
    if (worth_logging(full))
        klog("[MALUM-SFP] bnxt%u: transmit ring full, %u frames dropped\n", p->unit, full);
    return kEnobufs;
}

errno_t ioctl(ifnet_t ifp, unsigned long command, void *data) {
    auto *p = static_cast<Port *>(kpi_ifnet_softc(ifp));
    switch (command) {
    case kSetFlags: {
        const uint16_t flags = kpi_ifnet_flags(ifp);
        kpi_IOLockLock(p->lock);
        p->up = (flags & kUp) != 0u; /* run() tells the card */
        p->promiscuous = (flags & kPromiscuous) != 0u;
        kpi_IOLockUnlock(p->lock);
        return kpi_ifnet_set_flags(ifp, (flags & kUp) != 0u ? kRunning : 0u, kRunning);
    }
    case kAddMulticast:
    case kDelMulticast:
        return 0; /* the card takes all multicast; the stack picks */
    case kSetMtu: {
        const int mtu = data ? static_cast<const MtuRequest *>(data)->mtu : 0;
        if (mtu < 68 || mtu > static_cast<int>(bnxt::kMaxMtu)) return kEinval;
        return kpi_ifnet_set_mtu(ifp, static_cast<uint32_t>(mtu)); /* the card always takes the largest */
    }
    case kGetMedia:
    case kGetXMedia:
    case kGetMedia32:
    case kGetMedia64:
    case kGetXMedia32:
    case kGetXMedia64: {
        if (!data) return kEinval;
        auto *r = static_cast<MediaRequest *>(data);
        const int room = r->count;
        /* Where the program's list is: after the count, 8 bytes, or with a gap before them, or 4 bytes from a 32-bit one */
        const bool narrow = command == kGetMedia32 || command == kGetXMedia32;
        const bool gap = command == kGetMedia64 || command == kGetXMedia64;
        uint64_t list = 0;
        __builtin_memcpy(&list, static_cast<const uint8_t *>(data) + (gap ? 40u : 36u), narrow ? 4u : 8u);
        const bool link = p->link.up;
        r->current = kMediaEther;
        r->mask = 0;
        r->status = kMediaValid | (link ? kMediaActive : 0);
        r->active = kMediaEther | (link ? kMediaFull : 0); /* the speed is in the baud rate */
        r->count = 1; /* the firmware picks the speed, so there is nothing to choose */
        return list != 0u && room > 0 ? kpi_copyout(&kMediaEther, list, sizeof(kMediaEther)) : 0;
    }
    default:
        return kpi_ether_ioctl(ifp, static_cast<uint32_t>(command), data);
    }
}

bool attach(Port *p) {
    static constexpr uint8_t kAll[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    static constexpr const char *kUnique[kPorts] = {"malum-sfp0", "malum-sfp1"};
    ifnet_init_params init{};
    init.uniqueid = kUnique[p->unit];
    init.uniqueid_len = 10u;
    init.name = "bnxt";
    init.unit = p->unit;
    init.family = kFamilyEthernet;
    init.type = kEther;
    init.output = output;
    init.demux = kpi_ether_demux;
    init.add_proto = kpi_ether_add_proto;
    init.del_proto = kpi_ether_del_proto;
    init.check_multi = kpi_ether_check_multi;
    init.framer = kpi_ether_frameout;
    init.softc = p;
    init.ioctl = ioctl;
    init.broadcast_addr = kAll;
    init.broadcast_len = 6u;
    errno_t e = kpi_ifnet_allocate(&init, &p->ifp);
    if (e != 0 || !p->ifp) {
        klog("[MALUM-SFP] ifnet_allocate: %d\n", e);
        return false;
    }
    kpi_ifnet_set_mtu(p->ifp, 1500u);
    kpi_ifnet_set_addrlen(p->ifp, 6u);
    kpi_ifnet_set_hdrlen(p->ifp, 14u);
    kpi_ifnet_set_flags(p->ifp, kBroadcast | kSimplex | kMulticast, 0xFFFFu);
    kpi_ifnet_set_offload(p->ifp, kOffloadSums | kOffloadLargeSend);
    sockaddr_dl address{};
    address.sdl_len = sizeof(address);
    address.sdl_family = 18u; /* AF_LINK */
    address.sdl_type = kEther;
    address.sdl_alen = 6u;
    mem_copy(address.sdl_data, p->nic.mac, 6u);
    e = kpi_ifnet_attach(p->ifp, &address);
    if (e != 0) {
        klog("[MALUM-SFP] ifnet_attach: %d\n", e);
        return false;
    }
    if (kpi_ifnet_set_tso_mtu(p->ifp, kInet, 65535u) != 0 ||
        kpi_ifnet_set_tso_mtu(p->ifp, kInet6, 65535u) != 0)
        klog("[MALUM-SFP] bnxt%u: no large sends\n", p->unit);
    kpi_bpfattach(p->ifp, kDltEthernet, 14u);
    return true;
}

/* ---- Polling ---- */

/* A packet as the stack wants it, or nullptr */
mbuf_t to_mbuf(Port *p, const tcp_join::Packet &packet) {
    mbuf_t m = nullptr;
    unsigned int chunks = 1u;
    const uint32_t length = packet.bytes;
    if (kpi_mbuf_allocpacket(1u /* don't wait */, length + 2u, &chunks, &m) != 0 || !m) {
        const uint32_t before = p->no_mbuf;
        p->no_mbuf += packet.frames;
        if (before == 0u || worth_logging(p->no_mbuf))
            klog("[MALUM-SFP] bnxt%u: no mbuf, %u frames dropped\n", p->unit, p->no_mbuf);
        return nullptr;
    }
    /* the IP header lands on a 4-byte boundary; the stack wants the packet to start after the Ethernet header */
    uint8_t *at = static_cast<uint8_t *>(kpi_mbuf_data(m)) + 2;
    p->batch.write(packet, at, [](uint8_t *to, const uint8_t *from, uint32_t n) { ram_copy(to, from, n); });
    kpi_mbuf_pkthdr_setheader(m, at);
    kpi_mbuf_setdata(m, at + 14, length - 14u);
    kpi_mbuf_pkthdr_setlen(m, length - 14u);
    kpi_mbuf_pkthdr_setrcvif(m, p->ifp);
    kpi_mbuf_setnextpkt(m, nullptr);
    const uint32_t good = (packet.ip_good ? kSumIpGood : 0u) | (packet.l4_good ? kSumDataDone : 0u);
    if (good != 0u) kpi_mbuf_set_csum_performed(m, good, packet.l4_good ? 0xFFFFu : 0u);
    kpi_bpf_tap_in(p->ifp, kDltEthernet, m, at, 14u);
    return m;
}

/* Joined TCP frames count as one packet, as XNU wants the counts to match its list. */
uint32_t receive(Port *p) {
    mbuf_t first = nullptr, last = nullptr;
    ifnet_stat_increment_param stats{};
    const bool join = g_join != 0u && !p->promiscuous; /* a bridge or tcpdump gets the frames as they came */
    p->batch.clear();
    const auto take = [&](const uint8_t *frame, uint32_t length, bool ip_good, bool l4_good) {
        p->batch.add(frame, length, ip_good, l4_good, join);
    };
    const auto pass_on = [&] {
        for (uint32_t i = 0; i < p->batch.count; ++i) {
            mbuf_t m = to_mbuf(p, p->batch.packets[i]);
            if (!m) continue;
            if (last)
                kpi_mbuf_setnextpkt(last, m);
            else
                first = m;
            last = m;
            ++stats.packets_in;
            stats.bytes_in += p->batch.packets[i].bytes;
        }
        p->batch.clear();
    };
    const uint32_t n = p->nic.receive(kRxBudget, take, pass_on);
    if (!first) return n; /* the stack takes no counters without a frame */
    stats.errors_in = p->nic.rx_errors - p->errors_told;
    stats.dropped = p->no_mbuf - p->no_mbuf_told;
    p->errors_told = p->nic.rx_errors;
    p->no_mbuf_told = p->no_mbuf;
    kpi_ifnet_input_extended(p->ifp, first, last, &stats);
    return n;
}

/* A port's receive thread */
void poll(void *arg) {
    auto *p = static_cast<Port *>(arg);
    /* Otherwise busy programs hold it up. */
    const int kr = make_current_thread_realtime(2000u, 500u);
    if (kr != 0) klog("[MALUM-SFP] no real-time policy: %d\n", kr);
    uint64_t last_frame = 0;
    while (!p->dead) {
        const uint32_t n = receive(p);
        const uint64_t now = now_usec();
        if (n != 0u) last_frame = now;
        if (n == kRxBudget) continue;
        /* Joining needs frames to join; a single one, as in a request and its answer, doesn't wait. */
        if (now - last_frame < kBusyUs)
            udelay(n > 1u && g_join != 0u ? kGatherUs : 2u);
        else
            kpi_IOSleep(p->link.up ? 1u : 20u);
    }
}

/* A port's send thread. While much is sent it takes that work, with its copying, off the stack's threads: XNU's one
 * input thread per interface also sends, and is the first to be full. */
void send_queued(void *arg) {
    auto *p = static_cast<Port *>(arg);
    const int kr = make_current_thread_realtime(2000u, 500u);
    if (kr != 0) klog("[MALUM-SFP] no real-time policy: %d\n", kr);
    while (!p->dead) {
        const uint32_t before = p->sends;
        kpi_IOSleep(p->link.up ? 1u : 20u);
        if (p->sends - before < kManySends) continue;
        kpi_IOLockLock(p->queue_lock);
        __atomic_store_n(&p->threaded, true, __ATOMIC_RELEASE);
        kpi_IOLockUnlock(p->queue_lock);
        uint64_t last_frame = now_usec();
        for (bool more = true; more;) {
            kpi_IOLockLock(p->queue_lock);
            const bool any = p->put != p->got;
            const Outgoing q = p->queue[p->got % kQueue];
            if (any) {
                ++p->got;
                p->queued_bytes -= q.length;
            } else if (now_usec() - last_frame > kBusyUs) {
                __atomic_store_n(&p->threaded, false, __ATOMIC_RELEASE);
                more = false;
            }
            kpi_IOLockUnlock(p->queue_lock);
            if (any) {
                transmit(p, q, true);
                last_frame = now_usec();
            } else if (more) {
                udelay(1u);
            }
        }
    }
}

void report_link(Port *p, const bnxt::Link &link) {
    klog("[MALUM-SFP] bnxt%u: link %s %u Mbit/s, module status %u\n", p->unit, link.up ? "up" : "down",
         link.mbps, static_cast<uint32_t>(p->nic.module));
    kpi_ifnet_set_baudrate(p->ifp, link.mbps * 1000000ull);
    LinkEvent e{};
    e.size = sizeof(e);
    e.vendor = e.event_class = 1u; /* KEV_VENDOR_APPLE, KEV_NETWORK_CLASS */
    e.subclass = 2u;               /* KEV_DL_SUBCLASS */
    e.code = link.up ? 13u : 12u;  /* KEV_DL_LINK_ON, KEV_DL_LINK_OFF */
    e.family = kFamilyEthernet;
    e.unit = p->unit;
    mem_copy(e.name, "bnxt", 5u);
    kpi_ifnet_event(p->ifp, &e);
    if (sfp_altra::ListedPort *listed = __atomic_load_n(&p->listed, __ATOMIC_ACQUIRE))
        sfp_altra::list_link(listed, link.up, link.mbps * 1000000ull);
}

IOLock *g_listing;

/* In its own thread, so a port works even if the listing waits or fails. */
void list(void *arg) {
    auto *p = static_cast<Port *>(arg);
    kpi_IOLockLock(g_listing);
    sfp_altra::ListedPort *listed = sfp_altra::list_port(p->ifp, "bnxt", p->unit, p->nic.mac);
    kpi_IOLockUnlock(g_listing);
    klog("[MALUM-SFP] bnxt%u: %s\n", p->unit, listed ? "listed" : "not listed as a network port");
    if (!listed) return;
    __atomic_store_n(&p->listed, listed, __ATOMIC_RELEASE);
    kpi_IOLockLock(p->lock);
    const bnxt::Link link = p->link;
    kpi_IOLockUnlock(p->lock);
    sfp_altra::list_link(listed, link.up, link.mbps * 1000000ull);
}

/* ---- Start ---- */

/* Turns on memory decode and bus mastering on the port, and No Snoop and relaxed ordering off, so that its DMA is coherent with the
 * processor's caches and arrives in order. */
bool open_port(uint64_t ecam, const auto &at, Io *io) {
    MmioRegion cfg{};
    if (!cfg.map(ecam + at.function, 0x1000u)) return false;
    const auto config = [&](uint32_t offset) { return cfg.rd32(offset); };
    const auto bar = [&](uint32_t offset) {
        return static_cast<uint64_t>(config(offset + 4u)) << 32 | (config(offset) & ~0xFu);
    };
    const uint32_t id = config(0u), express = pci_altra::express_capability(config);
    /* both are memory with 64-bit addresses */
    if (id != bnxt::kId || express == 0u || (config(0x10u) & 7u) != 4u || (config(0x18u) & 7u) != 4u ||
        bar(0x10u) != at.regs || bar(0x18u) != at.bells) {
        klog("[MALUM-SFP] another port than expected: id=0x%x BAR0=0x%llx BAR2=0x%llx\n", id, bar(0x10u),
             bar(0x18u));
        return false;
    }
    const uint32_t control = express + pci_altra::kDeviceControl;
    cfg.wr32(control, pci_altra::without_no_snoop(config(control)) & ~pci_altra::kRelaxedOrdering);
    if ((config(control) & (pci_altra::kNoSnoop | pci_altra::kRelaxedOrdering)) != 0u) {
        klog("[MALUM-SFP] the port keeps No Snoop or relaxed ordering on\n");
        return false;
    }
    cfg.wr32(pci_altra::kCommand,
             pci_altra::command_value(config(pci_altra::kCommand), true) | kNoWiredInterrupt);
    return io->regs.map(at.regs, bnxt::kRegsSize) && io->bells.map(at.bells, bnxt::kDoorbellSize);
}

bool allocate(bnxt::Area *area, size_t bytes) {
    platform::DeviceDmaRegion region{}; /* never freed */
    if (!region.alloc((bytes + kHostPageSize - 1u) & ~(kHostPageSize - 1u), kHostPageSize)) return false;
    area->va = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(region.desc));
    area->pa = region.phys;
    return true;
}

bool allocate_all(bnxt::Memory *m) {
    bool ok = allocate(&m->control, bnxt::kControlBytes) && allocate(&m->tx, bnxt::kTxBytes);
    for (uint32_t i = 0; ok && i < bnxt::kRxChunks; ++i)
        ok = allocate(&m->rx[i], bnxt::kRxChunkBytes);
    return ok;
}

/* Everything that waits for the firmware, for one port */
void run(void *arg) {
    auto *p = static_cast<Port *>(arg);
    bnxt::Nic<Io> &nic = p->nic;
    const char *failed = nic.start();
    if (failed || !nic.listen(false, false)) {
        klog("[MALUM-SFP] bnxt%u: %s failed (command %#x: error %#x)\n", p->unit,
             failed ? failed : "receive mask", static_cast<uint32_t>(nic.failed_command),
             static_cast<uint32_t>(nic.failed_error));
        return;
    }
    if (!attach(p)) return;
    klog("[MALUM-SFP] bnxt%u: chip %#x, firmware %u.%u.%u.%u, interface %u.%u.%u, rings reserved: %u\n",
         p->unit, static_cast<uint32_t>(nic.chip), static_cast<uint32_t>(nic.firmware[0]),
         static_cast<uint32_t>(nic.firmware[1]), static_cast<uint32_t>(nic.firmware[2]),
         static_cast<uint32_t>(nic.firmware[3]), static_cast<uint32_t>(nic.interface[0]),
         static_cast<uint32_t>(nic.interface[1]), static_cast<uint32_t>(nic.interface[2]),
         nic.reserved ? 1u : 0u);
    kpi_IOCreateThread(poll, p);
    if (g_send != 0u) kpi_IOCreateThread(send_queued, p);
    kpi_IOCreateThread(list, p);

    bool up = false, promiscuous = false;
    uint64_t discarded = 0;
    for (uint32_t tick = 0;; ++tick, kpi_IOSleep(100u)) {
        const bool want_up = p->up, want_all = p->promiscuous;
        if (want_up != up || want_all != promiscuous) {
            if (!nic.listen(want_up, want_all)) break;
            up = want_up;
            promiscuous = want_all;
        }
        if (tick % 10u != 0u) continue;
        bnxt::Link link{};
        if (!nic.link(&link)) break;
        kpi_IOLockLock(p->lock);
        /* The first answer counts as a change, so that macOS knows of a port without a cable. */
        const bool changed = tick == 0u || !(link == p->link), stuck = link.up && !changed && nic.stuck();
        p->link = link;
        kpi_IOLockUnlock(p->lock);
        if (changed) report_link(p, link);
        if (stuck) klog("[MALUM-SFP] bnxt%u: transmit stuck\n", p->unit);
        const uint64_t now = nic.rx_discarded();
        if (now != discarded)
            klog("[MALUM-SFP] bnxt%u: %u frames missed, %u in all: polled too late\n", p->unit,
                 static_cast<uint32_t>(now - discarded), static_cast<uint32_t>(now));
        discarded = now;
    }
    kpi_IOLockLock(p->lock);
    p->dead = true;
    p->link = {};
    kpi_IOLockUnlock(p->lock);
    report_link(p, p->link);
    klog("[MALUM-SFP] bnxt%u: stopped: command %#x, error %#x\n", p->unit,
         static_cast<uint32_t>(nic.failed_command), static_cast<uint32_t>(nic.failed_error));
}

void find(void *) {
    Place at{};
    if (!kpi_PE_get_default("malum-altra-sfp", &at, sizeof(at))) return;
    if (at.ecam == 0u || at.count == 0u || at.count > kPorts) return;
    MmioRegion smmu{}, bridge{};
    if (!smmu.map(at.smmu, 0x1000u) || !bridge.map(at.ecam + at.root_port, 0x1000u)) return;
    const uint32_t cr0 = smmu.rd32(pci_altra::kSmmuCr0), gbpa = smmu.rd32(pci_altra::kSmmuGbpa);
    if (!pci_altra::smmu_passes(cr0, gbpa)) {
        klog("[MALUM-SFP] the SMMU would translate or block DMA: CR0=0x%x GBPA=0x%x\n", cr0, gbpa);
        return;
    }
    /* Asked first, as a function that isn't there may answer with an SError. */
    const uint32_t port_id = bridge.rd32(0u), buses = bridge.rd32(0x18u);
    if (port_id != at.root_port_id || (buses >> 8 & 0xFFu) != (at.ports[0].function >> 20 & 0xFFu)) {
        klog("[MALUM-SFP] another root port than expected: id=0x%x buses=0x%x\n", port_id, buses);
        return;
    }
    bridge.wr32(pci_altra::kCommand, pci_altra::command_value(bridge.rd32(pci_altra::kCommand), true));
    g_listing = kpi_IOLockAlloc();
    if (!g_listing) return;
    for (uint32_t i = 0; i < at.count; ++i) {
        Io io{};
        if (!open_port(at.ecam, at.ports[i], &io)) continue;
        bnxt::Memory memory{};
        auto *p = static_cast<Port *>(kpi_IOMallocData(sizeof(Port)));
        IOLock *lock = kpi_IOLockAlloc(), *queue_lock = kpi_IOLockAlloc();
        auto *queue = static_cast<Outgoing *>(kpi_IOMallocData(sizeof(Outgoing) * kQueue));
        if (!p || !lock || !queue_lock || !queue || !allocate_all(&memory)) {
            klog("[MALUM-SFP] no memory\n");
            return;
        }
        mem_zero(p, sizeof(Port));
        p->lock = lock;
        p->queue_lock = queue_lock;
        p->queue = queue;
        p->unit = i;
        p->nic.init(io, memory);
        kpi_IOCreateThread(run, p);
    }
}

} // namespace

/* In its own thread, so that the network can't hold up the start of macOS. */
void malum::sfp_altra::start() noexcept {
    uint32_t on = 1u;
    kpi_PE_parse_boot_argn("malum_sfp", &on, sizeof(on));
    kpi_PE_parse_boot_argn("malum_sfp_join", &g_join, sizeof(g_join));
    kpi_PE_parse_boot_argn("malum_sfp_send", &g_send, sizeof(g_send));
    if (on != 0u) kpi_IOCreateThread(find, nullptr);
}
