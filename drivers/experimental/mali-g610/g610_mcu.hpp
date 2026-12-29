// SPDX-License-Identifier: MIT
/* Adapted from panthor_fw.c and panthor_fw.h, Linux v6.14, used under MIT.
 * Copyright 2023 Collabora ltd.
 * Register offsets from panthor_regs.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#pragma once

#include "g610_gpu.hpp"

namespace malum::g610 {

constexpr uint32_t blob_bytes = 0x45000, region_bytes = 0xa00000;
constexpr uint32_t shared_va = 0x4000000, shared_bytes = 0x10000;
constexpr uint32_t global_irq = 1u << 31;

struct Section {
    uint32_t flags, va, end, data, limit;
    static constexpr uint32_t read = 1, write = 2, execute = 4, protected_bit = 32, shared = 1u << 30;
};

struct Image {
    Section section[16];
    unsigned count;
};

// Pinned binary v0.3, little endian. The image is mapped as Device memory,
// so even metadata reads must be naturally aligned. Offsets below are in bytes.
inline bool parse(const volatile uint32_t *p, uint32_t size, Image &out) noexcept {
    out = {};
    if (!p || size != blob_bytes || p[0] != 0xc3f13a6e || p[1] != 3 || p[2] != 0x01050000 || p[3])
        return false;
    const auto end = p[4];
    if (end < 24 || end > size || (end & 3)) return false;
    bool vectors = false, code = false, shared = false;
    Image image{};
    for (uint32_t off = 20; off < end;) {
        auto *entry = p + off / 4;
        const uint32_t header = entry[0], len = (header >> 8) & 255;
        if (len < 4 || len > end - off || (len & 3) || (header & 0x3fff0000)) return false;
        off += len;
        if (header & 255) {
            if (!(header & (1u << 31))) return false;
            continue;
        }
        if (len < 24 || image.count == 16) return false;
        const Section sec{entry[1], entry[2], entry[3], entry[4], entry[5]};
        if ((sec.flags & ~0xc000003fu) || !(sec.flags & Section::read) ||
            ((sec.flags & Section::execute) && (sec.flags & Section::write)) || (sec.va | sec.end) & 4095 ||
            sec.va >= sec.end || sec.end > shared_va + shared_bytes || sec.data > sec.limit ||
            sec.limit > size || sec.limit - sec.data > sec.end - sec.va || (sec.limit && sec.data < end))
            return false;
        for (unsigned i = 0; i < image.count; ++i)
            if (image.section[i].va < sec.end && sec.va < image.section[i].end) return false;
        image.section[image.count++] = sec;
        if (sec.flags & Section::protected_bit) {
            if (sec.data || sec.limit || (sec.flags & Section::shared)) return false;
            continue; // Protected mode is never enabled.
        }
        if (sec.flags & Section::shared) {
            if (sec.va != shared_va || sec.end != shared_va + shared_bytes || !(sec.flags & Section::write) ||
                sec.limit - sec.data < 32)
                return false;
            shared = true;
        }
        if (sec.va == 0 && sec.limit - sec.data >= 8) vectors = true;
        if ((sec.flags & Section::execute) && sec.limit > sec.data) code = true;
    }
    if (!vectors || !code || !shared) return false;
    out = image;
    return true;
}

// Called only on a reset device with AS0 detached. The original image remains
// intact across resets. A failed map discards the entire unpublished AS0 tree.
template <class Map>
volatile uint32_t *load_sections(volatile uint8_t *region, uint64_t pa, Map map) noexcept {
    Image image{};
    if (!parse(reinterpret_cast<volatile uint32_t *>(region), blob_bytes, image)) return nullptr;
    uint32_t next = 0x50000;
    volatile uint32_t *shared = nullptr;
    for (unsigned i = 0; i < image.count; ++i) {
        const auto &s = image.section[i];
        if (s.flags & Section::protected_bit) continue;
        const uint32_t n = s.end - s.va;
        // The AS0 queue area begins at offset 0x140000.
        if (n > 0x140000 - next || !map(s, pa + next)) return nullptr;
        auto *dest = region + next;
        const uint32_t bytes = s.limit - s.data;
        for (uint32_t j = 0; j < bytes; ++j)
            dest[j] = region[s.data + j];
        for (uint32_t j = bytes; j < n; ++j)
            dest[j] = 0;
        if (s.flags & Section::shared) shared = reinterpret_cast<volatile uint32_t *>(dest);
        next += n;
    }
    return shared;
}

enum class Boot { Ready, Missing, Timeout, Fatal, Fault, Interface };

inline bool shared_range(uint32_t va, unsigned n) noexcept {
    return !(va & 3) && va >= shared_va && n <= shared_bytes && va - shared_va <= shared_bytes - n;
}

// Validate the complete v1.5 control array before the first firmware request.
inline bool valid_control(const volatile uint32_t *p) noexcept {
    const uint32_t count = p[4], stride = p[5];
    if (p[0] != 0x01050000 || !shared_range(p[2], 64) || !shared_range(p[3], 64) || count < 3 || count > 31 ||
        stride < 64 || (stride & 3) || stride > (shared_bytes - 4096) / count)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        auto *group = p + (4096 + i * stride) / 4;
        const uint32_t streams = group[5], step = group[6];
        if (!shared_range(group[1], 64) || !shared_range(group[2], 64) || streams < 8 || streams > 32 ||
            (step & 3) || step < 12 || step > (stride - 64) / streams)
            return false;
        for (unsigned j = 0; j < streams; ++j) {
            auto *cs = group + (64 + j * step) / 4;
            if (!shared_range(cs[1], 128) || !shared_range(cs[2], 64)) return false;
        }
    }
    return true;
}

// AS0 must be active and the Device writes completed. Keep the Job IRQ masked
// during bootstrap so the ISR cannot consume the global acknowledgement.
template <class Region, class Delay>
Boot boot_mcu(Region &r, const volatile uint32_t *shared, Delay delay_us) noexcept {
    if (!shared) return Boot::Missing;
    if (r.rd32(0x704) != 0) return Boot::Fatal;
    acknowledge(r, job, global_irq, 0);
    if (r.rd32(0x1000) & global_irq) return Boot::Fault;
    r.wr32(0x700, 2); // MCU_CONTROL_AUTO
    for (unsigned i = 0; i < 10000; ++i) {
        const auto state = r.rd32(0x704);
        if (state >= 2) return Boot::Fatal;
        if ((r.rd32(0x2000) & 1) || (r.rd32(0x20) & faults)) return Boot::Fault;
        if (state == 1 && (r.rd32(0x1000) & global_irq)) {
            if (!valid_control(shared)) return Boot::Interface;
            acknowledge(r, job, global_irq, 0);
            return Boot::Ready;
        }
        delay_us(100);
    }
    return Boot::Timeout;
}

template <class Region, class Delay>
bool ping_mcu(Region &r, volatile uint32_t *shared, Delay delay_us) noexcept {
    if (!shared || !valid_control(shared)) return false;
    auto *global = shared + (shared[2] - shared_va) / 4;
    auto *reply = shared + (shared[3] - shared_va) / 4;
    constexpr uint32_t ping = 1u << 8; // GLB_PING
    global[1] = ping;
    global[0] = (global[0] & ~ping) | (~reply[0] & ping);
    r.wr32(0x80000, 1); // CSF_DOORBELL(0)
    for (unsigned i = 0; i < 10000; ++i) {
        if (!((global[0] ^ reply[0]) & ping)) return true;
        delay_us(10);
    }
    return false;
}

} // namespace malum::g610
