#pragma once
/* Clean-room Raspberry Pi 5 (DA9091 PMIC via VideoCore Mailbox) native macOS IORTC driver. */

#include <stdint.h>

namespace malum::rtc {

bool register_rtc() noexcept;
bool read_epoch(uint32_t &out_epoch) noexcept;
bool write_epoch(uint32_t epoch) noexcept;

} // namespace malum::rtc
