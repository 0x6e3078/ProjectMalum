/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_sdio_bcm2712.hpp"

#include "radio_pins.hpp"
#include "wifi_sdio_perf.hpp"

namespace malum::wifi_native::sdio {
namespace {

constexpr uint64_t kHostPa = 0x1001100000ULL;
constexpr uint64_t kPinsPa = 0x107d504100ULL;
constexpr uint64_t kGpioPa = 0x107d508500ULL;
constexpr uint32_t kWlOn = 1u << 28;
constexpr uint32_t kClock = 0x2c;
constexpr uint32_t kIntStatus = 0x30;
constexpr uint32_t kStatusEnable = 0x34;
constexpr uint32_t kSignalEnable = 0x38;
constexpr uint32_t kCfgCtrl = 0x400;
constexpr uint32_t kCfgPinSelect = 0x444;
constexpr uint32_t kCfgCqCapability = 0x44c;
constexpr uint32_t kCommandDone = 1u;
constexpr uint32_t kTransferDone = 1u << 1;
constexpr uint32_t kBufferWriteReady = 1u << 4;
constexpr uint32_t kBufferReadReady = 1u << 5;
constexpr uint32_t kCardInterrupt = 1u << 8;
constexpr uint32_t kErrors = 0xffff8000u;
constexpr unsigned kRespShort = 2u | (1u << 3) | (1u << 4);
constexpr unsigned kRespBusy = kRespShort | 1u;
constexpr uint64_t kCommandTimeoutUs = 100000u;
constexpr uint64_t kProbeTimeoutUs = 3000000u;

constexpr uint32_t kIoEnable = 0x02;
constexpr uint32_t kIoReady = 0x03;
constexpr uint32_t kBusInterface = 0x07;
constexpr uint32_t kBusSpeed = 0x13;
constexpr uint32_t kUhsSupport = 0x14;
constexpr unsigned kCardSdr25 = 1, kCardDdr50 = 4;                     // CCCR 0x13 bits 3:1
constexpr uint8_t kCardHasDdr50 = 1u << 2;                             // CCCR 0x14
constexpr uint32_t kHostHasDdr50 = 1u << 2;                            // Capabilities bits 63:32
constexpr uint16_t kHostSdr25 = 1, kHostDdr50 = 4, kHost1v8 = 1u << 3; // Host Control 2
constexpr uint32_t kDataErrors = (7u << 20) | (1u << 25);              // data timeout, CRC and end bit; ADMA
constexpr uint32_t kHostControl = 0x28, kAdma64 = 0x18;
constexpr uint32_t kAdmaTable = 0x58;
constexpr uint32_t kDmaMinimum = 512;

struct PinSetting {
    uint32_t offset, mask, value;
};

constexpr PinSetting kMux[2][2] = {
    {{0x0c, 0xff0f0000u, 0x44000000u}, {0x10, 0x0000ffffu, 0x00003434u}},
    {{0x08, 0xff0f0000u, 0x11000000u}, {0x0c, 0x0000ffffu, 0x00001111u}},
};
constexpr PinSetting kPull[2][2] = {
    {{0x24, 0x03ffc000u, 0x02aa0000u}, {}},
    {{0x14, 0x3f000000u, 0x28000000u}, {0x18, 0x0000003fu, 0x0000002au}},
};

using radio::update_pins;

bool map_once(MmioRegion &region, uint64_t pa, size_t bytes) noexcept {
    return region.valid() ||
           region.map(pa, bytes); // I/O mappings are never freed: keep them across restarts.
}

} // namespace

void Bcm2712Host::shutdown() noexcept {
    if (host_configured_) {
        host_.wr32(kSignalEnable, 0);
        host_.wr32(kStatusEnable, 0);
        host_.wr32(kClock, 0);
        host_.wr16(0x28, 0);
        if (!reset(1u)) klog("[MALUM-WIFI-NATIVE] SDHCI reset failed during cleanup\n");
        host_.wr32(kCfgCtrl, original_card_detect_);
        host_.wr32(kCfgPinSelect, original_pin_select_);
        host_.wr32(kCfgCqCapability, original_cq_capability_);
        host_configured_ = false;
    }
    ddr50_ = link_test_ = dma_on_ = false;
    if (pins_configured_) {
        // WLAN can be running after a failed firmware transaction. Drop its enable
        // before restoring the boot pin state. Bluetooth has its own enable and keeps running.
        if (firmware_probe_) {
            update_pins(gpio_, 0x04, kWlOn, 0);
            kpi_IOSleep(50);
        }
        update_pins(gpio_, 0x04, kWlOn, original_wl_data_);
        update_pins(gpio_, 0x08, kWlOn, original_wl_dir_);
        update_pins(gpio_, 0x00, kWlOn, original_wl_oden_);
        for (unsigned i = 0; i < 2; ++i) {
            const auto &mux = kMux[is_d0_][i];
            update_pins(pins_, mux.offset, mux.mask, original_mux_[i]);
            const auto &pull = kPull[is_d0_][i];
            if (pull.mask) update_pins(pins_, pull.offset, pull.mask, original_pull_[i]);
        }
        pins_configured_ = false;
    }
    firmware_probe_ = false;
}

void Bcm2712Host::begin_firmware_probe() noexcept {
    firmware_probe_ = true;
    deadline_us_ = now_usec() + 7000000u;
}

void Bcm2712Host::enable_dat1(bool enabled) noexcept {
    // Drop the level at the GIC before disabling SDHCI card-status detection.
    // CMD52/CMD53 completion and error status remain enabled.
    if (!enabled) host_.wr32(kSignalEnable, 0);
    const uint32_t status = host_.rd32(kStatusEnable) & ~kCardInterrupt;
    host_.wr32(kStatusEnable, status | (enabled ? kCardInterrupt : 0u));
    if (enabled) host_.wr32(kSignalEnable, kCardInterrupt);
}

bool Bcm2712Host::dat1_asserted() const noexcept {
    return (host_.rd32(kIntStatus) & kCardInterrupt) != 0;
}

bool Bcm2712Host::reset(unsigned mask) noexcept {
    const uint32_t bits = mask << 24;
    host_.wr32(kClock, (host_.rd32(kClock) & 0x00ffffffu) | bits);
    const auto start = now_usec();
    while (now_usec() - start < kCommandTimeoutUs) {
        if (!(host_.rd32(kClock) & bits)) return true;
        udelay(2);
    }
    return false;
}

// SDHCI error recovery: reset the CMD and DAT circuits so the next command does not find them inhibited.
void Bcm2712Host::reset_lines() noexcept {
    if ((last_irq_ & kDataErrors) && firmware_probe_ && !link_test_) {
        klog("[MALUM-WIFI-NATIVE] SDIO data error (INT=%08x ddr50=%u dma=%u)\n", last_irq_, ddr50_,
             fast_.on(kFastDma));
        fast_.data_error(); // Takes effect when the radio restarts, or at once for DMA.
    }
    if (!reset(2u | 4u)) klog("[MALUM-WIFI-NATIVE] SDHCI CMD/DAT reset timed out\n");
}

bool Bcm2712Host::clock(uint32_t hz) noexcept {
    host_.wr32(kClock, 0);
    const uint32_t divisor = base_clock_hz_ <= hz ? 0u : (base_clock_hz_ + 2u * hz - 1u) / (2u * hz);
    if (divisor > 1023u) return false;
    const uint32_t settings = (14u << 16) | ((divisor & 0xffu) << 8) | ((divisor & 0x300u) >> 2) | 1u;
    host_.wr32(kClock, settings);
    const auto start = now_usec();
    while (now_usec() - start < kCommandTimeoutUs) {
        if (host_.rd32(kClock) & 2u) {
            host_.wr32(kClock, settings | 4u);
            return true;
        }
        udelay(2);
    }
    return false;
}

// Card first, then the host with its clock stopped, as the host controller specification asks.
bool Bcm2712Host::bus_speed(unsigned card_mode, uint16_t host_mode) noexcept {
    uint8_t speed = 0;
    if (!read(0, kBusSpeed, speed) ||
        !write(0, kBusSpeed, static_cast<uint8_t>((speed & ~0x0eu) | (card_mode << 1))))
        return false;
    host_.wr32(kClock, 0);
    host_.wr16(0x3e, host_mode);
    if (!clock(50000000u) || !read(0, kBusSpeed, speed)) return false;
    return ((speed >> 1) & 7u) == card_mode;
}

bool Bcm2712Host::ddr50_offered() const noexcept {
    return (card_uhs_ & kCardHasDdr50) && (caps1_ & kHostHasDdr50);
}

// The I/O rail is fixed on this board (the device tree has no vqmmc supply for it), so there is no CMD11 voltage
// switch. `low_voltage_timing` is Host Control 2 bit 3, which the specification ties to the UHS modes.
bool Bcm2712Host::enter_ddr50(bool low_voltage_timing) noexcept {
    link_test_ = true;
    ddr50_ = bus_speed(kCardDdr50, static_cast<uint16_t>(kHostDdr50 | (low_voltage_timing ? kHost1v8 : 0u)));
    return ddr50_;
}

bool Bcm2712Host::leave_ddr50() noexcept {
    ddr50_ = false;
    reset_lines();
    return bus_speed(kCardSdr25, kHostSdr25);
}

void Bcm2712Host::enable_dma() noexcept {
    if (!fast_.on(kFastDma)) return;
    if (!dma_data_) {
        auto *data = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kDmaBytes, kHostPageSize);
        auto *table =
            kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize);
        auto *data_md = reinterpret_cast<IOMemoryDescriptor *>(data);
        auto *table_md = reinterpret_cast<IOMemoryDescriptor *>(table);
        if (data && table &&
            kpi_IOGeneralMemoryDescriptor_prepare(data_md, kIODirectionInOut) == kIOReturnSuccess &&
            kpi_IOGeneralMemoryDescriptor_prepare(table_md, kIODirectionInOut) == kIOReturnSuccess) {
            IOByteCount length = 0, offset = 0;
            dma_table_ = static_cast<AdmaDescriptor *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(table));
            dma_table_pa_ = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(table_md, 0, &length, 0);
            dma_segment_count_ = 0;
            while (offset < kDmaBytes && dma_segment_count_ < kDmaSegments) {
                const uint64_t pa =
                    kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(data_md, offset, &length, 0);
                if (!pa || !length) break;
                if (length > kDmaBytes - offset) length = kDmaBytes - offset;
                dma_segments_[dma_segment_count_++] = {pa, static_cast<uint32_t>(length)};
                offset += length;
            }
            if (offset == kDmaBytes && dma_table_ && dma_table_pa_)
                dma_data_ = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(data));
        }
    }
    if (!dma_data_) {
        fast_.ban(kFastDma);
        klog("[MALUM-WIFI-NATIVE] no DMA buffer; SDIO stays with the CPU\n");
        return;
    }
    host_.wr16(kHostControl, static_cast<uint16_t>(host_.rd16(kHostControl) | kAdma64));
    dma_on_ = true;
}

bool Bcm2712Host::dma_transfer(bool reading, uint32_t argument, uint16_t mode, uint8_t *data,
                               uint32_t size) noexcept {
    const unsigned count = build_adma(dma_table_, kDmaSegments, dma_segments_, dma_segment_count_, size);
    if (!count) return false;
    /* Ordinary cached memory on both sides: dma_data_ has default caching, data is heap or stack. */
    if (!reading) ram_copy(dma_data_, data, size);
    cpu_cache_clean(dma_table_, count * sizeof(AdmaDescriptor));
    if (reading) {
        cpu_cache_clean_inv(dma_data_, size);
    } else {
        cpu_cache_clean(dma_data_, size);
    }
    host_.wr32_relaxed(kAdmaTable, static_cast<uint32_t>(dma_table_pa_));
    host_.wr32(kAdmaTable + 4u, static_cast<uint32_t>(dma_table_pa_ >> 32));
    uint32_t r5 = 0;
    if (!command(53, argument, kRespShort | 0x20u, r5, mode | 1u)) return false;
    if (!wait_irq(kTransferDone, kCommandTimeoutUs)) {
        klog("[MALUM-WIFI-NATIVE] CMD53 DMA timeout/error (INT=%08x ADMA=%08x bytes=%u)\n", last_irq_,
             host_.rd32(0x54), size);
        reset_lines();
        return false;
    }
    if (reading) {
        cpu_cache_clean_inv(dma_data_, size);
        ram_copy(data, dma_data_, size);
    }
    return true;
}

bool Bcm2712Host::wait_irq(uint32_t completion, uint64_t timeout_us) noexcept {
    const auto start = now_usec();
    unsigned spins = fast_.on(kFastBusy) ? 256u : 0u; // Most commands finish within a few microseconds.
    while (now_usec() - start < timeout_us && now_usec() < deadline_us_) {
        last_irq_ = host_.rd32(kIntStatus);
        if (last_irq_ & kErrors) return false;
        if (last_irq_ & completion) {
            host_.wr32(kIntStatus, completion);
            return true;
        }
        if (spins)
            --spins;
        else
            udelay(2);
    }
    return false;
}

bool Bcm2712Host::command(unsigned index, uint32_t argument, unsigned flags, uint32_t &response,
                          uint16_t transfer_flags) noexcept {
    const uint32_t inhibit = (flags == kRespBusy || (flags & 0x20u)) ? 3u : 1u;
    const auto start = now_usec();
    while (host_.rd32(0x24) & inhibit) {
        if (now_usec() - start >= kCommandTimeoutUs || now_usec() >= deadline_us_) {
            klog("[MALUM-WIFI-NATIVE] CMD%u inhibited (PSTATE=%08x)\n", index, host_.rd32(0x24));
            return false;
        }
        udelay(2);
    }
    if (now_usec() >= deadline_us_) return false;
    host_.wr32(kIntStatus, kErrors | kCommandDone | kTransferDone | kBufferReadReady | kBufferWriteReady);
    host_.wr32(0x08, argument);
    host_.wr32(0x0c, (index << 24) | (flags << 16) | transfer_flags);
    if (!wait_irq(kCommandDone, kCommandTimeoutUs) ||
        (flags == kRespBusy && !wait_irq(kTransferDone, kCommandTimeoutUs))) {
        klog("[MALUM-WIFI-NATIVE] CMD%u failed (ARG=%08x INT=%08x)\n", index, argument, last_irq_);
        reset_lines();
        return false;
    }
    response = flags ? host_.rd32(0x10) : 0u;
    if ((index == 52u || index == 53u) && (response & kR5ErrorMask)) {
        klog("[MALUM-WIFI-NATIVE] CMD%u rejected (ARG=%08x R5=%08x)\n", index, argument, response);
        return false;
    }
    return true;
}

bool Bcm2712Host::read(unsigned function, uint32_t address, uint8_t &value) noexcept {
    uint32_t arg = 0, r5 = 0;
    if (!direct_arg(Direction::Read, function, address, 0, false, arg) || !command(52, arg, kRespShort, r5))
        return false;
    value = static_cast<uint8_t>(r5);
    return true;
}

bool Bcm2712Host::write(unsigned function, uint32_t address, uint8_t value) noexcept {
    uint32_t arg = 0, r5 = 0;
    return direct_arg(Direction::Write, function, address, value, false, arg) &&
           command(52, arg, kRespShort, r5);
}

bool Bcm2712Host::transfer(Direction direction, unsigned function, uint32_t address, AddressMode address_mode,
                           TransferMode transfer_mode, unsigned block_size, uint8_t *data,
                           size_t size) noexcept {
    if (!data || size == 0 || (ddr50_ && (size & 1u))) return false;
    if (transfer_mode == TransferMode::Bytes) {
        if (size > 512) return false;
        block_size = static_cast<unsigned>(size);
    }
    if (block_size == 0 || size % block_size != 0 || size / block_size > 511) return false;
    const unsigned blocks = static_cast<unsigned>(size / block_size);
    const unsigned count = transfer_mode == TransferMode::Blocks ? blocks : block_size;
    uint32_t arg = 0, r5 = 0;
    if (!extended_arg(direction, function, address, address_mode, transfer_mode, count, block_size, arg))
        return false;

    host_.wr32(0x04, (blocks << 16) | block_size);
    const bool reading = direction == Direction::Read;
    const uint16_t mode = (reading ? 0x10u : 0u) | (blocks > 1 ? 0x22u : 0u);
    if (dma_on_ && fast_.on(kFastDma) && size >= kDmaMinimum && size <= kDmaBytes && !(size & 3u))
        return dma_transfer(reading, arg, mode, data, static_cast<uint32_t>(size));
    if (!command(53, arg, kRespShort | 0x20u, r5, mode)) return false;
    for (unsigned block = 0; block < blocks; ++block) {
        if (!wait_irq(reading ? kBufferReadReady : kBufferWriteReady, kCommandTimeoutUs)) {
            klog("[MALUM-WIFI-NATIVE] CMD53 buffer timeout/error (block=%u INT=%08x)\n", block, last_irq_);
            reset_lines();
            return false;
        }
        if (fast_.on(kFastBusy)) {
            auto *port = reinterpret_cast<volatile uint32_t *>(host_.raw() + 0x20);
            if (reading)
                wifi_perf::pio_read_block(port, data, block_size);
            else
                wifi_perf::pio_write_block(port, data, block_size);
            data += block_size;
            continue;
        }
        for (unsigned offset = 0; offset < block_size; offset += 4) {
            const unsigned tail = block_size - offset;
            const unsigned bytes = tail < 4u ? tail : 4u;
            uint32_t word = reading ? host_.rd32(0x20) : 0u;
            for (unsigned i = 0; i < bytes; ++i) {
                if (reading)
                    data[offset + i] = static_cast<uint8_t>(word >> (8u * i));
                else
                    word |= static_cast<uint32_t>(data[offset + i]) << (8u * i);
            }
            if (!reading) host_.wr32(0x20, word);
        }
        data += block_size;
    }
    if (wait_irq(kTransferDone, kCommandTimeoutUs)) return true;
    klog("[MALUM-WIFI-NATIVE] CMD53 completion timeout/error (INT=%08x)\n", last_irq_);
    reset_lines();
    return false;
}

bool Bcm2712Host::cis(unsigned function, CisInfo &info) noexcept {
    uint32_t address = 0;
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t byte = 0;
        if (!read(0, 0x100u * function + 9u + i, byte)) return false;
        address |= static_cast<uint32_t>(byte) << (8u * i);
    }
    if (!read_cis([this](uint32_t addr, uint8_t &value) { return read(0, addr, value); }, address, function,
                  info)) {
        klog("[MALUM-WIFI-NATIVE] malformed/unreadable F%u CIS (address=%05x)\n", function, address);
        return false;
    }
    return true;
}

bool Bcm2712Host::block_size(unsigned function, unsigned size) noexcept {
    const uint32_t reg = 0x100u * function + 0x10u;
    return write(0, reg, static_cast<uint8_t>(size)) && write(0, reg + 1u, static_cast<uint8_t>(size >> 8));
}

bool Bcm2712Host::enable_function(unsigned function) noexcept {
    if (!function || function > 7) return false;
    const auto bit = static_cast<uint8_t>(1u << function);
    uint8_t enable = 0, ready = 0;
    if (!read(0, kIoEnable, enable) || !write(0, kIoEnable, enable | bit)) return false;
    const uint64_t start = now_usec();
    do {
        if (!read(0, kIoReady, ready)) return false;
        if (ready & bit) return true;
        kpi_IOSleep(1);
    } while (now_usec() < deadline_us_ && now_usec() - start < kProbeTimeoutUs);
    klog("[MALUM-WIFI-NATIVE] F%u enable timed out (IORx=%02x)\n", function, ready);
    return false;
}

bool Bcm2712Host::initialize(bool is_d0) noexcept {
    deadline_us_ = now_usec() + kProbeTimeoutUs;
    is_d0_ = is_d0;
    if (!map_once(host_, kHostPa, 0x600) || !map_once(pins_, kPinsPa, 0x30) ||
        !map_once(gpio_, kGpioPa, 0x40)) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 MMIO map failed\n");
        return false;
    }
    original_card_detect_ = host_.rd32(kCfgCtrl);
    original_pin_select_ = host_.rd32(kCfgPinSelect);
    original_cq_capability_ = host_.rd32(kCfgCqCapability);
    host_configured_ = true;
    if (!reset(1u)) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 reset timed out\n");
        return false;
    }

    for (unsigned i = 0; i < 2; ++i) {
        const auto &mux = kMux[is_d0_][i];
        original_mux_[i] = update_pins(pins_, mux.offset, mux.mask, mux.value);
        const auto &pull = kPull[is_d0_][i];
        if (pull.mask) original_pull_[i] = update_pins(pins_, pull.offset, pull.mask, pull.value);
    }
    // WLAN may still be powered and running from before a warm reboot. Hold it off for 50 ms so it starts
    // from its ROM. When the line is already low or was never driven, this adds no delay.
    const bool powered = !(gpio_.rd32(0x08) & kWlOn) && (gpio_.rd32(0x04) & kWlOn);
    original_wl_oden_ = update_pins(gpio_, 0x00, kWlOn, 0);
    original_wl_data_ = update_pins(gpio_, 0x04, kWlOn, 0);
    original_wl_dir_ = update_pins(gpio_, 0x08, kWlOn, 0);
    pins_configured_ = true;
    if (powered) kpi_IOSleep(50);
    (void)update_pins(gpio_, 0x04, kWlOn, kWlOn);
    kpi_IOSleep(150);
    klog("[MALUM-WIFI-NATIVE] SDIO2 %s WL_ON asserted (150 ms)\n", is_d0_ ? "D0" : "C0");

    const uint32_t cap = host_.rd32(0x40);
    const unsigned cap_mhz = (cap >> 8) & 0xffu;
    const unsigned base_mhz = cap_mhz ? cap_mhz : 200u; // DT sw_sdio fixed clock
    base_clock_hz_ = base_mhz * 1000000u;
    host_.wr32(kCfgCtrl, (original_card_detect_ & ~(1u << 30)) | (1u << 31));
    host_.wr32(kCfgPinSelect, (original_pin_select_ & ~3u) | 2u);
    host_.wr32(kCfgCqCapability, (3u << 12) | base_mhz);
    host_.wr32(kSignalEnable, 0);
    host_.wr32(kStatusEnable, kErrors | kCommandDone | kTransferDone | kBufferReadReady | kBufferWriteReady);
    host_.wr16(0x28, 0x0f00u); // 3.3 V, one-bit bus
    host_.wr16(0x3e, 0);
    if (!clock(400000u)) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 identification clock unstable (base=%u MHz)\n", base_mhz);
        return false;
    }
    udelay(200); // >= 74 clocks before the first command

    uint32_t response = 0;
    if (!command(0, 0, 0, response) || !command(5, 0, 2u, response)) return false;
    const uint32_t voltage = cmd5_wlan_voltage(response);
    if (!voltage) {
        klog("[MALUM-WIFI-NATIVE] unexpected initial SDIO OCR=%08x\n", response);
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] CMD5 initial R4=%08x (functions=%u voltage=%08x)\n", response,
         cmd5_function_count(response), voltage);
    const auto ocr_start = now_usec();
    do {
        if (!command(5, voltage, 2u, response)) return false;
        if (response & (1u << 31)) break;
        kpi_IOSleep(10);
    } while (now_usec() - ocr_start < 1000000u);
    if (!(response & (1u << 31))) {
        klog("[MALUM-WIFI-NATIVE] CMD5 OCR busy timeout (R4=%08x)\n", response);
        return false;
    }
    const uint32_t ocr = response;
    if (!command(3, 0, kRespShort, response) || (response & 0xe000u) || !(response >> 16)) return false;
    const uint32_t rca = response & 0xffff0000u;
    if (!command(7, rca, kRespBusy, response) || (response & 0xfdffe008u)) return false;
    klog("[MALUM-WIFI-NATIVE] CMD5 ready (OCR=%08x RCA=%04x)\n", ocr, rca >> 16);

    uint8_t speed = 0, width = 0;
    if (!read(0, kBusSpeed, speed) || !read(0, kBusInterface, width) || !(speed & 1u) ||
        !(cap & (1u << 21))) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 high-speed capability unavailable (CCCR SPEED=%02x CAP=%08x)\n",
             speed, cap);
        return false;
    }
    // What the card and the host say they can do. An SDIO 2.0 card has no register 0x14 and returns 0.
    card_uhs_ = 0;
    (void)read(0, kUhsSupport, card_uhs_);
    caps1_ = host_.rd32(0x44);
    klog("[MALUM-WIFI-NATIVE] SDIO modes: card UHS=%02x S18A=%u SPEED=%02x, host CAP0=%08x CAP1=%08x\n",
         card_uhs_, (ocr >> 24) & 1u, speed, cap, caps1_);
    if (!write(0, kBusInterface, (width & ~3u) | 2u) || !write(0, kBusSpeed, (speed & ~0x0eu) | 2u))
        return false;
    host_.wr16(kHostControl, 0x0f06u);
    host_.wr16(0x3e, 1u); // High Speed/SDR25 PHY timing, no 1.8 V switch
    if (!clock(50000000u)) {
        klog("[MALUM-WIFI-NATIVE] SDIO2 high-speed clock unstable\n");
        return false;
    }
    klog("[MALUM-WIFI-NATIVE] SDIO2 four-bit high speed (target=50 MHz)\n");

    CisInfo info[3]{};
    for (unsigned function = 0; function < 3; ++function) {
        if (!cis(function, info[function])) return false;
        klog("[MALUM-WIFI-NATIVE] F%u CIS (MANFID=%04x:%04x max_block=%u)\n", function, info[function].vendor,
             info[function].device, info[function].block_size);
    }
    if (!cyw43455_cis_matches(info[0], info[1], info[2])) {
        klog("[MALUM-WIFI-NATIVE] unexpected CYW43455 CIS identity or block sizes\n");
        return false;
    }
    wlan_device_id_ = (info[2].has_identity ? info[2] : info[0]).device;
    if (!block_size(1, 64) || !block_size(2, 512) || !enable_function(1)) return false;
    klog("[MALUM-WIFI-NATIVE] F1 ready; F2 block size configured\n");
    return true;
}

} // namespace malum::wifi_native::sdio
