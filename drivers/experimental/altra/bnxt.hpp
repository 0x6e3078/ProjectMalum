// SPDX-License-Identifier: MIT
#pragma once
/* The hardware side of one port of a Broadcom BCM57414 (NetXtreme-E): commands to its firmware, one receive and one transmit ring,
 * and the link. No kernel calls, so that tests/bnxt_model.cpp can run it against a model of the chip.
 *
 * Polled: no interrupt is ever armed, as none from PCI Express reaches the kernel yet (usb_altra.cpp). Frames are copied to and from
 * fixed buffers, so no mbuf waits for the card.
 *
 * Offsets, values and the order of the commands are facts from FreeBSD's sys/dev/bnxt/bnxt_en (Broadcom's own driver, BSD-2-Clause):
 * hsi_struct_def.h, bnxt_hwrm.c, bnxt_txrx.c and if_bnxt.c. The code is new. */

#include <stddef.h>
#include <stdint.h>

namespace malum::bnxt {

inline constexpr uint32_t kId = 0x16D714E4u;
inline constexpr uint32_t kRegsSize = 0x10000u,
                          kDoorbellSize = 0x1000u; /* BAR 0, and what is used of BAR 2 */

/* Ring entries are 16 bytes. A received frame takes two completions, a sent one takes one. */
inline constexpr uint32_t kRxRing = 2048u, kTxRing = 2048u, kRxDone = 8192u, kTxDone = 2048u;
inline constexpr uint32_t kRxHeld = 64u; /* received frames handled before the card gets their buffers back */
inline constexpr uint32_t kMaxMtu = 9000u;
inline constexpr uint32_t kFrameMin = 14u, kPadTo = 60u;    /* without the CRC */
inline constexpr uint32_t kRxFrameMax = kMaxMtu + 14u + 4u; /* with a VLAN tag */
inline constexpr uint32_t kRxBuf = 10240u, kRxChunk = 128u; /* 128 buffers are 80 pages of 16 KiB */
inline constexpr uint32_t kRxChunks = kRxRing / kRxChunk;
inline constexpr size_t kRxChunkBytes = static_cast<size_t>(kRxBuf) * kRxChunk;
inline constexpr uint32_t kTxBytes = 4u << 20;        /* 1.3 ms at 25 Gbit/s */
inline constexpr uint32_t kTxFrameMax = 65535u + 14u; /* a large TCP frame the card cuts up */
inline constexpr uint32_t kTxPiece = 32768u;
inline constexpr uint32_t kTxEntries = 2u + (kTxFrameMax - 1u) / kTxPiece; /* most a frame takes */
inline constexpr uint32_t kPage = 16384u;

/* Firmware commands ("HWRM"): the request goes to BAR 0, the response comes by DMA. */
inline constexpr uint32_t kRequestBytes = 128u, kTrigger = 0x100u, kResponseBytes = 4096u;
inline constexpr uint16_t kVerGet = 0x00u, kFuncReset = 0x11u, kFuncQcaps = 0x15u, kFuncCfg = 0x17u;
inline constexpr uint16_t kDrvRegister = 0x1Du, kPhyQcfg = 0x27u, kQueueQcfg = 0x30u, kVnicAlloc = 0x40u;
inline constexpr uint16_t kVnicCfg = 0x42u, kRingAlloc = 0x50u, kGroupAlloc = 0x60u, kFilterAlloc = 0x90u;
inline constexpr uint16_t kRxMask = 0x93u, kStatAlloc = 0xB0u;

inline constexpr uint8_t kRingDone = 0u, kRingTx = 1u, kRingRx = 2u;
inline constexpr uint32_t kTakeAllMulticast = 1u << 2, kTakeBroadcast = 1u << 3, kTakeAll = 1u << 4;

/* Doorbells, in BAR 2: 0x80 bytes per logical ring number. A ring and its completion ring share one. */
inline constexpr uint32_t kRxBell = 1u, kTxBell = 2u, kBellStride = 0x80u;
inline constexpr uint32_t kBellTx = 0u << 28, kBellRx = 1u << 28, kBellDone = 2u << 28;
inline constexpr uint32_t kBellMasked = 1u << 27, kBellIndexValid = 1u << 26;

/* Transmit entries: a long one of two slots, then one short one per further piece */
inline constexpr uint32_t kTxLong = 0x10u, kTxShort = 0x00u, kTxEnd = 1u << 6;
inline constexpr uint32_t kTxCountShift = 8u, kTxHintShift = 13u;
inline constexpr uint32_t kTxSumL4 = 1u << 0, kTxSumIp = 1u << 1, kTxLargeSend = 1u << 5;
inline constexpr uint32_t kRxEntry = 0x04u;

inline constexpr uint32_t kDoneTx = 0x00u, kDoneRx = 0x11u; /* completion types; odd ones take two slots */
inline constexpr uint32_t kRxSumIp = 1u << 0, kRxSumL4 = 1u << 1; /* checked */
inline constexpr uint32_t kRxBadIp = 1u << 4, kRxBadL4 = 1u << 5; /* and found wrong */
inline constexpr uint32_t kRxBad = 0x000Eu | 1u << 8;             /* buffer errors, CRC */

struct Entry {
    volatile uint32_t w[4]; /* little-endian, as this CPU */
};
static_assert(sizeof(Entry) == 16u);

/* Physically contiguous memory, cached and coherent with the card's DMA */
struct Area {
    uint8_t *va;
    uint64_t pa;
};
/* control: a page for the response, one for a request, one for the statistics, then the four rings */
inline constexpr size_t kRxRingAt = 3u * kPage, kTxRingAt = kRxRingAt + kRxRing * 16u;
inline constexpr size_t kRxDoneAt = kTxRingAt + kTxRing * 16u, kTxDoneAt = kRxDoneAt + kRxDone * 16u;
inline constexpr size_t kControlBytes = kTxDoneAt + kTxDone * 16u;
struct Memory {
    Area control, tx, rx[kRxChunks];
};

struct Link {
    bool up;
    uint32_t mbps;
    bool operator==(const Link &) const = default;
};

struct Send {
    uint32_t flags = 0; /* kTxSumIp, kTxSumL4, or kTxLargeSend with the two below */
    uint32_t header = 0, mss = 0;
};

inline void dma_read_barrier() {
#if defined(__aarch64__)
    __asm__ volatile("dmb oshld" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

/* Io: void cmd(offset, value) and uint32_t cmd_rd(offset) on BAR 0, void bell(offset, value) on BAR 2, each ordered
 * after earlier memory writes; void sleep_ms(n), void delay_us(n).
 *
 * Three callers that need no lock between them: start() then link() and listen(); receive(); reserve() and send(). */
template <typename Io> class Nic {
  public:
    Io io;
    uint32_t rx_errors = 0, tx_errors = 0;
    uint16_t failed_command = 0,
             failed_error = 0; /* of the last command that failed; error 0xFFFE: no answer */
    uint8_t firmware[4]{}, interface[3]{}, mac[6]{};
    uint16_t chip = 0;
    bool reserved = false; /* the firmware took the request to set rings aside */

    /* Any other member may be zero before this. */
    void init(const Io &registers, const Memory &memory) {
        timeout_ms_ = 2000u;
        io = registers;
        mem_ = memory;
        rx_ = ring(kRxRingAt);
        tx_ = ring(kTxRingAt);
        rx_done_ = ring(kRxDoneAt);
        tx_done_ = ring(kTxDoneAt);
    }

    /* Resets the port's function and sets up its rings, once. Returns what failed, or null. */
    const char *start() {
        if (io.cmd_rd(0u) == ~0u) return "the card does not answer";
        if (!version()) return "no version from the firmware";
        if (!command(kFuncReset)) return "function reset";
        begin();
        put32(20u, 1u << 0 | 1u << 1); /* enables: OS type, version */
        put16(24u, 1u);                /* OS: other */
        put16(104u, 1u);
        if (!command(kDrvRegister)) return "driver registration";
        begin();
        put16(16u, 0xFFFFu); /* this function */
        if (!command(kFuncQcaps)) return "function capabilities";
        for (uint32_t i = 0; i < 6u; ++i)
            mac[i] = response()[16u + i];
        if ((mac[0] & 1u) != 0u || (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0u)
            return "MAC address";
        begin();
        if (!command(kQueueQcfg) || response()[8] == 0u) return "transmit queues";
        const uint32_t queue = response()[15];

        begin();
        put16(16u, 0xFFFFu);
        put32(24u, 1u << 3 | 1u << 4 | 1u << 5 | 1u << 7 | 1u << 8 | 1u << 19); /* which of these are set */
        put16(34u, 2u);                                                         /* completion rings */
        put16(36u, 1u);                                                         /* transmit rings */
        put16(38u, 1u);                                                         /* receive rings */
        put16(42u, 1u);                                                         /* VNICs */
        put16(44u, 2u);                                                         /* statistics contexts */
        put16(46u, 1u);                                                         /* ring groups */
        reserved = command(kFuncCfg); /* FreeBSD doesn't ask on this chip, so a refusal need not matter */

        prepare_rings();
        uint32_t rx_stat = 0, tx_stat = 0, rx_done = 0, tx_done = 0, rx = 0, tx = 0, group = 0;
        if (!statistics(0u, &rx_stat) || !statistics(512u, &tx_stat)) return "statistics";
        if (!make_ring(kRingDone, kRxDoneAt, kRxDone, kRxBell, 0u, 0u, 0u, &rx_done))
            return "receive completion ring";
        if (!make_ring(kRingRx, kRxRingAt, kRxRing, kRxBell, 0u, 0u, 0u, &rx)) return "receive ring";
        begin();
        put16(16u, rx_done);
        put16(18u, rx);
        put16(20u, 0xFFFFu); /* no ring for the rest of large frames: every buffer holds a whole one */
        put16(22u, rx_stat);
        if (!command(kGroupAlloc)) return "ring group";
        group = get32(8u);
        begin();
        put32(16u, 1u); /* the function's default */
        if (!command(kVnicAlloc)) return "VNIC";
        vnic_ = get32(8u);
        begin();
        put32(16u, 1u);
        put32(20u, 1u << 0 | 1u << 4); /* enables: ring group, largest frame */
        put16(24u, vnic_);
        put16(26u, group);
        put16(28u, 0xFFFFu);
        put16(30u, 0xFFFFu);
        put16(32u, 0xFFFFu);
        put16(34u, kRxFrameMax + 4u);
        if (!command(kVnicCfg)) return "VNIC settings";
        begin();
        put32(16u, 1u);                           /* receive */
        put32(20u, 1u << 0 | 1u << 1 | 1u << 15); /* enables: address, its mask, destination */
        for (uint32_t i = 0; i < 6u; ++i) {
            request_[24u + i] = mac[i];
            request_[32u + i] = 0xFFu;
        }
        put16(78u, vnic_);
        if (!command(kFilterAlloc)) return "address filter";
        if (!make_ring(kRingDone, kTxDoneAt, kTxDone, kTxBell, 0u, 0u, 0u, &tx_done))
            return "transmit completion ring";
        if (!make_ring(kRingTx, kTxRingAt, kTxRing, kTxBell, tx_done, queue, tx_stat, &tx))
            return "transmit ring";
        ring_done(kRxBell, 0u, kRxDone);
        ring_done(kTxBell, 0u, kTxDone);
        io.bell(kTxBell * kBellStride, kBellTx);
        io.bell(kRxBell * kBellStride, kBellRx | rx_put_);
        return nullptr;
    }

    /* Which frames to take: none, our address with broadcast and all multicast, or everything */
    bool listen(bool on, bool promiscuous) {
        begin();
        put32(16u, vnic_);
        put32(20u, !on ? 0u : kTakeAllMulticast | kTakeBroadcast | (promiscuous ? kTakeAll : 0u));
        return command(kRxMask);
    }

    /* The firmware brings the link up by the settings in the card's flash; this only asks. False: no answer. */
    bool link(Link *out) {
        begin();
        if (!command(kPhyQcfg)) return false;
        module = response()[27];
        out->up = response()[8] == 2u;
        const uint32_t speed = get16(10u); /* in 100 Mbit/s */
        out->mbps = !out->up ? 0u : speed == 0xFFFFu ? 10u : speed * 100u;
        return true;
    }
    uint8_t module = 0; /* 4: nothing plugged in */

    /* Frames the card had no buffer for, or found bad; it writes these counters about once a second. */
    uint64_t rx_discarded() const { return counter(24u); }
    uint64_t rx_bad() const { return counter(32u); }

    /* Passes up to budget received frames to take(const uint8_t *frame, uint32_t length, bool ip_good, bool l4_good),
     * which may read them until the next done(): the card gets the buffers back after that, at most kRxHeld frames
     * later. Returns the number of completions handled. */
    template <typename Take, typename Done> uint32_t receive(uint32_t budget, Take &&take, Done &&done) {
        uint32_t n = 0, told = rx_seen_;
        for (; n < budget; ++n) {
            const Entry &a = rx_done_[rx_seen_ % kRxDone];
            if (!written(a.w[2], rx_seen_, kRxDone)) break;
            dma_read_barrier();
            const uint32_t type = a.w[0] & 0x3Fu;
            if ((type & 1u) == 0u) {
                ++rx_seen_;
                continue;
            }
            const Entry &b = rx_done_[(rx_seen_ + 1u) % kRxDone];
            if (!written(b.w[2], rx_seen_ + 1u, kRxDone)) break;
            dma_read_barrier();
            rx_seen_ += 2u;
            if (type != kDoneRx) continue;
            const uint32_t length = a.w[0] >> 16, buffer = a.w[1], checked = b.w[0],
                           errors = b.w[2] & 0xFFFFu;
            if (buffer >= kRxRing) { /* never ours: don't give the card a wild address */
                ++rx_errors;
                continue;
            }
            const bool one = (a.w[2] >> 1 & 0x1Fu) == 0u; /* no further buffers */
            if (one && (errors & kRxBad) == 0u && length >= kFrameMin && length <= kRxFrameMax)
                take(static_cast<const uint8_t *>(rx_buffer(buffer).va), length,
                     (checked & kRxSumIp) != 0u && (errors & kRxBadIp) == 0u,
                     (checked & kRxSumL4) != 0u && (errors & kRxBadL4) == 0u);
            else
                ++rx_errors;
            arm(buffer);
            if (rx_seen_ - told < 2u * kRxHeld) continue;
            told = rx_seen_;
            done();
            tell_rx();
        }
        if (told != rx_seen_) {
            done();
            tell_rx();
        }
        return n;
    }

    /* Room for a frame of up to length bytes, or null while there is none */
    uint8_t *reserve(uint32_t length) {
        if (length == 0u || length > kTxFrameMax) return nullptr;
        reclaim();
        const uint32_t bytes = (length + 63u) & ~63u;
        if (tx_put_ - tx_free_ + kTxEntries >= kTxRing) return nullptr;
        uint32_t at = tx_bytes_put_ % kTxBytes, skip = 0;
        if (at + bytes > kTxBytes) { /* a frame's bytes are contiguous */
            skip = kTxBytes - at;
            at = 0;
        }
        if (tx_bytes_put_ - tx_bytes_free_ + skip + bytes > kTxBytes) return nullptr;
        tx_at_ = at;
        tx_skip_ = skip;
        return mem_.tx.va + at;
    }

    /* Sends the frame written to the room reserve() gave */
    void send(uint32_t length, const Send &how) {
        const uint32_t pieces = (length + kTxPiece - 1u) / kTxPiece, entries = pieces + 1u;
        const uint32_t hint = length < 512u ? 0u : length < 1024u ? 1u : length < 2048u ? 2u : 3u;
        const uint32_t next = tx_put_ + entries;
        tx_bytes_put_ += tx_skip_ + ((length + 63u) & ~63u);
        tx_end_[(next - 1u) % kTxRing] = tx_bytes_put_;
        for (uint32_t i = 0, left = length; i < pieces; ++i) {
            Entry &d = tx_[(tx_put_ + (i == 0u ? 0u : i + 1u)) % kTxRing];
            const uint32_t part = left < kTxPiece ? left : kTxPiece;
            const uint64_t pa = mem_.tx.pa + tx_at_ + i * kTxPiece;
            left -= part;
            d.w[0] = part << 16 | (left == 0u ? kTxEnd : 0u) |
                     (i == 0u ? kTxLong | entries << kTxCountShift | hint << kTxHintShift : kTxShort);
            d.w[1] = next % (2u * kTxRing); /* comes back in the completion */
            d.w[2] = static_cast<uint32_t>(pa);
            d.w[3] = static_cast<uint32_t>(pa >> 32);
        }
        Entry &e = tx_[(tx_put_ + 1u) % kTxRing];
        e.w[0] = how.flags | (how.header / 2u) << 16;
        e.w[1] = how.mss;
        e.w[2] = 0u;
        e.w[3] = 0u;
        tx_put_ = next;
        io.bell(kTxBell * kBellStride, kBellTx | tx_put_ % kTxRing);
    }

    /* Call at intervals much longer than a frame, with the callers of send() kept out: true when frames are queued and
     * none has been sent since the last call. */
    bool stuck() {
        reclaim();
        const bool same = tx_put_ != tx_free_ && tx_free_ == stuck_at_ && was_queued_;
        stuck_at_ = tx_free_;
        was_queued_ = tx_put_ != tx_free_;
        return same;
    }

  private:
    Memory mem_{};
    Entry *rx_ = nullptr, *tx_ = nullptr, *rx_done_ = nullptr, *tx_done_ = nullptr;
    alignas(8) uint8_t request_[kRequestBytes]{};
    uint32_t timeout_ms_ = 0, vnic_ = 0;
    uint16_t sequence_ = 0;
    bool short_ = false;
    /* counters that run freely; a ring's slot is the remainder */
    uint32_t rx_put_ = 0, rx_seen_ = 0, tx_put_ = 0, tx_free_ = 0, tx_seen_ = 0;
    uint32_t tx_bytes_put_ = 0, tx_bytes_free_ = 0, tx_at_ = 0, tx_skip_ = 0, stuck_at_ = 0;
    bool was_queued_ = false;
    uint32_t tx_end_[kTxRing]{}; /* by a frame's last slot: tx_bytes_put_ after it */

    static_assert(kTxBytes % 64u == 0u && (1ull << 32) % kTxBytes == 0u); /* the counters may wrap */

    Entry *ring(size_t at) { return reinterpret_cast<Entry *>(mem_.control.va + at); }
    volatile uint8_t *response() { return mem_.control.va; }
    uint32_t get16(uint32_t at) { return response()[at] | static_cast<uint32_t>(response()[at + 1u]) << 8; }
    uint32_t get32(uint32_t at) { return get16(at) | get16(at + 2u) << 16; }
    uint64_t counter(uint32_t at) const {
        return *reinterpret_cast<const volatile uint64_t *>(mem_.control.va + 2u * kPage + at);
    }

    void begin() {
        for (uint8_t &b : request_)
            b = 0u;
    }
    void put16(uint32_t at, uint32_t v) {
        request_[at] = static_cast<uint8_t>(v);
        request_[at + 1u] = static_cast<uint8_t>(v >> 8);
    }
    void put32(uint32_t at, uint32_t v) {
        put16(at, v);
        put16(at + 2u, v >> 16);
    }
    void put64(uint32_t at, uint64_t v) {
        put32(at, static_cast<uint32_t>(v));
        put32(at + 4u, static_cast<uint32_t>(v >> 32));
    }
    uint32_t request32(uint32_t at) const {
        return request_[at] | static_cast<uint32_t>(request_[at + 1u]) << 8 |
               static_cast<uint32_t>(request_[at + 2u]) << 16 |
               static_cast<uint32_t>(request_[at + 3u]) << 24;
    }

    /* Sends the request begin() and put...() made; its fields start at 16. Then response() has the answer. */
    bool command(uint16_t type) {
        const uint16_t number = ++sequence_;
        put16(0u, type);
        put16(2u, 0xFFFFu); /* answer without a completion */
        put16(4u, number);
        put16(6u, 0xFFFFu); /* to the firmware itself */
        put64(8u, mem_.control.pa);
        for (uint32_t i = 0; i < kResponseBytes; ++i)
            response()[i] = 0u;
        if (short_) { /* the firmware fetches the request, and gets only its address */
            for (uint32_t i = 0; i < kRequestBytes; ++i)
                mem_.control.va[kPage + i] = request_[i];
            begin();
            put16(0u, type);
            put16(2u, 0x4321u);
            put16(6u, kRequestBytes);
            put64(8u, mem_.control.pa + kPage);
        }
        for (uint32_t i = 0; i < kRequestBytes; i += 4u)
            io.cmd(i, request32(i));
        io.cmd(kTrigger, 1u);
        begin();
        failed_command = type;
        failed_error = 0xFFFEu;
        for (uint32_t waited = 0;; ++waited) {
            const uint32_t length = get16(6u);
            if (length >= 8u && length <= kResponseBytes) {
                dma_read_barrier();
                if (response()[length - 1u] == 1u) break; /* written last */
            }
            if (waited >= 100u + timeout_ms_) return false;
            if (waited < 100u)
                io.delay_us(10u);
            else
                io.sleep_ms(1u);
        }
        dma_read_barrier();
        if (get16(4u) != number || get16(2u) != type) return false;
        failed_error = static_cast<uint16_t>(get16(0u));
        return failed_error == 0u;
    }

    bool version() {
        for (uint32_t i = 0; i < 20u; ++i, io.sleep_ms(100u)) {
            begin();
            request_[16] = 1u;
            request_[17] = 10u;
            request_[18] = 3u; /* the interface these offsets are from: 1.10.3 */
            if (!command(kVerGet)) return false;
            if ((response()[124] & 1u) != 0u) continue; /* not ready yet */
            for (uint32_t k = 0; k < 3u; ++k)
                interface[k] = response()[8u + k];
            for (uint32_t k = 0; k < 4u; ++k)
                firmware[k] = response()[12u + k];
            chip = static_cast<uint16_t>(get16(112u));
            const uint32_t timeout = get16(122u);
            if (timeout > timeout_ms_) timeout_ms_ = timeout;
            short_ = (get32(24u) & 0xCu) == 0xCu; /* supported and required */
            return true;
        }
        return false;
    }

    bool statistics(uint32_t at, uint32_t *id) {
        begin();
        put64(16u, mem_.control.pa + 2u * kPage + at);
        put32(24u, 1000u); /* ms between updates */
        put16(30u, 160u);
        if (!command(kStatAlloc)) return false;
        *id = get32(8u);
        return true;
    }

    bool make_ring(uint8_t type, size_t at, uint32_t slots, uint32_t bell, uint32_t done, uint32_t queue,
                   uint32_t stat, uint32_t *id) {
        begin();
        request_[20] = type;
        put64(24u, mem_.control.pa + at);
        put32(40u, slots);
        put16(44u, bell);
        if (type == kRingTx) {
            put32(16u, 1u << 3); /* enables: statistics context */
            put16(46u, done);
            put16(48u, queue);
            put32(64u, stat);
        }
        if (type == kRingDone) request_[76] = 2u; /* MSI-X, as FreeBSD; its doorbell keeps it masked */
        if (!command(kRingAlloc)) return false;
        *id = get16(8u);
        return true;
    }

    void prepare_rings() {
        for (size_t i = kRxRingAt; i < kControlBytes; ++i)
            mem_.control.va[i] = 0u;
        for (size_t i = 2u * kPage; i < 3u * kPage; ++i)
            mem_.control.va[i] = 0u;
        rx_seen_ = tx_seen_ = rx_put_ = tx_put_ = tx_free_ = tx_bytes_put_ = tx_bytes_free_ = 0u;
        for (uint32_t i = 0; i < kRxRing - 1u; ++i)
            arm(i); /* one slot stays empty: equal indexes mean no buffers */
    }

    /* The card flips the valid bit each time round, starting with 1. */
    static bool written(uint32_t w, uint32_t seen, uint32_t slots) { return (w & 1u) != (seen / slots & 1u); }

    Area rx_buffer(uint32_t i) const {
        const Area &c = mem_.rx[i / kRxChunk];
        const size_t at = static_cast<size_t>(i % kRxChunk) * kRxBuf;
        return {c.va + at, c.pa + at};
    }

    void arm(uint32_t buffer) {
        Entry &d = rx_[rx_put_ % kRxRing];
        const uint64_t pa = rx_buffer(buffer).pa;
        d.w[0] = kRxEntry | kRxBuf << 16;
        d.w[1] = buffer;
        d.w[2] = static_cast<uint32_t>(pa);
        d.w[3] = static_cast<uint32_t>(pa >> 32);
        ++rx_put_;
        if (rx_put_ == 2u * kRxRing) rx_put_ = 0u;
    }

    void ring_done(uint32_t bell, uint32_t seen, uint32_t slots) {
        io.bell(bell * kBellStride,
                kBellDone | kBellMasked | (seen == 0u ? 0u : kBellIndexValid | (seen - 1u) % slots));
    }

    /* Completions first: buffers the card gets before it knows of the room could overrun its completion ring. */
    void tell_rx() {
        ring_done(kRxBell, rx_seen_, kRxDone);
        io.bell(kRxBell * kBellStride, kBellRx | rx_put_ % kRxRing);
    }

    void reclaim() {
        const uint32_t before = tx_seen_;
        for (;;) {
            const Entry &d = tx_done_[tx_seen_ % kTxDone];
            if (!written(d.w[2], tx_seen_, kTxDone)) break;
            dma_read_barrier();
            const uint32_t type = d.w[0] & 0x3Fu;
            if ((type & 1u) != 0u) {
                if (!written(tx_done_[(tx_seen_ + 1u) % kTxDone].w[2], tx_seen_ + 1u, kTxDone)) break;
                ++tx_seen_;
            }
            ++tx_seen_;
            if (type != kDoneTx) continue;
            if ((d.w[2] & 0xFFFEu) != 0u) ++tx_errors;
            const uint32_t gone = (d.w[1] - tx_free_) % (2u * kTxRing); /* slots */
            if (gone == 0u || gone > tx_put_ - tx_free_) {
                ++tx_errors;
                continue;
            }
            tx_free_ += gone;
            tx_bytes_free_ = tx_end_[(tx_free_ - 1u) % kTxRing];
        }
        if (tx_seen_ != before) ring_done(kTxBell, tx_seen_, kTxDone);
    }
};

} // namespace malum::bnxt
