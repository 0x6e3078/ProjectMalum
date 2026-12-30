// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
/*
 * Adapted from edk2-rk3588 DwHdmiQpLib and Vop2Dxe, see THIRD_PARTY_NOTICES.md.
 * Copyright (c) 2022 Rockchip Electronics Co. Ltd.
 * Copyright (c) 2024-2025, Mario Bălănică <mariobalanica02@gmail.com>
 * Copyright (c) 2017, ARM Ltd. All rights reserved.
 */
#pragma once
#include "rk3588_hdmi_mode.hpp"

namespace malum::rk3588_hdmi {

constexpr uint32_t masked(uint32_t bits, uint32_t value = 0) noexcept {
    return (bits << 16) | (value & bits);
}

template <class Registers>
bool wait_bits(Registers &r, uint32_t off, uint32_t bits, uint32_t expected) noexcept {
    for (unsigned i = 0; i < 2000; i++) {
        if ((r.read(off) & bits) == expected) return true;
        r.delay_us(10);
    }
    return false;
}

// RK3588 TRM Part 1 pp. 988,1004-1005 and Part 2 p.2922. Board routing assumes M0.
template <class Registers> void pins(Registers &ioc, Registers &sys) noexcept {
    ioc.write(0x24, masked(0xf0, 0x50));        // GPIO1_A5 HPD
    ioc.write(0x8c, masked(0xf000, 0x5000));    // GPIO4_B7 SCL
    ioc.write(0x90, masked(0xf, 5));            // GPIO4_C0 SDA
    sys.write(0x31c, masked(1 << 12, 1 << 12)); // SOC_CON7, Part 1 p.723
}

template <class Registers> bool plugged(Registers &sys) noexcept {
    return sys.read(0x384) & (1u << 16); // SOC_STATUS1 level, Part 1 p.727
}

// With `optional`, a board whose HPD never rises counts as connected. Once HPD was high it is known to work,
// and low means unplugged from then on.
struct Hotplug {
    bool optional = false, seen = false;

    template <class Registers> bool present(Registers &sys) noexcept {
        const bool high = plugged(sys);
        seen |= high;
        return high || (optional && !seen);
    }
};

enum class Power { ready, parent, repair, idle, smart };

template <class Registers> Power power_up(Registers &pmu, Registers &cru) noexcept {
    // Part 1 pp.1269-70. The secure parent is firmware owned. Do not touch its controls.
    if ((pmu.read(0x8180) & (1u << 28)) || (pmu.read(0x8120) & (1u << 23)) != 0)
        return Power::parent;     // pp.1186,1205
    cru.write(0x928, masked(15)); // VO1USB top, pp.166,201
    cru.write(0xb28, masked(10));
    cru.write(0x4b8, masked(0x3fff, 2)); // pp.93-94: GPLL / 3, low/H/P from matrix
    cru.write(0x8d0, masked(0x27ff));    // VOP roots, BIUs and VP0, pp.151-152
    cru.write(0x8d4, masked(0x308));     // VOP PMU, channel and GRF
    cru.write(0x8ec, masked(0x1b14));    // VO1 A/H/P, GRF, pp.155-156
    cru.write(0x8f0, masked(1 << 11));   // HDMI0 PCLK, ref, pp.157-158
    cru.write(0x8f4, masked(1));
    // Software power up with hardware repair. BISR, gate and BIU bit numbers differ.
    pmu.write(0x8208, masked(5, 5));                                       // VOP and VO1, p.1241
    pmu.write(0x820c, masked(0x8000, 0x8000));                             // Esmart
    pmu.write(0x8150, masked(10));                                         // pp.1196-97
    if (!wait_bits(pmu, 0x8290, 5u << 16, 5u << 16)) return Power::repair; // p.1265
    pmu.write(0x810c, masked(3u << 13));                                   // VOP and channel, p.1179
    pmu.write(0x8110, masked(0x41));                                       // VO1 and top, pp.1180-82
    constexpr unsigned buses = (3u << 13) | (0x41u << 16);
    if (!wait_bits(pmu, 0x8118, buses, 0) || !wait_bits(pmu, 0x8120, buses, 0))
        return Power::idle; // pp.1183-86

    cru.write(0xad0, masked(0xf0)); // BIUs and GRFs, pp.192,194
    cru.write(0xad4, masked(0x308));
    cru.write(0xaec, masked(0x1b00));
    // Reset both engines before taking ownership of their DMA and packet registers.
    cru.write(0xad0, masked(0x2300, 0x2300));
    cru.write(0xaf0, masked(1 << 11, 1 << 11)); // p.195
    cru.write(0xaf4, masked(1, 1));
    cru.delay_us(10); // conservative reset pulse
    cru.write(0xaf4, masked(1));
    cru.write(0xaf0, masked(1 << 11));
    cru.write(0xad0, masked(0x300)); // VP0 held until its clock is running
    return Power::ready;
}

template <class Registers> void route(Registers &vo, Registers &grf) noexcept {
    grf.write(8, masked(6, 2));           // VOP_CON2 HDMI0, uncompressed, Part 1 p.772
    vo.write(0, masked(0x60));            // normal H/V polarity, p.787
    vo.write(0xc, masked(0x1eff, 0xe50)); // p.790: HDMI0, DDC inputs, 8 bpc (5), RGB
    vo.write(0x10, masked(1));            // TMDS, p.791
    vo.write(0x24, masked(0xc00, 0x400)); // p.794: DDC master owns bus
}

// DwHdmiQpLib I2C sequence, using 16-byte bursts (Part 2 pp.2667-70,2860-62).
// One budget for all blocks, including sinks that keep returning partial status.
template <class Registers> Edid read_edid(Registers &tx, Registers &sys, Hotplug &hpd) noexcept {
    if (!hpd.present(sys)) return Edid::disconnected;
    constexpr unsigned status = 0x3020, mask = 0x3024, clear = 0x3028, control = 0xf4;
    constexpr unsigned done = 1, nack = 4;
    // DwHdmiI2cRead waits 20 ms for a transfer. A burst that hangs has to leave time for the single bytes.
    constexpr unsigned burst = 16, burst_polls = 400;
    tx.write(mask, done | nack);
    auto end = [&](Edid result) {
        tx.write(control, 0);
        tx.write(mask, 0);
        tx.write(clear, done | nack);
        return result;
    };
    unsigned budget = 10000, blocks = 1;
    uint8_t data[128];
    auto read_block = [&](unsigned b, unsigned bytes) {
        for (unsigned i = 0; i < 128; i += bytes) {
            const unsigned address = ((bytes - 1) << 20) | (((b & 1) * 128 + i) << 12) | (0x50 << 5);
            tx.write(clear, done | nack);
            tx.write(control, address);
            tx.write(control, address | (b < 2 ? 4 : 16));
            for (unsigned polls = 0;; ++polls) {
                if (!hpd.present(sys)) return Edid::disconnected;
                const unsigned s = tx.read(status);
                if (s & nack) return Edid::nack;
                if (s & done) break;
                if (!budget || (bytes == burst && polls == burst_polls)) return Edid::timeout;
                --budget;
                tx.delay_us(50);
            }
            tx.write(control, 0);
            for (unsigned j = 0; j < bytes; j += 4) {
                unsigned word = tx.read(0x10c + j);
                for (unsigned k = 0; k < 4 && j + k < bytes; k++)
                    data[i + j + k] = static_cast<uint8_t>(word >> (8 * k));
            }
        }
        return parse_block(data, b == 0);
    };
    for (unsigned b = 0; b < blocks; ++b) {
        if (b >= 8) return end(Edid::limit);
        if (b >= 2) tx.write(0xf8, ((b / 2) << 7) | 0x30);
        auto result = read_block(b, burst);
        if (result == Edid::invalid || result == Edid::nack || result == Edid::timeout) {
            // DwHdmiI2cRead: a longer transfer may report done before its data is there, one byte does not.
            tx.write(control, 0);
            tx.write(0xec, 1); // free the bus after a failed transfer, Part 2 pp.2667-68, DwHdmiI2cRead
            result = read_block(b, 1);
        }
        if (result != Edid::absent) return end(result);
        if (!b) blocks += data[126];
    }
    return end(Edid::absent);
}

// Only with VP0 running: the packet registers are in the video clock's domain, and a write to them without that
// clock ends in an external abort. False if the clock doesn't come, then nothing was written.
template <class Registers> bool video_packets(Registers &tx) noexcept {
    unsigned polls = 0;
    while (!tx.read(0xb8)) { // CMU_VIDQPCLK_FREQ in DwHdmiQpLib.h, the measured video clock
        if (++polls > 2000) return false;
        tx.delay_us(10);
    }
    // After reset the pixels go through the external HDCP 2 block, which nobody sets up here, so nothing
    // usable has to come out. Bypass it. Part 2 p.2688, DwHdmiQpSetup
    tx.write(0x8e0, tx.read(0x8e0) | 1);
    // Rekeying keepout in every frame, as DwHdmiQpSetup does for HDMI, not only with HDCP on. Part 2 p.2685
    tx.write(0x864, (tx.read(0x864) & ~0x300u) | 0x200);
    tx.write(0x968, 0); // HDMI TMDS, Part 2 pp.2695-96
    // AVI packet layout from DwHdmiQpLib, Part 2 pp.2730-31. RGB full range, 16:9.
    constexpr uint32_t sum = (256 - ((0x82 + 2 + 13 + 2 + 0x20 + 8 + kVic) & 255)) & 255;
    tx.write(0xbe0, (13 << 16) | (2 << 8));
    tx.write(0xbe4, (8u << 24) | (0x20 << 16) | (2 << 8) | sum);
    tx.write(0xbe8, kVic);
    for (unsigned r = 0xbec; r <= 0xbf0; r += 4)
        tx.write(r, 0);
    tx.write(0xaac, 2);                    // clear AVMUTE, pp.2715-18
    tx.write(0xaa8, (1 << 13) | (1 << 3)); // AVI and GCP
    return true;
}

inline constexpr uint32_t kFsEnable = 0xa0, kFsClear = 0xa4, kFsStatus = 0xa8; // Part 2 pp.871-73
inline constexpr uint32_t kVp = 0xc00, kDesktop = 0x1800, kPointer = 0x1a00;   // pp.824-25
inline constexpr uint32_t kLoad = 0x80018001u; // global and VP0 at frame start, pp.849-50
inline constexpr uint32_t kStandby = 1u << 31; // p.933

template <class Registers>
void window(Registers &v, uint32_t base, uint32_t pa, uint32_t w, uint32_t h, unsigned rid) noexcept {
    // Part 2 pp.954-58. Linear little-endian ARGB8888, physical addresses, stride in words.
    // As Vop2SetSmartWin does, leave AXI_CTRL (base + 8) alone. While this set its MMU bypass bit, the reads stopped
    // after a few lines and never finished. Addresses are physical without it, as paging is off (p.1048).
    v.write(base, 0); // no color conversion, p.954, Vop2SetSmartWin
    // Only the read IDs and no mirroring, p.955. Vop2SetSmartWin keeps the other bits as they are after reset, too.
    v.write(base + 4, (v.read(base + 4) & ~0x8001f1f0u) | ((rid + 1) << 12) | (rid << 4));
    v.write(base + 0x14, pa);
    v.write(base + 0x1c, w);
    const unsigned size = ((h - 1) << 16) | (w - 1);
    v.write(base + 0x20, size);
    v.write(base + 0x24, size);
    v.write(base + 0x28, 0);
    v.write(base + 0x30, 0x44); // no scaling, pp.958-60, both values as in Vop2SetupScale
    v.write(base + 0x34, 0);
    v.write(base + 0x10, 1);
}

template <class Registers> Power scan(Registers &v, Registers &cru, Registers &pmu, uint32_t pa) noexcept {
    cru.write(0x4c0, masked(3 << 7, 1 << 7)); // Part 1 p.94 VP0 from HDMI PHY pixel0
    cru.write(0xad0, masked(1 << 13));        // p.192
    v.write(0x34, v.read(0x34) & ~(1u << 7)); // Part 2 pp.859-61 Esmart1
    if (!wait_bits(pmu, 0x8294, 1u << 15, 1u << 15)) return Power::smart; // Part 1 p.1267
    // Part 2 pp.855-58,936 and Vop2CalcCruConfig: pixel/2 to interface, pixel/4 internally.
    v.write(0x30, 1 << 28);
    v.write(0x2c, 6 << 16);
    v.write(0x28, 8);
    v.write(kVp + 0xc, 2);
    v.write(0x600, 1 << 28);    // overlay for VP0, pp.895-99
    v.write(0x604, 0x76541032); // Esmart0 below Esmart1
    v.write(0x608, 0x7771);
    // Premultiplied source + destination * (1-alpha), pp.909-11.
    v.write(0x650, 0xff0124);
    v.write(0x654, 0xff0060);
    v.write(0x658, 0x24);
    v.write(0x65c, 0x60);
    // The background has to start together with the windows, or the picture is shifted by two pixels per cycle.
    // Pp.812-13: 54 cycles at the last mixer if Esmart waits 23, less two for each mixer after VP0's (0x608).
    // PreScanMaxDly in Vop2Dxe is 42 instead of 54. On the board that put the picture 24 pixels too far right.
    constexpr unsigned delay = 54 - 2 * (7 - 1);
    v.write(0x6f8, 0x17171717);  // the 23 cycles, p.933
    v.write(0x6e0, delay << 24); // p.930
    const auto &m = kMode;
    const auto h = m.h_blank - m.h_fp, y = m.v_blank - m.v_fp;
    const auto ha = (h << 16) | (h + m.width), va = (y << 16) | (y + m.height);
    v.write(kVp + 0x30, ((delay + m.width / 2 - 1) << 16) | m.h_sw); // pp.937-39
    v.write(kVp + 0x34, ha);
    v.write(kVp + 0x38, va);
    v.write(kVp + 0x48, ((m.width + m.h_blank) << 16) | m.h_sw);
    v.write(kVp + 0x4c, ha);
    v.write(kVp + 0x50, ((m.height + m.v_blank) << 16) | m.v_sw);
    v.write(kVp + 0x54, va);
    // Reset leaves a grey background on: 0xa0080200 on the board, not the manual's 0. It has to go for the windows
    // to show, but that alone is not enough, see AXI_CTRL in window(). Part 2 p.937, Vop2Init
    v.write(kVp + 0x2c, 0);
    window(v, kDesktop, pa, m.width, m.height, 10); // AXI read IDs 10 and 11 are the reset values, p.955
    // 12 and 13 have no source. The manual gives 10 and 11 as reset values for all four Esmarts (p.955) and
    // leaves it to the driver to share out the 15 IDs of a bus (p.790). Vop2Dxe never writes them.
    window(v, kPointer, pa + kPointerOffset, kSide, kSide, 12);
    v.write(kFsClear, masked(1, 1));
    v.write(kFsEnable, masked(1, 1));
    v.write(kVp, 0); // RGB888, leave standby, pp.933-35
    v.write(0, kLoad);
    return Power::ready;
}
} // namespace malum::rk3588_hdmi
