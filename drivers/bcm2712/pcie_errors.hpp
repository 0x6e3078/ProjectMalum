#pragma once
/* What PCIe itself has noticed about a link: the error bits of the PCI Express capability and of Advanced Error
 * Reporting, for one end of it. Layout: PCI Express Base Specification. The bits stay set until they are cleared, so
 * they say "since the last clear", not how often.
 *
 * Config has read(off) and write(off, value) for that end's configuration space. All ones means that nobody answered. */

#include <stdint.h>

namespace malum::pcie {

struct LinkErrors {
    bool answered;
    uint16_t link;          /* Link Status: speed in bits 3:0, width in bits 9:4 */
    uint16_t device;        /* Device Status: 1 correctable, 2 non-fatal, 4 fatal, 8 unsupported request */
    uint32_t correctable;   /* AER: kReceiver ... kReplayTimeout; repaired by sending again */
    uint32_t uncorrectable; /* AER: kSurpriseDown, kCompletionTimeout, ... */

    static constexpr uint32_t kReceiver = 1u << 0, kBadTlp = 1u << 6, kBadDllp = 1u << 7,
                              kReplayRollover = 1u << 8, kReplayTimeout = 1u << 12;
    static constexpr uint32_t kDataLink = 1u << 4, kSurpriseDown = 1u << 5, kCompletionTimeout = 1u << 14;

    /* Noise on the wires shows up here, a bug in a driver doesn't. */
    constexpr bool signal() const noexcept {
        return (correctable & (kReceiver | kBadTlp | kBadDllp | kReplayRollover | kReplayTimeout)) != 0u ||
               (uncorrectable & (kDataLink | kSurpriseDown)) != 0u;
    }
    constexpr bool any() const noexcept {
        return correctable != 0u || uncorrectable != 0u || (device & 0xFu) != 0u;
    }
};

/* The PCI Express capability (ID 0x10), or 0. */
template <class Config> uint32_t express_cap(Config &c) noexcept {
    if ((c.read(0x04u) & (1u << 20)) == 0u) return 0u; /* no capability list */
    uint32_t at = c.read(0x34u) & 0xFCu;
    for (uint32_t n = 0u; n < 48u && at >= 0x40u; ++n) {
        const uint32_t head = c.read(at);
        if (head == 0xFFFFFFFFu) return 0u;
        if ((head & 0xFFu) == 0x10u) return at;
        at = (head >> 8) & 0xFCu;
    }
    return 0u;
}

/* The AER capability (extended ID 0x0001), or 0. */
template <class Config> uint32_t aer_cap(Config &c) noexcept {
    uint32_t at = 0x100u;
    for (uint32_t n = 0u; n < 64u && at >= 0x100u; ++n) {
        const uint32_t head = c.read(at);
        if (head == 0u || head == 0xFFFFFFFFu) return 0u;
        if ((head & 0xFFFFu) == 0x0001u) return at;
        at = (head >> 20) & 0xFFCu;
    }
    return 0u;
}

/* Reads the bits, and clears the ones it has read if `clear` is set. */
template <class Config> LinkErrors link_errors(Config &c, bool clear) noexcept {
    LinkErrors e{};
    if (c.read(0x00u) == 0xFFFFFFFFu) return e;
    e.answered = true;
    if (const uint32_t cap = express_cap(c)) {
        const uint32_t dev = c.read(cap + 0x08u); /* Device Control below, Device Status above */
        e.device = static_cast<uint16_t>(dev >> 16);
        e.link = static_cast<uint16_t>(c.read(cap + 0x10u) >> 16);
        if (clear && (e.device & 0xFu)) c.write(cap + 0x08u, (dev & 0xFFFFu) | ((e.device & 0xFu) << 16));
    }
    if (const uint32_t aer = aer_cap(c)) {
        e.uncorrectable = c.read(aer + 0x04u);
        e.correctable = c.read(aer + 0x10u);
        if (clear && e.uncorrectable) c.write(aer + 0x04u, e.uncorrectable);
        if (clear && e.correctable) c.write(aer + 0x10u, e.correctable);
    }
    return e;
}

} // namespace malum::pcie
