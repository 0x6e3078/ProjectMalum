/* Host test driver for the Apple USB path on RP1: emulated PCI config space (apple_usb_bridge.hpp),
 * bounded xHCI handoff (xhci_handoff.hpp) and RP1 MSI-X -> MIP0 routing (rp1_msi.hpp).
 * Cases ported from Pectin PR #19 (github.com/Cosmo/pectin, 0fdb947) by Cosmo; MIT, used with permission. */

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>

#include "apple_usb_bridge.hpp"
#include "rp1_msi.hpp"
#include "xhci_handoff.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

void test_bridge() {
    using namespace ravyn::apple_usb;
    Bridge bridge;
    constexpr unsigned second = 1u << 11;
    for (auto space : {0u, second}) {
        CHECK(bridge.read(space, 0, 4) == 0x00011de4u);
        CHECK(bridge.read(space, 8, 4) == 0x0c033000u);
        CHECK(bridge.read(space, 0x3d, 1) == 1u);
        bridge.write(space, 0, 4, 0);
        CHECK(bridge.read(space, 0, 2) == 0x1de4u);
        bridge.write(space, 4, 2, 0xffff);
        CHECK(bridge.read(space, 4, 2) == 0x0546u);
        bridge.write(space, 0x10, 4, ~0u);
        CHECK(bridge.read(space, 0x10, 4) == 0xfff00000u);
    }
    // No interrupt or start before the configurator has assigned the BAR.
    CHECK(bridge.controller(0) == -1 && bridge.controller(1) == -1);
    bridge.write(0, 0x10, 4, 0x40100000);
    bridge.write(second, 0x10, 4, 0x40000000);
    CHECK(bridge.controller(0) == 1 && bridge.controller(1) == 0);
    CHECK(bridge.controller(2) == -1);
    CHECK(bridge.read(1u << 16, 0, 4) == ~0u);
    CHECK(bridge.read(2u << 11, 0, 2) == 0xffffu);
    CHECK(bridge.read(1u << 8, 0, 1) == 0xffu);
    CHECK(bridge.read(1u << 24, 0, 4) == 0u); // extended config space
    const auto a = Bridge::decode(1u << 16 | second | 1u << 8, 0x44);
    CHECK(a.bus == 1u && a.dev == 1u && a.fn == 1u && a.reg == 0x44u);
    const auto e = Bridge::decode(1u << 24 | second, 0x44); // extended register number bits
    CHECK(e.bus == 0u && e.dev == 1u && e.fn == 0u && e.reg == 0x144u);
}

struct XhciRegs {
    uint32_t data[0x10000 / 4]{};
    unsigned writes{}, calls{};
    uint32_t &at(uint32_t offset) { return data[(offset & 0xfffcu) / 4]; }
    uint32_t rd32(uint32_t offset) {
        ++calls;
        return at(offset);
    }
    void wr32(uint32_t offset, uint32_t value) {
        ++writes;
        at(offset) = value;
    }
};

void test_probe() {
    using namespace ravyn::xhci;
    XhciRegs io;
    for (unsigned length = 0; length < 256; ++length) {
        io.data[0] = 0x01100000u | length;
        io.calls = 0;
        const auto cap = host::probe(io);
        CHECK(cap.valid() == (length >= 32 && length <= 128));
        if (!cap.valid()) CHECK(io.calls == 1u);
    }
    io.data[0] = 0xffff0040u;
    CHECK(!host::probe(io).valid());
    io.data[0] = 0x40u;
    CHECK(!host::probe(io).valid());
    io.data[0] = 0x1100040u;
    for (unsigned i = 0; i <= 0x7ff; ++i) {
        io.data[1] = 0xff0000ffu | (i << 8);
        io.data[6] = 0x567fu;
        const auto cap = host::probe(io);
        CHECK(cap.interrupters == i && cap.runtime == 0x5660u);
    }
    // DWC3 globals: host direction, INCR bursts, AXI pipe limit; nothing on a non-DWC3 controller.
    for (uint32_t family : {0u, 0x5533u, 0x3331u}) {
        XhciRegs d;
        d.data[0] = 0x1100040u;
        d.at(0xc120) = family << 16;
        d.at(0xc110) = d.at(0xc100) = d.at(0xc104) = ~0u;
        const auto caps = host::probe(d);
        CHECK(caps.dwc3() == (family != 0u));
        if (family) {
            CHECK(d.writes == 3u && d.at(0xc110) == 0xffffdfffu);
            CHECK(d.at(0xc100) == 0xffffff0eu && d.at(0xc104) == 0xfffff8ffu);
        } else {
            CHECK(d.writes == 0u);
        }
    }
}

void test_handoff() {
    using namespace ravyn::xhci;
    XhciRegs io;
    io.data[0] = 0x01100040u;
    const auto caps = host::probe(io);
    auto &cmd = io.at(0x40);
    auto &sts = io.at(0x44);
    unsigned elapsed = 0;
    bool progress = false;
    auto delay = [&](unsigned us) {
        elapsed += us;
        if (!progress) return;
        if (us == 100) {
            CHECK(cmd == 0u);
            sts = 1;
        } else if (cmd == 2) {
            cmd = 0;
            sts = 0x801; // HCRST cleared before CNR
        } else {
            sts = 1;
        }
    };
    host::Controller<XhciRegs, decltype(delay)> controller{io, caps, delay};
    cmd = ~0u; // controller gone
    CHECK(!controller.prepareHandoff() && !io.writes);
    cmd = 0x40d;
    sts = 0x800; // not ready
    CHECK(!controller.prepareHandoff() && !io.writes);
    sts = 0x18; // firmware left it running and it never halts: bounded at 20 ms
    CHECK(!controller.prepareHandoff() && elapsed == 20000u && io.writes == 1u && cmd == 0u);
    sts = 1; // halts but the reset never completes: bounded at 500 ms
    elapsed = 0;
    CHECK(!controller.prepareHandoff() && elapsed == 500000u && cmd == 2u);
    sts = 0x18;
    cmd = 0x40d;
    elapsed = 0;
    progress = true;
    CHECK(controller.prepareHandoff() && elapsed == 2100u && sts == 1u && !cmd);
}

struct Regs {
    uint32_t values[0x1000 / 4]{};
    unsigned readOnly = ~0u;
    uint32_t rd32(unsigned offset) const { return values[offset / 4]; }
    void wr32(unsigned offset, uint32_t value) {
        if (offset != readOnly) values[offset / 4] = value;
    }
};

void test_message_window() {
    struct Host {
        uint32_t regs[0x412c / 4]{};
        unsigned writes = 0;
        uint32_t rd32(unsigned offset) const { return regs[offset / 4]; }
        void wr32(unsigned offset, uint32_t value) {
            constexpr unsigned order[] = {0x40f0, 0x40ec, 0x4128, 0x4124};
            CHECK(writes < 4 && offset == order[writes]);
            ++writes;
            regs[offset / 4] = value;
        }
    };
    Host host;
    CHECK(ravyn::rp1::msi::map_message_window(host));
    CHECK(host.rd32(0x40ec) == 0xfffff01cu && host.rd32(0x40f0) == 0xffu);
    CHECK(host.rd32(0x4124) == 0x130001u && host.rd32(0x4128) == 0x10u);
    for (unsigned offset : {0x40ecu, 0x40f0u, 0x4124u, 0x4128u}) {
        Host busy;
        busy.regs[offset / 4] = 1;
        CHECK(!ravyn::rp1::msi::map_message_window(busy) && !busy.writes);
    }
}

void test_msix_routing() {
    using namespace ravyn::rp1::msi;
    Regs table, apbs, mip;
    for (unsigned i = 0; i < 64; ++i)
        table.wr32(i * 16 + 12, 1);
    mip.wr32(0x40, ~0u);
    mip.wr32(0x50, ~0u);
    // The header's level-triggered GPIO bank 0 (line 0 -> vector 0).
    CHECK(program(table, apbs, mip, 64, 0, 0, Trigger::level));
    // Too few entries for usb0's four event rings.
    CHECK(!program(table, apbs, mip, 33, usb0, usb0, Trigger::edge, usbLines));
    CHECK(table.rd32(16 * usb0 + 12) == 1u);
    // An entry that refuses to unmask rolls back every entry of this call and enables no source.
    table.readOnly = 16 * 33 + 12;
    CHECK(!program(table, apbs, mip, 64, usb0, usb0, Trigger::edge, usbLines));
    for (unsigned i = 31; i <= 34; ++i)
        CHECK(table.rd32(16 * i + 12) == 1u && apbs.rd32(0x808 + 4 * i) == 0u);
    CHECK(apbs.rd32(0x808) == 9u);
    table.readOnly = ~0u;
    CHECK(program(table, apbs, mip, 64, usb0, usb0, Trigger::edge, usbLines));
    CHECK(program(table, apbs, mip, 64, usb1, usb1, Trigger::edge, usbLines));
    CHECK(program(table, apbs, mip, 64, 45, 5, Trigger::level));
    CHECK(intid(usb0) == 191u && intid(usb1) == 196u);
    for (auto line : {31u, 32u, 33u, 34u, 36u, 37u, 38u, 39u}) {
        CHECK(table.rd32(16 * line) == 0xfffff000u && table.rd32(16 * line + 4) == 0xffu);
        CHECK(table.rd32(16 * line + 8) == (line < 35 ? 31u : 36u) && table.rd32(16 * line + 12) == 0u);
        // Edge: IACK_EN cleared, source enabled without it.
        CHECK(apbs.rd32(0xc08 + 4 * line) == 8u && apbs.rd32(0x808 + 4 * line) == 1u);
    }
    CHECK(table.rd32(16 * 30 + 12) == 1u && table.rd32(16 * 35 + 12) == 1u && table.rd32(16 * 40 + 12) == 1u);
    CHECK(apbs.rd32(0x808) == 9u && apbs.rd32(0x808 + 4 * 45) == 9u);
    CHECK(table.rd32(16 * 45 + 8) == 5u);
    // Vectors 0, 5 in MIP0 bank 0 and 36 in bank 1: host edge config, unmasked for the host, VPU masked.
    CHECK(mip.rd32(0x20) == 0x80000021u && mip.rd32(0x30) == 0x10u);
    CHECK(mip.rd32(0x40) == ~0x80000021u && mip.rd32(0x50) == ~0x10u);
    CHECK(mip.rd32(0x60) == 0x80000021u && mip.rd32(0x70) == 0x10u);
    CHECK(!program(table, apbs, mip, 64, usb0, 1, Trigger::edge)); // already live
    CHECK(!program(table, apbs, mip, 36, 36, 36, Trigger::edge));  // past the table
    CHECK(!program(table, apbs, mip, 64, 1, 64, Trigger::edge));   // no such vector
    apbs.wr32(8 + 4, 1);
    CHECK(!program(table, apbs, mip, 64, 1, 1, Trigger::edge)); // source already enabled by someone else
}

} // namespace

int main(int argc, char **argv) {
    const std::string which = argc > 1 ? argv[1] : "all";
    if (which == "all" || which == "bridge") test_bridge();
    if (which == "all" || which == "probe") test_probe();
    if (which == "all" || which == "handoff") test_handoff();
    if (which == "all" || which == "message_window") test_message_window();
    if (which == "all" || which == "msix_routing") test_msix_routing();
    return g_failures ? 1 : 0;
}
