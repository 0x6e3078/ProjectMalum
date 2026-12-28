#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_fast.hpp"
#include "wifi_sdio_protocol.hpp"
#include "vma2_kpi.hpp"

namespace malum::wifi_native::sdio {

// The dedicated non-removable WLAN host, polled. One thread at a time: boot, then the radio worker.
// The pin registers are shared with Bluetooth and the power button, see radio_pins.hpp.
class Bcm2712Host {
  public:
    bool initialize(bool is_d0) noexcept;
    // Powers WLAN off and gives the pins back. initialize() may be called again afterwards.
    void shutdown() noexcept;
    ~Bcm2712Host() { shutdown(); }

    bool read(unsigned function, uint32_t address, uint8_t &value) noexcept;
    bool write(unsigned function, uint32_t address, uint8_t value) noexcept;
    bool transfer(Direction direction, unsigned function, uint32_t address, AddressMode address_mode,
                  TransferMode transfer_mode, unsigned block_size, uint8_t *data, size_t size) noexcept;
    bool enable_function(unsigned function) noexcept;
    void begin_firmware_probe() noexcept;
    void enable_dat1(bool enabled) noexcept;
    bool dat1_asserted() const noexcept;
    uint16_t wlan_device_id() const noexcept { return wlan_device_id_; }

    // The malum_wifi_fast options still in use. A data error removes one, see FastLink.
    FastLink &fast() noexcept { return fast_; }
    // Data on both clock edges. The caller checks the link with real transfers before relying on it.
    bool ddr50_offered() const noexcept;
    bool enter_ddr50(bool low_voltage_timing) noexcept;
    bool leave_ddr50() noexcept;
    void link_tested() noexcept { link_test_ = false; }
    bool ddr50() const noexcept { return ddr50_; }
    // Allocates the DMA buffer. Without one, transfers stay with the CPU.
    void enable_dma() noexcept;

  private:
    static constexpr uint32_t kDmaBytes = 32768;
    static constexpr unsigned kDmaSegments = 16;
    bool bus_speed(unsigned card_mode, uint16_t host_mode) noexcept;
    bool dma_transfer(bool reading, uint32_t argument, uint16_t mode, uint8_t *data, uint32_t size) noexcept;
    bool reset(unsigned mask) noexcept;
    bool clock(uint32_t hz) noexcept;
    bool command(unsigned index, uint32_t argument, unsigned flags, uint32_t &response,
                 uint16_t transfer_flags = 0) noexcept;
    bool wait_irq(uint32_t completion, uint64_t timeout_us) noexcept;
    void reset_lines() noexcept;
    bool cis(unsigned function, CisInfo &info) noexcept;
    bool block_size(unsigned function, unsigned size) noexcept;

    MmioRegion host_;
    MmioRegion pins_;
    MmioRegion gpio_;
    uint64_t deadline_us_ = 0;
    uint32_t base_clock_hz_ = 0;
    uint32_t last_irq_ = 0;
    uint32_t original_wl_oden_ = 0;
    uint32_t original_wl_dir_ = 0;
    uint32_t original_wl_data_ = 0;
    uint32_t original_mux_[2]{};
    uint32_t original_pull_[2]{};
    uint32_t original_card_detect_ = 0;
    uint32_t original_pin_select_ = 0;
    uint32_t original_cq_capability_ = 0;
    uint16_t wlan_device_id_ = 0;
    bool pins_configured_ = false;
    bool host_configured_ = false;
    bool is_d0_ = false;
    bool firmware_probe_ = false;
    FastLink fast_;
    bool ddr50_ = false;
    bool link_test_ = false; // From enter_ddr50() to link_tested(): errors are the test's result.
    bool dma_on_ = false;    // The controller is set to ADMA2. A reset clears it.
    uint8_t card_uhs_ = 0;
    uint32_t caps1_ = 0;
    uint8_t *dma_data_ = nullptr;
    AdmaDescriptor *dma_table_ = nullptr;
    uint64_t dma_table_pa_ = 0;
    DmaSegment dma_segments_[kDmaSegments]{};
    unsigned dma_segment_count_ = 0;
};

} // namespace malum::wifi_native::sdio
