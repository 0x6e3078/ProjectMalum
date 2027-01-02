// SPDX-License-Identifier: MIT
#pragma once
/* Included before sfp_altra.cpp (-include): its register writes go to bnxt_model.cpp, which would otherwise miss
 * doorbells, since two rings share an address. */
#include "vma2_kpi.hpp"

void model_wr32(volatile uint8_t *at, uint32_t value);

struct ModelRegion {
    volatile uint8_t *base = nullptr;
    bool map(uint64_t pa, size_t size) {
        const uint64_t in_page = pa & 0x3FFFu;
        base = reinterpret_cast<volatile uint8_t *>(kpi_ml_io_map(pa - in_page, size + in_page) + in_page);
        return base != nullptr;
    }
    uint32_t rd32(uint32_t at) const {
        return __atomic_load_n(reinterpret_cast<volatile uint32_t *>(base + at), __ATOMIC_SEQ_CST);
    }
    void wr32(uint32_t at, uint32_t value) const { model_wr32(base + at, value); }
};
#define MmioRegion ModelRegion

void model_delay(uint32_t us); /* udelay() does nothing on other processors than Arm's */
#define udelay model_delay
