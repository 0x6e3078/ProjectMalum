#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Lock-free atomic lifecycle state machine for USB mass storage attachments.
 * Prevents hot-unplug deadlocks and slot-reuse races between xHCI teardown and block I/O.
 */

#include <stdint.h>

namespace ravyn::usb_stor {

// The xHCI unplug callback holds the controller lock. It cannot wait for an
// I/O thread that has taken the disk lock and is waiting for the controller.
// A single word binds the transport address, generation and publication phase.
class Attachment {
    enum Phase : uint8_t { Probing = 1, Deferred, Publishing, Live, Cancelled, Removing };
    uint64_t word;
    static constexpr uint64_t phaseMask = 255;

    uint64_t load() const noexcept { return __atomic_load_n(&word, __ATOMIC_ACQUIRE); }
    bool replace(uint64_t before, uint64_t after) noexcept {
        return __atomic_compare_exchange_n(&word, &before, after, false, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE);
    }

  public:
    struct Ticket {
        uint64_t key;
        constexpr uint32_t generation() const noexcept { return static_cast<uint32_t>(key >> 32); }
    };

    static constexpr Ticket ticket(uint32_t generation, uint8_t host, uint8_t slot) noexcept {
        return {(static_cast<uint64_t>(generation) << 32) | (static_cast<uint64_t>(host) << 16) |
                (static_cast<uint64_t>(slot) << 8)};
    }

    bool claim(Ticket id) noexcept { return replace(0, id.key | Probing); }
    bool defer(Ticket id) noexcept { return replace(id.key | Probing, id.key | Deferred); }
    Ticket current() const noexcept { return {__atomic_load_n(&word, __ATOMIC_SEQ_CST) & ~phaseMask}; }

    // A probe needs to issue SCSI commands before it can expose a disk.
    bool permitsTransport(Ticket id) const noexcept {
        const auto snapshot = load();
        const auto phase = snapshot & phaseMask;
        return (snapshot & ~phaseMask) == id.key && phase >= Probing && phase <= Live;
    }

    bool begin(Ticket id, bool deferred) noexcept {
        return replace(id.key | (deferred ? Deferred : Probing), id.key | Publishing);
    }

    bool publish(Ticket id) noexcept { return replace(id.key | Publishing, id.key | Live); }

    bool available(uint32_t generation) const noexcept {
        const auto snapshot = load();
        const auto phase = snapshot & phaseMask;
        return (snapshot >> 32) == generation && (phase == Deferred || phase == Publishing || phase == Live);
    }

    // Only the owner of the unfinished probe or publication may abandon it.
    // End the generation after unregistering any partially published service.
    void abandon(Ticket id) noexcept {
        if (replace(id.key | Probing, 0) || replace(id.key | Publishing, 0)) return;
        replace(id.key | Cancelled, 0);
    }

    template <class Retire> bool detach(uint8_t host, uint8_t slot, Retire retire) noexcept {
        const auto id = current();
        if (id.key != ticket(id.generation(), host, slot).key) return false;
        for (;;) {
            const auto before = load();
            if ((before & ~phaseMask) != id.key) return false;
            switch (before & phaseMask) {
            case Probing:
            case Publishing:
                if (replace(before, id.key | Cancelled)) return true;
                break;
            case Deferred:
            case Live:
                if (!replace(before, id.key | Removing)) break;
                retire();
                replace(id.key | Removing, 0);
                return true;
            default:
                return false;
            }
        }
    }
};

} // namespace ravyn::usb_stor
