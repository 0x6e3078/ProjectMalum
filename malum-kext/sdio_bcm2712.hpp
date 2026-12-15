#pragma once

#include <stddef.h>
#include <stdint.h>

namespace ravyn::sdio {

struct CardInfo {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t rca;
    uint8_t num_funcs;
    uint8_t cccr_rev;
    uint8_t sdio_rev;
    uint8_t card_caps;
    uint32_t clock_mhz;
    bool four_bit;
    bool high_speed;
};

// Power on CYW43455 via BCM2712 WL_REG_ON (gio pin 28), configure pinctrl for
// sdio2 (gpio30..35), initialize BCM2712 SDIO2 host (0x10_0110_0000), enumerate
// the SDIO card (CMD5/CMD3/CMD7), read CIS MANFID, enable 4-bit & HS clock, and
// enable Function 1 with 64-byte block size.
bool init() noexcept;
bool is_ready() noexcept;
const CardInfo &card_info() noexcept;

// SDIO CMD52 (IO_RW_DIRECT) single-byte register read/write on function 0..7.
bool cmd52_read(uint8_t func, uint32_t addr, uint8_t &out_val) noexcept;
bool cmd52_write(uint8_t func, uint32_t addr, uint8_t val) noexcept;

// SDIO CMD53 (IO_RW_EXTENDED) multi-byte / multi-block PIO transfer.
// Automatically splits into block-mode + byte-mode segments for arbitrary lengths.
bool cmd53_read(uint8_t func, uint32_t addr, bool incr_addr, void *dst, uint32_t len) noexcept;
bool cmd53_write(uint8_t func, uint32_t addr, bool incr_addr, const void *src, uint32_t len) noexcept;

// Enable or disable SDIO function (1..7) via CCCR IOEx/IORx with bounded timeout.
bool set_func_enable(uint8_t func, bool enable, uint32_t timeout_ms) noexcept;

// Configure block size for function 1..7 in FBR (0x100 * func + 0x10..0x11).
bool set_func_block_size(uint8_t func, uint16_t block_size) noexcept;

// Read SDIO card interrupt pending state (SDHCI Normal Interrupt Status bit 8).
bool card_irq_pending() noexcept;

} // namespace ravyn::sdio
