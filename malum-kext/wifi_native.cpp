/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_native.hpp"

#include "board_info.hpp"
#include "cyw43455_firmware.hpp"
#include "vc_mailbox.hpp"
#include "wifi_native_registry.hpp"

namespace ravyn::wifi_native {
namespace {

constexpr uint8_t kClockRequestOff = 0x20;
constexpr uint8_t kAlpRequest = 0x08;
constexpr uint8_t kAlpAvailable = 0x40;
constexpr uint8_t kForceAlp = 0x01;
constexpr uint32_t kChipCommonId = kEnumerationBase;
constexpr uint32_t kChipCommonErom = kEnumerationBase + 0xfcu;

bool str_eq(const char *a, const char *b) noexcept {
    while (*a && *b && *a == *b) {
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool validate_firmware(MmioRegion &firmware, FirmwareDescriptor &descriptor) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *property = kpi_IORegistryEntry_copyProperty(chosen, "pi5-wifi-firmware");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!property) return false;

    bool valid = false;
    if (kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(property), "OSData")) {
        const auto *data = reinterpret_cast<const OSObject *>(property);
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(data));
        valid = decode_firmware_descriptor(bytes, kpi_OSData_getLength(data), descriptor);
    }
    kpi_OSObject_release(property);
    if (!valid) return false;

    // The address and total length were checked against the unmanaged boot reservation.
    // This one boot-lifetime mapping is read only by the driver. Stage-1 cleans it to PoC.
    if (!firmware.map(kFirmwarePa, descriptor.bytes)) return false;
    const uint32_t crc =
        firmware_crc32([&firmware](uint32_t off) { return firmware.rd32(off); }, descriptor.bytes);
    if (crc != descriptor.crc32) {
        klog("[RAVYN-WIFI-NATIVE] firmware checksum mismatch (got=%08x expected=%08x)\n", crc,
             descriptor.crc32);
        return false;
    }
    klog("[RAVYN-WIFI-NATIVE] firmware handoff verified (bin=%u nvram=%u clm=%u crc32=%08x)\n",
         descriptor.binary_bytes, descriptor.nvram_bytes, descriptor.clm_bytes, crc);
    return true;
}

bool alp_on(sdio::Bcm2712Host &host) noexcept {
    uint8_t clock = 0;
    if (!host.write(1, kClockCsr, kClockRequestOff | kAlpRequest)) return false;
    const auto start = now_usec();
    do {
        if (!host.read(1, kClockCsr, clock)) return false;
        if ((clock & 0x3fu) != (kClockRequestOff | kAlpRequest)) return false;
        if (clock & kAlpAvailable) {
            if (!host.write(1, kClockCsr, kClockRequestOff | kForceAlp)) return false;
            udelay(65);
            return true;
        }
        udelay(50);
    } while (now_usec() - start < 15000u);
    return false;
}

bool read_identity(Backplane &bus, WlanCores &cores) noexcept {
    auto read = [&bus](uint32_t addr, uint32_t &value) {
        return addr >= kEnumerationBase && addr < kEnumerationLimit && bus.read32(addr, value);
    };
    uint32_t id = 0;
    if (!read(kChipCommonId, id)) return false;
    const unsigned chip = id & 0xffffu;
    const unsigned revision = (id >> 16) & 0x0fu;
    const unsigned interconnect = id >> 28;
    klog("[RAVYN-WIFI-NATIVE] chipcommon id=%04x rev=%u interconnect=%u (raw=%08x)\n", chip, revision,
         interconnect, id);
    if (chip != 0x4345u || revision != 6u || interconnect != 1u) return false;

    uint32_t erom = 0;
    if (!read(kChipCommonErom, erom) || !read_wlan_cores(read, erom, cores)) {
        klog("[RAVYN-WIFI-NATIVE] unreadable or incomplete AI EROM (PA=%08x)\n", erom);
        return false;
    }
    klog("[RAVYN-WIFI-NATIVE] EROM CR4 rev=%u regs=%08x wrapper=%08x SDIO rev=%u regs=%08x wrapper=%08x\n",
         cores.arm_cr4.revision, cores.arm_cr4.registers, cores.arm_cr4.wrapper, cores.sdio.revision,
         cores.sdio.registers, cores.sdio.wrapper);
    return true;
}

bool identify_chip(sdio::Bcm2712Host &host, Backplane &bus, WlanCores &cores, bool keep_alp) noexcept {
    uint8_t original = 0;
    if (!host.read(1, kClockCsr, original)) return false;
    const bool identified = alp_on(host) && read_identity(bus, cores);
    if ((!identified || !keep_alp) && !host.write(1, kClockCsr, original & 0x3fu)) {
        klog("[RAVYN-WIFI-NATIVE] failed to restore backplane clock request\n");
        return false;
    }
    if (!identified) klog("[RAVYN-WIFI-NATIVE] ALP/backplane identification failed\n");
    return identified;
}

} // namespace

bool selected() noexcept {
    char mode[16]{};
    return kpi_PE_parse_boot_argn("malum_wifi", mode, sizeof(mode)) && str_eq(mode, "native");
}

bool register_wifi() noexcept {
    if (!selected()) return false;
    mbox::Telemetry board{};
    mbox::query_telemetry(board);
    const bool new_style = (board.board_rev & (1u << 23)) != 0u;
    const uint32_t proc = (board.board_rev >> 12) & 0xfu;
    const uint32_t model = (board.board_rev >> 4) & 0xffu;
    if (!new_style || proc != 4u || (model != 0x17u && model != 0x18u && model != 0x19u && model != 0x1au)) {
        klog("[RAVYN-WIFI-NATIVE] unsupported board revision %08x\n", board.board_rev);
        return false;
    }

    MmioRegion firmware;
    FirmwareDescriptor descriptor{};
    if (!validate_firmware(firmware, descriptor)) {
        klog("[RAVYN-WIFI-NATIVE] firmware handoff missing or invalid (pack with --wifi-firmware-dir)\n");
        return false;
    }

    const bool is_d0 = board::is_bcm2712_d0(board.board_rev);
    if (!native::start_native_station(is_d0, firmware, descriptor, identify_chip)) {
        klog("[RAVYN-WIFI-NATIVE] native station initialization failed before IOKit start\n");
        return false;
    }
    return true;
}

} // namespace ravyn::wifi_native
