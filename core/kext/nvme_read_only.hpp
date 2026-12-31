// SPDX-License-Identifier: MIT
#pragma once
/* The commands an NVMe drive may get while nothing on it is to change (chip::kReadOnly in nvme_drive_code.hpp, without a yes
 * from chip::may_write()): what is on this list, and nothing else. Without I/O, so that tests/nvme_read_only_driver.cpp can run it.
 * The opcodes are those that the driver itself uses, and bit 31 of Set Features is "Save" in the NVMe specification. */

#include <stdint.h>

namespace malum::nvme::read_only {

inline constexpr uint32_t kSaveFeature =
    1u << 31; /* Set Features, CDW10: keep the value when the power is off */

constexpr bool may_run(bool admin, uint8_t opcode, uint32_t cdw10) noexcept {
    if (!admin) return opcode == 0x00u || opcode == 0x02u; /* Flush, Read */
    switch (opcode) {
    case 0x01u: /* Create I/O Submission Queue */
    case 0x02u: /* Get Log Page */
    case 0x05u: /* Create I/O Completion Queue */
    case 0x06u: /* Identify */
    case 0x0Au: /* Get Features */
        return true;
    case 0x09u: /* Set Features, until the next reset */
        return (cdw10 & kSaveFeature) == 0u;
    default:
        return false;
    }
}

} // namespace malum::nvme::read_only
