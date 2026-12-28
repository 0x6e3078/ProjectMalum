#pragma once
/* Packets from macOS waiting for the radio, and the priority they are sent with. */

#include "cyw43455_scan.hpp"

namespace malum::wifi_native {

// One ring for each of macOS's transmit queues, served in turn. With a single ring, a large upload filled it alone:
// macOS offers a refused packet again only when another packet of the same queue completes, so a lone DNS query or
// voice packet could stay behind. It also had to wait for everything in front of it.
template <typename Packet, unsigned Rings, unsigned Size> class TxRings {
  public:
    bool push(unsigned ring, Packet *packet) noexcept {
        if (ring >= Rings || rings_[ring].count == Size) return false;
        auto &r = rings_[ring];
        r.packets[(r.head + r.count++) % Size] = packet;
        ++count_;
        return true;
    }
    // The next packet. It stays the next one until pop().
    Packet *front() noexcept {
        if (!count_) return nullptr;
        while (!rings_[turn_].count)
            turn_ = (turn_ + 1) % Rings;
        return rings_[turn_].packets[rings_[turn_].head];
    }
    void pop() noexcept {
        if (!front()) return;
        auto &r = rings_[turn_];
        r.packets[r.head] = nullptr;
        r.head = (r.head + 1) % Size;
        --r.count;
        --count_;
        turn_ = (turn_ + 1) % Rings;
    }
    unsigned pop_batch(Packet **out, uint8_t *out_ring, unsigned max_count) noexcept {
        unsigned n = 0;
        while (n < max_count && count_) {
            Packet *pkt = front();
            out[n] = pkt;
            out_ring[n] = static_cast<uint8_t>(turn_);
            pop();
            ++n;
        }
        return n;
    }
    void push_front(unsigned ring, Packet *packet) noexcept {
        if (ring >= Rings || rings_[ring].count == Size) return;
        auto &r = rings_[ring];
        r.head = (r.head + Size - 1) % Size;
        r.packets[r.head] = packet;
        ++r.count;
        ++count_;
    }
    unsigned count() const noexcept { return count_; }

  private:
    struct Ring {
        Packet *packets[Size];
        unsigned head, count;
    };
    Ring rings_[Rings]{};
    unsigned turn_ = 0, count_ = 0;
};

// 802.1D priority from the DSCP field (RFC 8325): 1 background, 5 video, 6 voice, 0 for everything else.
constexpr uint8_t frame_priority(ByteView frame) noexcept {
    if (frame.count < 16) return 0;
    const unsigned type = (frame.bytes[12] << 8) | frame.bytes[13];
    unsigned dscp = 0;
    if (type == 0x0800)
        dscp = frame.bytes[15] >> 2;
    else if (type == 0x86dd)
        dscp = ((frame.bytes[14] & 15u) << 2) | (frame.bytes[15] >> 6);
    if (dscp == 8 || dscp == 1) return 1;
    if (dscp == 44 || dscp >= 46) return 6;
    return dscp >= 24 ? 5 : 0;
}

// The firmware's flow-control bit for a priority. It numbers best effort 2 and "none" 0.
constexpr unsigned priority_flow_bit(uint8_t priority) noexcept {
    return priority == 0 || priority == 2 ? priority ^ 2u : priority;
}

} // namespace malum::wifi_native
