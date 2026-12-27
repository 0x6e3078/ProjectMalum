#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "cyw43455_backplane.hpp"
#include "wifi_sdio_bcm2712.hpp"
#include "wifi_boot_firmware.hpp"

namespace malum::wifi_native {

inline constexpr uint32_t kClockCsr = 0x1000eu;

class Backplane {
  public:
    explicit Backplane(sdio::Bcm2712Host &host) noexcept : host_(host) {}
    bool read32(uint32_t address, uint32_t &value) noexcept;
    bool write32(uint32_t address, uint32_t value) noexcept;
    bool transfer(sdio::Direction direction, uint32_t address, uint8_t *data, uint32_t size) noexcept;
    bool fifo(sdio::Direction direction, uint8_t *data, uint32_t size) noexcept;
    // Ported from Pectin (github.com/Cosmo/pectin, 092d0c15) by Cosmo; MIT license.
    void renew_deadline() noexcept { host_.begin_firmware_probe(); }

  private:
    bool select(uint32_t address) noexcept;
    sdio::Bcm2712Host &host_;
    uint32_t window_ = 0xffffffffu;
};

class ControlLink;
bool start_radio(sdio::Bcm2712Host &host, Backplane &bus, const WlanCores &cores, const MmioRegion &firmware,
                 const FirmwareDescriptor &descriptor, ControlLink &link, uint8_t (&mac)[6]) noexcept;
bool run_firmware_probe(sdio::Bcm2712Host &host, Backplane &bus, const WlanCores &cores,
                        const MmioRegion &firmware, const FirmwareDescriptor &descriptor, bool scan,
                        bool irq) noexcept;

// The board's calibrated maximum transmit power for 2.4 and 5 GHz, in quarter dBm. 0 if the file has none.
void read_board_power(const MmioRegion &firmware, const FirmwareDescriptor &descriptor,
                      uint8_t (&quarter_dbm)[2]) noexcept;

} // namespace malum::wifi_native
