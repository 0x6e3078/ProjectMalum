/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* Reset, RAM-size and CLM download steps follow Linux brcmfmac, (c) Broadcom Corporation, ISC: licenses/broadcom-isc.txt. */
#include "cyw43455_firmware.hpp"
#include "cyw43455_nvram.hpp"
#include "cyw43455_link.hpp"

namespace malum::wifi_native {

using sdio::AddressMode;
using sdio::Direction;
using sdio::TransferMode;

namespace {
// This diagnostic runs once per boot. Favor code size in the shared RX cave.
constexpr uint32_t kWindowBytes = 0x8000;
constexpr uint32_t kBackplaneAddress = 0x8000;
constexpr uint32_t kWindowLow = 0x1000a;
constexpr uint32_t kTcmBase = 0x198000;
constexpr uint32_t kTcmLimit = 0x400000;
constexpr uint32_t kIoControl = 0x408;
constexpr uint32_t kResetControl = 0x800;
constexpr uint32_t kClock = 1;
constexpr uint32_t kForceGatedClocks = 2;
constexpr uint32_t kCpuHalt = 0x20;
constexpr uint32_t kPhyClock = 4;
constexpr uint32_t kPhyReset = 8;
constexpr uint32_t kIntStatus = 0x20;
constexpr uint32_t kIntMask = 0x24;
constexpr uint32_t kToBackplaneData = 0x48;
constexpr uint32_t kHostInterrupts = 0xf0u | (1u << 29);
constexpr uint32_t kSdpcmVersion = 4;
constexpr uint32_t kChunk = 4096;

// These early-boot polling loops share the kernel's timebase conversion.
[[gnu::noinline]] uint64_t probe_usec() noexcept {
    return now_usec();
}
[[gnu::noinline]] void probe_delay(uint32_t usec) noexcept {
    udelay(usec);
}

[[clang::minsize]] void boot_bytes(const MmioRegion &region, uint32_t offset, uint8_t *dest,
                                   uint32_t size) noexcept {
    boot::copy_bytes([&region](uint32_t off) { return region.rd32(off); }, offset, dest, size);
}

[[gnu::cold, clang::minsize]] bool read_wifi_mac(uint8_t (&mac)[6]) noexcept {
    IORegistryEntry *chosen = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/chosen"));
    if (!chosen) return false;
    OSObject *property = kpi_IORegistryEntry_copyProperty(chosen, "firmware-fdt");
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(chosen));
    if (!property) return false;
    uint64_t pa = 0;
    uint32_t size = 0;
    if (kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(property), "OSData")) {
        const auto *data = reinterpret_cast<const OSObject *>(property);
        const auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(data));
        if (bytes && kpi_OSData_getLength(data) == 16 && !load_le32(bytes + 12)) {
            pa = load_le32(bytes) | (static_cast<uint64_t>(load_le32(bytes + 4)) << 32);
            size = load_le32(bytes + 8);
        }
    }
    kpi_OSObject_release(property);
    constexpr uint64_t kFdtEnd = 0x40080000;
    if (!pa || (pa & 7u) || size < kFirmwareFdtHeader || size > kFirmwareFdtMax ||
        pa > kFdtEnd - ((size + 3u) & ~3u))
        return false;
    MmioRegion fdt;
    if (!fdt.map(pa, size)) return false;
    auto *copy = static_cast<uint8_t *>(kpi_IOMallocData(size));
    if (!copy) return false;
    boot_bytes(fdt, 0, copy, size);
    const bool found = wifi_mac_from_fdt(copy, size, mac);
    kpi_IOFreeData(copy, size);
    return found;
}

[[gnu::cold, clang::minsize]] bool assert_reset(Backplane &bus, uint32_t wrapper, uint32_t before,
                                                uint32_t during) noexcept {
    constexpr uint32_t forced = kClock | kForceGatedClocks;
    uint32_t value = 0;
    if (!bus.read32(wrapper + kResetControl, value)) return false;
    if (!(value & 1u)) {
        if (!bus.write32(wrapper + kIoControl, forced | before) || !bus.read32(wrapper + kIoControl, value) ||
            !bus.write32(wrapper + kResetControl, 1))
            return false;
        probe_delay(15);
        const auto start = probe_usec();
        do {
            if (!bus.read32(wrapper + kResetControl, value)) return false;
            if (value & 1u) break;
            probe_delay(10);
        } while (probe_usec() - start < 300);
        if (!(value & 1u)) return false;
    }
    return bus.write32(wrapper + kIoControl, forced | during) && bus.read32(wrapper + kIoControl, value);
}

[[gnu::cold, clang::minsize]] bool reset_cr4(Backplane &bus, uint32_t wrapper, uint32_t before,
                                             uint32_t halt) noexcept {
    if (!assert_reset(bus, wrapper, before, halt)) return false;
    uint32_t value = 0;
    for (unsigned i = 0; i < 50; ++i) {
        if (!bus.read32(wrapper + kResetControl, value)) return false;
        if (!(value & 1u)) {
            return bus.write32(wrapper + kIoControl, kClock | halt) &&
                   bus.read32(wrapper + kIoControl, value) &&
                   (value & (kClock | kCpuHalt)) == (kClock | halt);
        }
        if (!bus.write32(wrapper + kResetControl, 0)) return false;
        probe_delay(50);
    }
    return false;
}

[[gnu::cold, clang::minsize]] uint32_t tcm_size(Backplane &bus, uint32_t cr4) noexcept {
    uint32_t cap = 0;
    if (!bus.read32(cr4 + 0x04, cap)) return 0;
    const unsigned banks = (cap & 15u) + ((cap >> 4) & 15u);
    uint32_t total = 0;
    for (unsigned bank = 0; bank < banks; ++bank) {
        uint32_t info = 0;
        if (!bus.write32(cr4 + 0x40, bank) || !bus.read32(cr4 + 0x44, info)) return 0;
        total += ((info & 0x7fu) + 1u) * ((info & 0x200u) ? 1024u : 8192u);
    }
    return total <= kTcmLimit ? total : 0;
}

[[gnu::noinline, clang::minsize]] bool same_bytes(const uint8_t *left, const uint8_t *right,
                                                  uint32_t size) noexcept {
    for (uint32_t i = 0; i < size; ++i)
        if (left[i] != right[i]) return false;
    return true;
}

[[gnu::cold, clang::minsize]] bool write_verify(Backplane &bus, uint32_t address, uint8_t *data,
                                                uint8_t *readback, uint32_t bytes) noexcept {
    if (bus.transfer(Direction::Write, address, data, bytes) &&
        bus.transfer(Direction::Read, address, readback, bytes) && same_bytes(data, readback, bytes))
        return true;
    klog("[MALUM-WIFI-NATIVE] TCM write/readback failed (address=%08x bytes=%u)\n", address, bytes);
    return false;
}

[[gnu::cold, clang::minsize]] bool upload(Backplane &bus, const MmioRegion &firmware,
                                          const FirmwareDescriptor &descriptor, uint32_t ram,
                                          const uint8_t (&mac)[6]) noexcept {
    constexpr uint32_t bytes = 2u * kChunk;
    auto *scratch = static_cast<uint8_t *>(kpi_IOMallocData(bytes));
    if (!scratch) return false;
    auto *readback = scratch + kChunk;
    boot_bytes(firmware, descriptor.binary_bytes, scratch, descriptor.nvram_bytes);
    const uint32_t vars = pack_nvram(readback, kChunk, scratch, descriptor.nvram_bytes, mac);
    // F1 backplane transfers are padded to whole words. Keep both writes inside TCM
    // and ensure the end-of-RAM NVRAM token has no intervening padding.
    const uint32_t code_end = (descriptor.binary_bytes + 3u) & ~3u;
    bool ok = vars && vars <= ram && code_end <= ram - vars;
    if (ok)
        ok = write_verify(bus, kTcmBase + ram - vars, readback, scratch, vars);
    else
        klog("[MALUM-WIFI-NATIVE] NVRAM invalid or image exceeds TCM (bin=%u nvram=%u ram=%u)\n",
             descriptor.binary_bytes, vars, ram);
    for (uint32_t offset = 0; ok && offset < descriptor.binary_bytes; offset += kChunk) {
        const uint32_t remaining = descriptor.binary_bytes - offset;
        const uint32_t part = remaining < kChunk ? remaining : kChunk;
        const uint32_t padded = (part + 3u) & ~3u;
        boot_bytes(firmware, offset, scratch, part);
        for (uint32_t i = part; i < padded; ++i)
            scratch[i] = 0;
        ok = write_verify(bus, kTcmBase + offset, scratch, readback, padded);
    }
    kpi_IOFreeData(scratch, bytes);
    if (ok)
        klog("[MALUM-WIFI-NATIVE] TCM readback verified (bin=%u packed_nvram=%u)\n", descriptor.binary_bytes,
             vars);
    return ok;
}

// Move test data through chip RAM both ways. The CPU inside the chip is halted and its firmware is not loaded
// yet, so the RAM is free.
[[gnu::cold, clang::minsize]] bool link_is_clean(Backplane &bus, uint8_t *out, uint8_t *in,
                                                 uint32_t bytes) noexcept {
    for (uint32_t round = 0; round < 32u; ++round) {
        for (uint32_t i = 0; i < bytes; i += 4)
            store_le32(out + i, link_pattern(round, i / 4));
        const uint32_t address = kTcmBase + (round % 8u) * bytes;
        if (!bus.transfer(Direction::Write, address, out, bytes) ||
            !bus.transfer(Direction::Read, address, in, bytes) || !same_bytes(out, in, bytes))
            return false;
    }
    return true;
}

// Returns false only if the link could not be put back to 50 MHz high speed after a failed check.
[[gnu::cold, clang::minsize]] bool try_ddr50(sdio::Bcm2712Host &host, Backplane &bus) noexcept {
    constexpr uint32_t bytes = 2048;
    auto *memory = host.ddr50_offered() ? static_cast<uint8_t *>(kpi_IOMallocData(2 * bytes)) : nullptr;
    bool usable = true;
    for (unsigned timing = 0; memory && usable && !host.ddr50() && timing < 2; ++timing) {
        const bool clean = host.enter_ddr50(timing != 0) && link_is_clean(bus, memory, memory + bytes, bytes);
        klog("[MALUM-WIFI-NATIVE] DDR50 link check %s (1.8 V timing=%u)\n", clean ? "passed" : "failed",
             timing);
        if (!clean) usable = host.leave_ddr50();
    }
    host.link_tested();
    if (memory) kpi_IOFreeData(memory, 2 * bytes);
    if (!host.ddr50()) {
        host.fast().ban(kFastDdr50);
        klog("[MALUM-WIFI-NATIVE] DDR50 not used (offered=%u)\n", host.ddr50_offered());
    }
    return usable;
}

[[gnu::cold, clang::minsize]] bool force_ht(sdio::Bcm2712Host &host) noexcept {
    constexpr uint8_t request = 0x10, force = 0x02, ready = 0xc0;
    if (!host.write(1, kClockCsr, request)) return false;
    const auto start = probe_usec();
    do {
        uint8_t clock = 0;
        if (!host.read(1, kClockCsr, clock)) return false;
        if ((clock & ready) == ready) return host.write(1, kClockCsr, request | force);
        kpi_IOSleep(1);
    } while (probe_usec() - start < 1000000);
    return false;
}

[[gnu::cold, clang::minsize]] bool load_clm(ControlLink &link, const MmioRegion &firmware,
                                            const FirmwareDescriptor &descriptor) noexcept {
    constexpr uint32_t header_bytes = 12, chunk = 400;
    uint8_t buffer[header_bytes + chunk];
    for (uint32_t position = 0; position < descriptor.clm_bytes; position += chunk) {
        const uint32_t remaining = descriptor.clm_bytes - position;
        const uint32_t size = remaining < chunk ? remaining : chunk;
        store_le16(buffer, 0x1000u | (position == 0 ? 2u : 0u) | (size == remaining ? 4u : 0u));
        store_le16(buffer + 2, 2); // CLM download type.
        store_le32(buffer + 4, size);
        store_le32(buffer + 8, 0); // Handler v1 does not require a CRC field.
        boot_bytes(firmware, descriptor.binary_bytes + descriptor.nvram_bytes + position,
                   buffer + header_bytes, size);
        if (!link.iovar(kSetIovar, "clmload", buffer, size + header_bytes)) {
            uint8_t status[4]{};
            if (link.iovar(kGetIovar, "clmload_status", status, sizeof(status)))
                klog("[MALUM-WIFI-NATIVE] CLM firmware status=%u\n", load_le32(status));
            return false;
        }
    }
    klog("[MALUM-WIFI-NATIVE] CLM accepted (bytes=%u)\n", descriptor.clm_bytes);
    return true;
}

[[gnu::cold, clang::minsize]] bool check_version(ControlLink &link, const uint8_t (&mac)[6]) noexcept {
    uint8_t version[128];
    version[sizeof(version) - 1] = 0;
    uint8_t address[6]{};
    if (!link.iovar(kGetIovar, "ver", version, sizeof(version) - 1u, true) ||
        !link.iovar(kGetIovar, "cur_etheraddr", address, sizeof(address)))
        return false;
    constexpr char expected[] = "7.45.265";
    bool matched = false;
    for (unsigned i = 0; i < sizeof(version) && version[i]; ++i) {
        if (version[i] < ' ' || version[i] > '~') {
            version[i] = 0;
            break;
        }
        if (i + sizeof(expected) <= sizeof(version) &&
            same_bytes(version + i, reinterpret_cast<const uint8_t *>(expected), sizeof(expected) - 1u))
            matched = true;
    }
    klog("[MALUM-WIFI-NATIVE] BCDC ver: %s\n", reinterpret_cast<const char *>(version));
    if (!matched || !same_bytes(address, mac, sizeof(address))) {
        klog("[MALUM-WIFI-NATIVE] firmware version or board MAC mismatch\n");
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] BCDC cur_etheraddr matches firmware FDT\n");
    return true;
}
} // namespace

// Keep CMD52/CMD53 setup out of each firmware call site to fit the shared RX cave.
[[gnu::noinline, clang::minsize]] bool Backplane::select(uint32_t address) noexcept {
    const uint32_t window = address & ~(kWindowBytes - 1u);
    if (window_ == window) return true;
    window_ = 0xffffffffu;
    for (unsigned i = 0; i < 3; ++i) {
        if (!host_.write(1, kWindowLow + i, static_cast<uint8_t>(window >> (8u + 8u * i)))) return false;
    }
    window_ = window;
    return true;
}

[[gnu::noinline, clang::minsize]] bool Backplane::transfer(Direction direction, uint32_t address,
                                                           uint8_t *data, uint32_t size) noexcept {
    if ((address & 3u) || (size & 3u)) return false;
    while (size) {
        const uint32_t offset = address & (kWindowBytes - 1u);
        const uint32_t room = kWindowBytes - offset;
        uint32_t count = size < room ? size : room;
        const bool blocks = count >= 64;
        if (blocks) count &= ~63u;
        if (!select(address) ||
            !host_.transfer(direction, 1, kBackplaneAddress | offset, AddressMode::Increment,
                            blocks ? TransferMode::Blocks : TransferMode::Bytes, 64, data, count))
            return false;
        data += count;
        address += count;
        size -= count;
    }
    return true;
}

[[gnu::noinline, clang::minsize]] bool Backplane::read32(uint32_t address, uint32_t &value) noexcept {
    uint8_t bytes[4];
    if (!transfer(Direction::Read, address, bytes, sizeof(bytes))) return false;
    value = load_le32(bytes);
    return true;
}

[[gnu::noinline, clang::minsize]] bool Backplane::write32(uint32_t address, uint32_t value) noexcept {
    uint8_t bytes[4];
    store_le32(bytes, value);
    return transfer(Direction::Write, address, bytes, sizeof(bytes));
}

[[gnu::noinline, clang::minsize]] bool Backplane::fifo(Direction direction, uint8_t *data,
                                                       uint32_t size) noexcept {
    if (!select(kEnumerationBase)) return false;
    const auto mode = direction == Direction::Read ? AddressMode::Fixed : AddressMode::Increment;
    uint32_t tail_address = kBackplaneAddress;
    if (size >= kSdioF2Block) {
        const unsigned block_bytes = size & ~(kSdioF2Block - 1u);
        if (!host_.transfer(direction, 2, kBackplaneAddress, mode, TransferMode::Blocks, kSdioF2Block, data,
                            block_bytes))
            return false;
        size -= block_bytes;
        data += block_bytes;
        if (mode == AddressMode::Increment) tail_address += block_bytes;
    }
    return !size || host_.transfer(direction, 2, tail_address, mode, TransferMode::Bytes, 0, data, size);
}

[[gnu::cold, clang::minsize]] void read_board_power(const MmioRegion &firmware,
                                                    const FirmwareDescriptor &descriptor,
                                                    uint8_t (&quarter_dbm)[2]) noexcept {
    quarter_dbm[0] = quarter_dbm[1] = 0;
    if (descriptor.nvram_bytes > kNvramCapacity) return;
    auto *text = static_cast<uint8_t *>(kpi_IOMallocData(kNvramCapacity));
    if (!text) return;
    boot_bytes(firmware, descriptor.binary_bytes, text, descriptor.nvram_bytes);
    constexpr const char *keys[]{"maxp2ga0", "maxp5ga0"};
    for (unsigned band = 0; band < 2; ++band) {
        const unsigned limit = nvram_smallest(text, descriptor.nvram_bytes, keys[band]);
        if (limit <= 127u) quarter_dbm[band] = static_cast<uint8_t>(limit);
    }
    kpi_IOFreeData(text, kNvramCapacity);
}

[[gnu::cold, clang::minsize]] bool start_radio(sdio::Bcm2712Host &host, Backplane &bus,
                                               const WlanCores &cores, const MmioRegion &firmware,
                                               const FirmwareDescriptor &descriptor, ControlLink &control,
                                               uint8_t (&mac)[6]) noexcept {
    if (descriptor.binary_bytes != 609309 || descriptor.nvram_bytes != 2074 || descriptor.clm_bytes != 2676 ||
        descriptor.crc32 != 0xce06ea3cu || host.wlan_device_id() != 0x4345) {
        klog("[MALUM-WIFI-NATIVE] 7.45.265 assets and device 4345 required\n");
        return false;
    }
    if (!read_wifi_mac(mac)) {
        klog("[MALUM-WIFI-NATIVE] invalid or missing FDT wifi0 MAC\n");
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] board Wi-Fi MAC verified from FDT\n");
    const uint32_t wrapper = cores.arm_cr4.wrapper;
    const uint32_t sdio = cores.sdio.registers;
    uint32_t io = 0;
    uint8_t sleep = 0;
    if (!cores.d11_count || !host.read(1, 0x1001f, sleep) ||
        (!(sleep & 1u) && !host.write(1, 0x1001f, sleep | 1u)) || !bus.read32(wrapper + kIoControl, io) ||
        !reset_cr4(bus, wrapper, io & kCpuHalt, kCpuHalt)) {
        klog("[MALUM-WIFI-NATIVE] CR4 halt or EROM D11 discovery failed (D11 cores=%u)\n", cores.d11_count);
        return false;
    }
    for (unsigned i = 0; i < cores.d11_count; ++i) {
        if (!cores.d11[i].wrapper ||
            !assert_reset(bus, cores.d11[i].wrapper, kPhyReset | kPhyClock, kPhyClock)) {
            klog("[MALUM-WIFI-NATIVE] D11%u reset failed\n", i);
            return false;
        }
    }
    const uint32_t ram = tcm_size(bus, cores.arm_cr4.registers);
    klog("[MALUM-WIFI-NATIVE] CR4 halted, D11 cores=%u, TCM base=%08x bytes=%u\n", cores.d11_count, kTcmBase,
         ram);
    if (!ram || (host.fast().on(kFastDdr50) && !try_ddr50(host, bus))) return false;
    if (!upload(bus, firmware, descriptor, ram, mac)) {
        if (!host.ddr50()) return false;
        klog("[MALUM-WIFI-NATIVE] firmware upload failed in DDR50; retrying at high speed\n");
        host.fast().ban(kFastDdr50);
        if (!host.leave_ddr50() || !upload(bus, firmware, descriptor, ram, mac)) return false;
    }

    const uint32_t vector = firmware.rd32(0);
    uint32_t readback = 0;
    if (!bus.write32(sdio + kIntStatus, 0xffffffffu) || !bus.write32(0, vector) || !bus.read32(0, readback) ||
        readback != vector || !reset_cr4(bus, wrapper, kCpuHalt, 0)) {
        klog("[MALUM-WIFI-NATIVE] CR4 vector verification or release failed\n");
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] CR4 released (resetvec=%08x)\n", vector);
    // Device 02d0:4345 uses the default eight-word F2 watermark.
    if (!force_ht(host) || !bus.write32(sdio + kToBackplaneData, kSdpcmVersion << 16) ||
        !host.enable_function(2) || !bus.write32(sdio + kIntMask, kHostInterrupts) ||
        !host.write(1, 0x10008, 8)) {
        klog("[MALUM-WIFI-NATIVE] HT clock or F2 setup failed\n");
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] F2 ready, waiting for firmware mailbox\n");
    if (!control.ready(sdio)) {
        klog("[MALUM-WIFI-NATIVE] SDPCM firmware-ready handshake failed\n");
        return false;
    }
    return check_version(control, mac) && load_clm(control, firmware, descriptor);
}

[[gnu::cold, clang::minsize]] bool run_firmware_probe(sdio::Bcm2712Host &host, Backplane &bus,
                                                      const WlanCores &cores, const MmioRegion &firmware,
                                                      const FirmwareDescriptor &descriptor, bool scan,
                                                      bool irq) noexcept {
    uint8_t mac[6]{};
    ControlLink control(bus);
    if (!start_radio(host, bus, cores, firmware, descriptor, control, mac)) return false;
    if (!scan) return true;
    host.begin_firmware_probe(); // Give the optional radio-off-at-exit test its own deadline.
    sdio::Dat1Interrupt dat1(host);
    // Ported from Pectin (github.com/Cosmo/pectin, 821a4f36) by Cosmo; MIT license.
    if (irq && !dat1.start()) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 DAT1 setup failed\n");
        return false;
    }
    if (control.passive_scan(irq ? &dat1 : nullptr)) return true;
    klog("[MALUM-WIFI-NATIVE] passive scan probe failed\n");
    return false;
}

} // namespace malum::wifi_native
