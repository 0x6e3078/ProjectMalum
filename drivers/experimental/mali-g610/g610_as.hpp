// SPDX-License-Identifier: MIT
/* Adapted from panthor_mmu.c and panthor_regs.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#pragma once
#include "g610_gpu.hpp"

namespace malum::g610 {

struct Fault {
    uint32_t status;
    uint64_t va;
};

// Boot thread owns AS0. Client AS changes require the scheduler's space
// lock and a stopped group. A command timeout requires quarantine until reset.
template <class Region, class Delay> class AddressSpaces {
    Region &r;
    const Features &info;
    Delay delay;
    static constexpr uint32_t base(unsigned as) noexcept { return 0x2400 + 64 * as; }
    bool available(unsigned as) const noexcept { return as < 16 && (info.spaces & (1u << as)); }

    bool idle(unsigned as) noexcept {
        for (unsigned i = 0; i < 10000; ++i) {
            if (!(r.rd32(base(as) + 0x28) & 1)) return true;
            delay(10);
        }
        return false;
    }
    bool command(unsigned as, uint32_t op) noexcept {
        if (!idle(as)) return false;
        r.wr32(base(as) + 0x18, op);
        return idle(as);
    }

  public:
    AddressSpaces(Region &regs, const Features &f, Delay wait) noexcept : r(regs), info(f), delay(wait) {}

    bool fault(unsigned as, Fault &out) noexcept {
        if (!available(as) || !(r.rd32(0x2000) & (1u << as))) return false;
        const auto reg = base(as);
        out = {r.rd32(reg + 0x1c), r.rd32(reg + 0x20) | (uint64_t{r.rd32(reg + 0x24)} << 32)};
        return true;
    }

    bool flush(unsigned as) noexcept {
        if (!available(as) || !idle(as)) return false;
        // LOCKADDR is base | (log2(length)-1), full range for replacement.
        r.wr32(base(as) + 0x10, 63);
        r.wr32(base(as) + 0x14, 0);
        return command(as, 2) && command(as, 5); // LOCK, FLUSH_MEM (includes unlock)
    }

    bool install(unsigned as, uint64_t root_pa) noexcept {
        const unsigned bits = (info.mmu >> 8) & 255;
        if (!available(as) || (info.mmu & 255) != 48 || bits < 32 || bits > 48 || (root_pa & 4095) ||
            (root_pa >> bits) || !flush(as))
            return false;
        const auto reg = base(as);
        r.wr32(reg, uint32_t(root_pa));
        r.wr32(reg + 4, uint32_t(root_pa >> 32));
        // Explicit inner R/W allocation on WB, no allocation on NC.
        r.wr32(reg + 8, root_pa ? 0x4c8f : 0);
        r.wr32(reg + 12, 0);
        // Non-coherent PTW, read allocate, WB, 4K, INA=55-48. Zero root detaches.
        r.wr32(reg + 0x30, root_pa ? (1u << 30) | (2u << 24) | (7u << 6) | 6 : 1);
        r.wr32(reg + 0x34, 0);
        if (!command(as, 1)) return false;
        if (!root_pa) {
            // UPDATE completed. A still-running group can fault again
            // against UNMAPPED until termination.
            r.wr32(0x2004, 1u << as);
            return true;
        }
        return !(r.rd32(0x2000) & (1u << as));
    }
};

} // namespace malum::g610
