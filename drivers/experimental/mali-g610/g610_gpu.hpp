// SPDX-License-Identifier: MIT
/* Adapted from panthor_gpu.c, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd., Rob Herring <robh@kernel.org>
 * Copyright 2019 Collabora ltd.
 * Also from panthor_regs.h and panthor_device.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#pragma once
#include <stdint.h>

namespace malum::g610 {

enum class Start { Ready, Identity, Topology, Reset, Fault, Transition, Cache };
struct Features {
    uint32_t id, csf, mmu, spaces;
    uint64_t shaders;
};

inline constexpr unsigned job = 0, mmu = 1, gpu = 2;
inline constexpr uint32_t irq_base[] = {0x1000, 0x2000, 0x20};
inline constexpr uint32_t clear = 4, mask = 8, status = 12;
inline constexpr uint32_t faults = 3, reset_done = 1u << 8, clean_done = 1u << 17;

template <class Region> void mask_all(Region &r) noexcept {
    for (auto base : irq_base)
        r.wr32(base + mask, 0);
}

// An ISR only masks the asserted level. The single consumer snapshots faults
// before clearing and rearming. Events arriving while masked remain in RAWSTAT.
template <class Region> bool interrupt(Region &r, unsigned source) noexcept {
    if (source >= 3 || !r.rd32(irq_base[source] + status)) return false;
    r.wr32(irq_base[source] + mask, 0);
    return true;
}

template <class Region>
void acknowledge(Region &r, unsigned source, uint32_t seen, uint32_t enable) noexcept {
    if (source >= 3) return;
    r.wr32(irq_base[source] + clear, seen);
    r.wr32(irq_base[source] + mask, enable);
}

// Exclusive to the boot/recovery thread with IRQ delivery stopped. A timeout
// never grants permission to release memory still reachable by the GPU.
template <class Region, class Delay> Start reset(Region &r, Delay delay_us) noexcept {
    mask_all(r);
    r.wr32(0x24, faults | reset_done);
    if (r.rd32(0x20) & reset_done) return Start::Reset;
    r.wr32(0x30, 0x101); // GPU_SOFT_RESET
    for (unsigned i = 0; i < 1000; ++i) {
        const uint32_t raw = r.rd32(0x20);
        // A pre-reset fault may reassert until the engine actually stops.
        // Only RESET_COMPLETED confirms the end of DMA.
        if (raw & reset_done) {
            mask_all(r);
            for (auto base : irq_base)
                r.wr32(base + clear, r.rd32(base));
            return Start::Ready;
        }
        delay_us(100);
    }
    return (r.rd32(0x20) & faults) ? Start::Fault : Start::Reset;
}

template <class Region, class Delay> Start start(Region &r, Features &f, Delay delay_us) noexcept {
    f = {};
    const uint32_t id = r.rd32(0);
    // G610 product 7, arch 10.8 for the selected CSF image.
    if ((id & 0xff0f0000u) != 0xa8070000u) return Start::Identity;
    const Features info{id, r.rd32(0x1c), r.rd32(0x14), r.rd32(0x18),
                        r.rd32(0x100) | (uint64_t{r.rd32(0x104)} << 32)};
    // This port handles one L2 group and requires AS0 plus at least one client AS.
    if (r.rd32(0x120) != 1 || r.rd32(0x124) || !info.shaders || (info.spaces & 3) != 3 ||
        (info.spaces & ~0xffffu))
        return Start::Topology;
    const auto rc = reset(r, delay_us);
    if (rc != Start::Ready) return rc;

    r.wr32(0x304, 31); // GPU_COHERENCY_NONE, before L2. DMA needs explicit cache maintenance.
    for (unsigned i = 0; i < 200; ++i) {
        if (!(r.rd32(0x220) & 1)) {
            r.wr32(0x1a0, 1);
            for (unsigned j = 0; j < 200; ++j) {
                if (r.rd32(0x20) & faults) return Start::Fault;
                if (r.rd32(0x160) & 1) {
                    f = info;
                    return Start::Ready;
                }
                delay_us(100);
            }
            return Start::Cache;
        }
        delay_us(100);
    }
    return Start::Transition;
}

} // namespace malum::g610
