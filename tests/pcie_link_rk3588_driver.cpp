// SPDX-License-Identifier: MIT
/* drivers/experimental/rk3588/pcie_link_rk3588.hpp with made-up configuration spaces, and when the controller has power;
 * tests/test_rk3588_boot.py */
#include "pcie_link_rk3588.hpp"
#include "rk3588_power_proto.hpp"

#include <cstdio>
#include <map>

using Space = std::map<uint32_t, uint32_t>;

static bool is(const Space &space, uint8_t gen, uint8_t width) {
    unsigned reads = 0;
    const auto link = malum::pcie::link_of([&](uint32_t at) {
        ++reads;
        const auto it = space.find(at);
        return it == space.end() ? 0u : it->second;
    });
    return link.gen == gen && link.width == width && reads < 100;
}

/* PD_PCIE (bit 22) is inside PD_PHP (20), whose bus must not be idle (21 of the other register). PD_GMAC (21) does not matter. */
using malum::rk3588_power::kPcie, malum::rk3588_power::reachable;
static_assert(reachable(kPcie, 1u << 22 | 1u << 20, 0u) && reachable(kPcie, ~0u, ~(1u << 21)));
static_assert(!reachable(kPcie, 1u << 22, 0u) && !reachable(kPcie, 1u << 20 | 1u << 21, 0u) &&
              !reachable(kPcie, 0u, 0u));
static_assert(!reachable(kPcie, ~0u, 1u << 21));
/* As read on an Orange Pi 5 Plus: only the reset tells whether U-Boot has started the controller. */
using malum::rk3588_power::pcie_started;
static_assert(!pcie_started(0xfff70001u, 0x00021fffu, 0x0000e000u));
static_assert(pcie_started(0xfff70001u, 0x00021fffu, 0x0000c000u) && !pcie_started(0u, 0u, 0u));

int main() {
    /* A port as the RK3588's: power management at 0x40, MSI at 0x50, PCI Express at 0x70, whose link has status 0x43 */
    const Space port{{0x00, 0x35881d87}, {0x04, 0x00100406}, {0x34, 0x40},      {0x40, 0x00035001},
                     {0x50, 0x00007005}, {0x70, 0x0042b010}, {0x80, 0x70430000}};
    Space without = port, down = port, gone = port, loop = port;
    without[0x04] = 0x00000406;
    down[0x80] = 0x00010000;
    gone[0x80] = 0x10110010; /* as read on an Orange Pi 5 Plus after the port has cut the link: a width, and no link */
    loop[0x50] = 0x00004005; /* back to 0x40 */
    const bool ok = is(port, 3, 4) && is(without, 0, 0) && is(down, 0, 0) && is(gone, 0, 0) &&
                    is(loop, 0, 0) &&
                    is({{0x00, 0xffffffff}, {0x04, 0xffffffff}, {0x34, 0xffffffff}}, 0, 0) && is({}, 0, 0);
    std::puts(ok ? "ok" : "FAILED");
    return !ok;
}
