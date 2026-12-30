#pragma once
/*
 * BCM2712 PCIe1 start-up for Project Malum (MIT).
 *
 * This is a PORT of OpenBSD's sys/dev/fdt/bcm2711_pcie.c (rev 1.20), bcmstbrescal.c (rev 1.1) and
 * bcmstbreset.c (rev 1.1), with additions taken from worproject/edk2-platforms (branch rpi5-dev),
 * Bcm2712PciHostBridge.c, Bcm2712Pcie.h and Bcm2712.h. Written from those sources and Malum's
 * description of the interface; class code and bridge window format are the PCI specifications'.
 *
 * Copyright (c) 2020, 2025 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 * Parts from edk2-platforms:
 * Copyright (c) 2023-2024, Mario Bălănică <mariobalanica02@gmail.com>
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::pcie {

struct LinkTuning {
    uint16_t mps_bytes;
    uint16_t mrrs_bytes;
    bool ext_tag;
    uint8_t aspm;
};

/* Implemented elsewhere; declared here per INTERFACE.md. */
bool tune_pcie1_link(MmioRegion &rc, LinkTuning &out) noexcept;
bool configure_endpoint(MmioRegion &rc) noexcept;

struct Pcie1Blocks {
    MmioRegion *rescal = nullptr;
    MmioRegion *reset = nullptr;
    uint32_t reset_banks = 0;
    uint32_t bridge_id = 0;
    bool enable_ssc = false;
};

bool bring_up_pcie1_with(MmioRegion &rc, const Pcie1Blocks &blocks, uint8_t max_gen) noexcept;
bool bring_up_pcie1(MmioRegion &rc, uint8_t max_gen) noexcept;
uint32_t ep_rd32(MmioRegion &rc, uint16_t off) noexcept;
void ep_wr32(MmioRegion &rc, uint16_t off, uint32_t val) noexcept;

} // namespace malum::pcie
