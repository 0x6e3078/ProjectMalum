#pragma once
/* RP1 MSI-X -> BCM2712 MIP0 routing, shared by the 40-pin header and Apple's xHCI driver.
 * Ported from Pectin (github.com/Cosmo/pectin, PR #19 0fdb947) by Cosmo; MIT, used with permission.
 * Register layout: RP1 peripherals datasheet section 6.2 and docs/APPLE-USB-STACK.md. */
#include <stdint.h>

namespace malum::rp1::msi {
/* RP1 interrupt lines of each xHCI controller's first event ring; each controller has usbLines of them. */
inline constexpr unsigned usb0 = 31, usb1 = 36, usbLines = 4;
/* MIP0 vector n is GIC SPI 128 + n, INTID 160 + n. */
constexpr unsigned intid(unsigned vector) noexcept {
    return 160 + vector;
}
enum class Trigger { edge, level };

/* One-time MSI-X enable on the RP1 endpoint at `base` (its translated BAR1). Idempotent. */
bool prepare(uint64_t base) noexcept;
/* Route RP1 lines [line, line + lines) to MIP0 `vector` and register that SPI with the EL2 relay. */
bool route(unsigned line, unsigned vector, Trigger trigger, unsigned lines = 1) noexcept;
/* Re-arm a level-triggered line after its handler removed the condition. */
void acknowledge(unsigned line) noexcept;

// The PCIe inbound window and every MSI-X entry use the same MIP0 address.
inline constexpr uint64_t messageAddress = 0xff'ffff'f000;
// PCIe1 sends the same address to MIP1, through its own window (Pectin b4afe8d).
inline constexpr uint64_t mipBase = 0x10'0013'0000, mip1Base = 0x10'0013'1000;
inline constexpr uint32_t mipSize = 0xc0;
inline constexpr unsigned vectorCount = 64;
/* MIP1 hands vectors 8 to 15 to GIC SPI 255 to 262. The NVMe drive has the first; its MSI data is the vector. */
inline constexpr unsigned nvmeVector = 8, nvmeIntid = 32 + 247 + nvmeVector;

/* RC_BAR7 offsets and remapEnable: worproject/edk2-platforms Bcm2712Pcie.h (BSD-2-Clause-Patent). */
namespace window {
inline constexpr unsigned configLo = 0x40ec, configHi = 0x40f0, remapLo = 0x4124, remapHi = 0x4128;
inline constexpr uint32_t size4K = 0x1c, remapEnable = 1;
} // namespace window

// BAR7 maps the 4 KiB MSI page. BCM2712 uses a special size code for this aperture. Program both high
// words before the low words, so the window only goes live once complete. Never overwrite a window in use.
template <class IO> bool map_message_window(IO &host, uint64_t mip = mipBase) noexcept {
    using namespace window;
    constexpr uint32_t config = uint32_t(messageAddress) | size4K;
    const uint32_t remap = uint32_t(mip) | remapEnable;
    if (host.rd32(configLo) || host.rd32(configHi) || host.rd32(remapLo) || host.rd32(remapHi)) return false;
    host.wr32(configHi, uint32_t(messageAddress >> 32));
    host.wr32(configLo, config);
    host.wr32(remapHi, uint32_t(mip >> 32));
    host.wr32(remapLo, remap);
    return host.rd32(configLo) == config && host.rd32(configHi) == uint32_t(messageAddress >> 32) &&
           host.rd32(remapHi) == uint32_t(mip >> 32) && host.rd32(remapLo) == remap;
}

namespace msix {
inline constexpr unsigned stride = 16, addressLo = 0, addressHi = 4, data = 8, vectorControl = 12;
inline constexpr uint32_t masked = 1;
constexpr unsigned control(unsigned line) noexcept {
    return stride * line + vectorControl;
}
} // namespace msix

/* RP1 PCIe APB slave: one MSIX_CFG word per line, with set/clear aliases. */
namespace apbs {
inline constexpr unsigned set = 0x800, clear = 0xc00;
constexpr unsigned config(unsigned line) noexcept {
    return 0x08 + 4 * line;
}
inline constexpr uint32_t enable = 1, iack = 1u << 2, iackEnable = 1u << 3;
} // namespace apbs

namespace mip0 {
inline constexpr unsigned hostConfig = 0x20, hostMask = 0x40, vpuMask = 0x60;
inline constexpr unsigned bankStride = 0x10, bankWidth = 32;
} // namespace mip0

// The MIP passes `vector` to the host as an edge, and not to the VPU.
template <class IO> void accept(IO &mip, unsigned vector) noexcept {
    const unsigned bank = (vector / mip0::bankWidth) * mip0::bankStride;
    const uint32_t mask = 1u << (vector % mip0::bankWidth);
    mip.wr32(mip0::vpuMask + bank, mip.rd32(mip0::vpuMask + bank) | mask);
    mip.wr32(mip0::hostConfig + bank, mip.rd32(mip0::hostConfig + bank) | mask);
    mip.wr32(mip0::hostMask + bank, mip.rd32(mip0::hostMask + bank) & ~mask);
}

// Each controller shares one GIC vector across its event rings. Enable RP1 sources only after every
// MSI-X entry has accepted the new route; on failure re-mask everything this call touched.
template <class IO>
bool program(IO &table, IO &bridge, IO &mip, unsigned entries, unsigned line, unsigned vector,
             Trigger trigger, unsigned lines = 1) noexcept {
    if (!lines || lines > entries || line > entries - lines || vector >= vectorCount) return false;
    for (unsigned i = line; i < line + lines; ++i) {
        if (!(table.rd32(msix::control(i)) & msix::masked) || (bridge.rd32(apbs::config(i)) & apbs::enable))
            return false;
    }
    accept(mip, vector);

    for (unsigned i = line; i < line + lines; ++i) {
        const unsigned offset = msix::stride * i;
        table.wr32(offset + msix::addressLo, uint32_t(messageAddress));
        table.wr32(offset + msix::addressHi, uint32_t(messageAddress >> 32));
        table.wr32(offset + msix::data, vector);
        if (trigger == Trigger::edge) bridge.wr32(apbs::clear + apbs::config(i), apbs::iackEnable);
        table.wr32(msix::control(i), 0);
        if (table.rd32(msix::control(i)) & msix::masked) {
            for (unsigned j = line; j <= i; ++j)
                table.wr32(msix::control(j), msix::masked);
            return false;
        }
    }
    const auto flags = apbs::enable | (trigger == Trigger::level ? apbs::iackEnable : 0);
    for (unsigned i = line; i < line + lines; ++i)
        bridge.wr32(apbs::set + apbs::config(i), flags);
    return true;
}
} // namespace malum::rp1::msi
