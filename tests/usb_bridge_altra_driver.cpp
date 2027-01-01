// SPDX-License-Identifier: MIT
/* usb_bridge_altra.hpp as Apple's PCI family uses it. Prints "ok". */
#include "usb_bridge_altra.hpp"
#include <stdio.h>

using namespace malum::usb_altra;

namespace {

constexpr Bridge made() {
    Bridge b{};
    b.describe(0x30421B21u, 0x0C033001u, 0x11300000u, 0x12345678u);
    return b;
}
constexpr uint32_t after(uint32_t offset, uint32_t width, uint32_t value, uint32_t space = 0u) {
    Bridge b = made();
    b.write(space, offset, width, value);
    return b.read(0u, offset & 0xFCu, 4u);
}

static_assert(made().read(0u, 0u, 4u) == 0x30421B21u && made().read(0u, 2u, 2u) == 0x3042u);
static_assert(made().read(0u, 8u, 4u) == 0x0C033001u && made().read(0u, 0xBu, 1u) == 0x0Cu);
static_assert(made().read(0u, 0x2Cu, 4u) == 0x12345678u);
static_assert(made().read(0u, 0x3Du, 1u) == 1u && made().read(0u, 0x60u, 1u) == 0x30u);
static_assert(made().read(0u, 0x34u, 4u) == 0u && made().read(0u, 6u, 2u) == 0u); /* no capabilities */
static_assert(made().read(1u << 24, 0u, 4u) == 0u);                               /* nor extended ones */
static_assert(made().read(1u << 8, 0u, 4u) == 0xFFFFFFFFu && made().read(1u << 11, 0u, 2u) == 0xFFFFu &&
              made().read(1u << 16, 0u, 1u) == 0xFFu); /* other functions, devices, buses */

static_assert(after(0x10u, 4u, 0xFFFFFFFFu) == 0xFFF00000u); /* how the size is asked */
static_assert(after(0x10u, 4u, 0x11300000u) == 0x11300000u);
static_assert(after(4u, 2u, 0xFFFFu) == 0x0546u && after(0u, 4u, 0u) == 0x30421B21u);
static_assert(after(0x3Cu, 1u, 0x42u) == 0x0142u && after(0x3Du, 1u, 0x42u) == 0x0100u);
static_assert(after(0x10u, 4u, 0u, 1u << 11) == 0x11300000u && after(0x10u, 4u, 0u, 1u << 24) == 0x11300000u);

static_assert(wants_interrupt(5u, 3u) && !wants_interrupt(1u, 3u) && !wants_interrupt(5u, 2u) &&
              !wants_interrupt(5u, 1u));
static_assert(!wants_interrupt(0xFFFFFFFFu, 3u) && !wants_interrupt(5u, 0xFFFFFFFFu));

} // namespace

int main() {
    puts("ok");
}
