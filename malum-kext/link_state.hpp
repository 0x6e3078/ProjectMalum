#pragma once
/* Pure BCM54213PE PHY link-poll state machine shared by eth_rp1_macb.cpp and the host tests.
 * Register/bits: BMSR (reg 1) bit 2 = link status, latch-low per IEEE 802.3 so the driver reads it
 * twice; Broadcom BCM54213PE Auxiliary Status Summary (reg 0x19) bits [10:8] = HCD, as noted in
 * eth_rp1_macb.cpp and the bcm2712-rpi-5-b.dts ethernet-phy@1 binding. */

#include <stdint.h>

namespace ravyn::link {

struct State {
    bool up;
    uint32_t speed_mbps;
    bool full_duplex;
    bool mdio_fault;
};

struct Step {
    State state;
    bool changed;   /* MAC configuration and reported baud rate must be updated */
    bool log;       /* the link state or MDIO fault state changed */
    bool link_down; /* state.up is false */
    bool fault;     /* BMSR read failed or returned all ones */
};

/* BCM54213PE Auxiliary Status Summary (reg 0x19) bits [10:8] = HCD. */
constexpr bool decode_aux(int aux, uint32_t &speed_mbps, bool &full_duplex) noexcept {
    if (aux < 0) return false;
    switch ((static_cast<uint32_t>(aux) >> 8) & 0x7u) {
    case 7u:
        speed_mbps = 1000u;
        full_duplex = true;
        return true;
    case 6u:
        speed_mbps = 1000u;
        full_duplex = false;
        return true;
    case 5u:
        speed_mbps = 100u;
        full_duplex = true;
        return true;
    case 3u:
        speed_mbps = 100u;
        full_duplex = false;
        return true;
    case 2u:
        speed_mbps = 10u;
        full_duplex = true;
        return true;
    case 1u:
        speed_mbps = 10u;
        full_duplex = false;
        return true;
    default:
        speed_mbps = 1000u;
        full_duplex = true;
        return true;
    }
}

/* One poll of the PHY. A failed or all-ones BMSR read takes the same down transition as a
 * readable link loss while preserving the last speed/duplex; repeated failures stay quiet
 * until the link state actually changes again. */
constexpr Step step(const State &prev, int bmsr, int aux) noexcept {
    if (bmsr < 0 || (bmsr & 0xFFFF) == 0xFFFF) {
        State next = prev;
        next.up = false;
        next.mdio_fault = true;
        if (!next.speed_mbps) next.speed_mbps = 1000u;
        const bool fault_started = !prev.mdio_fault;
        const bool changed = prev.up || fault_started || next.speed_mbps != prev.speed_mbps;
        return {next, changed, changed, true, true};
    }
    const bool up = (bmsr & 0x0004) != 0;
    uint32_t spd = prev.speed_mbps ? prev.speed_mbps : 1000u;
    bool fdx = prev.full_duplex;
    if (up) {
        uint32_t aux_spd = 0;
        bool aux_fdx = false;
        if (decode_aux(aux, aux_spd, aux_fdx)) {
            spd = aux_spd;
            fdx = aux_fdx;
        }
    }
    const State next{up, spd, fdx, false};
    const bool changed = (up != prev.up) || (spd != prev.speed_mbps) || (fdx != prev.full_duplex);
    return {next, changed, changed, !up, false};
}

/* IOKit IONetworkController IOLinkStatus bits: bit 0 = kIONetworkLinkValid (1),
 * bit 1 = kIONetworkLinkActive (2). */
struct RegistryLinkProps {
    uint64_t status;
    uint64_t speed_bps;
};

constexpr RegistryLinkProps registry_link_props(bool up, uint32_t speed_mbps) noexcept {
    if (!up) return {1ULL, 0ULL};
    return {3ULL, static_cast<uint64_t>(speed_mbps) * 1000000ULL};
}

/* Poll quickly (200 ms) while link is negotiating after reset, then relax to 2 s steady-state. */
inline constexpr uint64_t kPollIntervalNegotiatingUs = 200000ULL;
inline constexpr uint64_t kPollIntervalUpUs = 2000000ULL;

constexpr uint64_t poll_interval_us(bool up) noexcept {
    return up ? kPollIntervalUpUs : kPollIntervalNegotiatingUs;
}

} // namespace ravyn::link
