// SPDX-License-Identifier: MIT
/* i210_function_altra.hpp as Apple's PCI family and its network driver use it. Prints "ok". */
#include "i210_altra.hpp"
#include "i210_function_altra.hpp"
#include <stdio.h>

using namespace malum::i210_altra;

namespace {

/* Power management at 0x40, MSI at 0x50, MSI-X at 0x70, PCI Express at 0xA0, as on the chip */
constexpr uint32_t chip(uint32_t offset) {
    switch (offset) {
    case 0x00u:
        return 0x15338086u;
    case 0x04u:
        return 0x00100007u;
    case 0x08u:
        return 0x02000003u;
    case 0x0Cu:
        return 0x00800010u;
    case 0x10u:
        return 0x11200000u;
    case 0x18u:
        return 0x00001001u;
    case 0x1Cu:
        return 0x11280000u;
    case 0x2Cu:
        return 0x00018086u;
    case 0x30u:
        return 0xFFF00000u;
    case 0x34u:
        return 0x40u;
    case 0x40u:
        return 0xC8235001u;
    case 0x50u:
        return 0x01807005u;
    case 0x70u:
        return 0x8004A011u;
    case 0xA0u:
        return 0x0002E010u;
    case 0xA8u:
        return 0x00092810u;
    default:
        return 0u;
    }
}
constexpr Function made() {
    Function f{};
    f.describe(chip, malum::pci_altra::express_capability(chip));
    return f;
}
constexpr Function after(uint32_t reg, uint32_t width, uint32_t value) {
    Function f = made();
    f.write(reg, width, value);
    return f;
}

static_assert(ours(2u << 11) && ours(2u << 11 | 1u << 24) && !ours(0u) && !ours(2u << 11 | 1u << 8) &&
              !ours(2u << 11 | 1u << 16));

static_assert(made().read(0u, 4u) == 0x15338086u && made().read(8u, 4u) == 0x02000003u);
static_assert(made().read(0x2Cu, 4u) == 0x00018086u && made().read(0x3Du, 1u) == 1u);
static_assert(made().read(0x0Eu, 1u) == 0u);                                    /* one function */
static_assert(made().read(6u, 2u) == 0x10u && made().read(0x34u, 1u) == 0xA0u); /* only PCI Express, */
static_assert(made().read(0xA0u, 4u) == 0x00020010u && made().read(0xA8u, 2u) == 0x2810u);
static_assert(made().read(0x40u, 4u) == 0u && made().read(0x50u, 4u) == 0u && made().read(0x70u, 4u) == 0u);
static_assert(made().read(0x60u, 1u) == 0u && made().read(0xDCu, 4u) == 0u && made().read(0x100u, 4u) == 0u);

static_assert(after(0x10u, 4u, 0xFFFFFFFFu).read(0x10u, 4u) == 0xFFF00000u); /* how the size is asked */
static_assert(after(0x10u, 4u, 0x11200000u).read(0x10u, 4u) == 0x11200000u);
static_assert(after(0x18u, 4u, 0xFFFFFFFFu).read(0x18u, 4u) == 0u &&
              after(0x30u, 4u, ~0u).read(0x30u, 4u) == 0u);
static_assert(after(0xA8u, 2u, 0u).read(0xA8u, 2u) == 0x2810u);

/* macOS turns DMA on and off. The chip's memory stays on, and its own interrupt off. */
static_assert(made().command() == 0x402u && after(4u, 1u, 6u).command() == 0x406u);
static_assert(after(4u, 2u, 0u).command() == 0x402u && after(4u, 4u, 0xFFFFFFFFu).command() == 0x406u);

/* A frame raises the interrupt at once. Then every tick for 3 ms, and after that every tenth time. */
constexpr bool paced() {
    Pace p;
    uint32_t raised = 0u;
    for (uint32_t i = 0u; i < 3u * kIdleTicks; ++i)
        raised += p.next(0u, 0u);
    if (raised != 3u || p.busy() || !p.next(1u, 0u) || !p.busy()) return false;
    for (uint32_t i = 0u; i < kBusyTicks; ++i)
        if (!p.busy() || !p.next(1u, 0u)) return false;
    if (p.busy() || p.next(1u, 0u) || !p.next(1u, 1u)) return false;
    /* No answer in the middle of traffic: no interrupt, and no busy waiting until the chip is back. */
    if (!p.busy() || p.next(0xFFFFFFFFu, 1u) || p.busy()) return false;
    if (!p.next(2u, 1u) || !p.busy() || p.next(2u, 0xFFFFFFFFu) || p.busy()) return false;
    return p.next(0u, 0u) && p.busy();
}
static_assert(paced());

} // namespace

int main() {
    puts("ok");
}
