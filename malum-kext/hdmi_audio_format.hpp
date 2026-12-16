#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Pure freestanding BCM2712 HDMI audio helpers:
 *   - EDID CTA-861 LPCM rate parsing and rate selection
 *   - VC6 PLL/RM TMDS clock recovery and HDMI ACR CTS calculation
 *   - Integer-only IEEE-754 float32 -> int16 PCM scaling (-mgeneral-regs-only safe)
 *   - IEC 60958 consumer PCM subframe packing with even parity
 *   - HDMI Audio InfoFrame and BCM2712 DMA40 control block builder
 *   - Firmware FDT DMA40 -> HDMI0/HDMI1 audio route discovery
 */

#include <stddef.h>
#include <stdint.h>

#include "firmware_fdt.hpp"

namespace ravyn::hdmi_audio {

inline constexpr uint32_t kChannels = 2;
inline constexpr uint32_t kBlockFrames = 192;
inline constexpr uint32_t kRingFrames = 64 * kBlockFrames;
inline constexpr uint32_t kDmaBytes = kRingFrames * kChannels * sizeof(uint32_t);

inline bool edid_checksum_ok(const uint8_t *block) noexcept {
    uint8_t sum = 0;
    for (size_t i = 0; i < 128; ++i)
        sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0;
}

struct PcmRate {
    uint32_t hz, n, mai_divider;
    uint8_t cta_bit, mai_code, iec_code;
};

// CTA LPCM flags, HDMI ACR N, MAI 108 MHz divider and IEC 60958 consumer sampling frequency.
// Prefer 48 kHz when the sink offers it.
inline constexpr PcmRate kPcmRates[] = {
    {48000, 6144, 2250u << 8, 4, 9, 2},
    {44100, 6272, (120000u << 8) | 48u, 2, 8, 0},
    {32000, 4096, 3375u << 8, 1, 7, 3},
    {96000, 12288, 1125u << 8, 16, 12, 10},
    {88200, 12544, (60000u << 8) | 48u, 8, 11, 8},
    {192000, 24576, (1125u << 8) | 1u, 64, 15, 14},
    {176400, 25088, (30000u << 8) | 48u, 32, 14, 12},
};

constexpr const PcmRate *supported_rate(uint8_t mask, uint32_t hz) noexcept {
    for (const auto &rate : kPcmRates) {
        if ((mask & rate.cta_bit) && (hz == 0 || hz == rate.hz)) return &rate;
    }
    return nullptr;
}

constexpr uint32_t tmds_clock(uint32_t rm, uint32_t vco, uint32_t ref, uint32_t post) noexcept {
    // VC6 offset = VCO / (2 * 54 MHz) in 9.22 fixed point, VCO = TMDS * 10 * divider.
    constexpr uint64_t kRefHz = 54000000;
    if ((ref & 0x23ffu) != 0x2036u || (post & 31u) != 9u || (vco & 0x400u) == 0 || (vco & 0x3ffu) == 0 ||
        (rm & 0x80000000u) == 0)
        return 0;
    const uint64_t scaled = (rm & 0x7fffffffu) * (2 * kRefHz);
    if (scaled < (7999999900ULL << 22) || scaled > (12000000100ULL << 22)) return 0;
    const uint64_t divisor = (static_cast<uint64_t>(vco & 0x3ffu) * 10) << 22;
    const uint64_t hz = (scaled + divisor / 2) / divisor;
    return hz >= 25000000 && hz <= 600000000 ? static_cast<uint32_t>(hz) : 0;
}

constexpr uint32_t audio_cts(uint32_t tmds_hz, const PcmRate &rate) noexcept {
    const uint64_t divisor = 128ULL * rate.hz;
    return static_cast<uint32_t>((static_cast<uint64_t>(tmds_hz) * rate.n + divisor / 2) / divisor);
}

inline uint8_t edid_lpcm_rates(const uint8_t *edid, size_t length) noexcept {
    constexpr uint8_t header[] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    if (!edid || length < 256 || !edid_checksum_ok(edid)) return 0;
    for (size_t i = 0; i < sizeof(header); ++i) {
        if (edid[i] != header[i]) return 0;
    }
    uint8_t rates = 0;
    for (size_t i = 1; i <= edid[126] && i < length / 128; ++i) {
        const uint8_t *cta = edid + i * 128;
        if (cta[0] != 2 || !edid_checksum_ok(cta)) continue;
        const unsigned end = cta[2];
        if (end != 0 && (end < 4 || end > 127)) continue;
        if (cta[3] & 0x40) rates |= 7;
        for (unsigned pos = 4; pos < end;) {
            const uint8_t tag = cta[pos++];
            const unsigned size = tag & 31;
            if (size > end - pos) break;
            if ((tag >> 5) == 1 && size % 3 == 0) {
                for (unsigned j = pos; j < pos + size; j += 3) {
                    if ((cta[j] >> 3) == 1 && (cta[j] & 7) >= 1 && (cta[j + 2] & 1)) {
                        rates |= cta[j + 1] & 0x7f;
                    }
                }
            }
            pos += size;
        }
    }
    return rates;
}

/* XNU calls this code with SIMD unavailable. Scale the IEEE-754 sample using integer fields. */
constexpr int16_t pcm16(uint32_t bits) noexcept {
    const uint32_t exponent = (bits >> 23) & 255;
    const uint32_t fraction = bits & 0x7fffff;
    if (exponent < 112 || (exponent == 255 && fraction != 0)) return 0;
    const bool negative = (bits >> 31) != 0;
    if (exponent >= 127) return negative ? -32768 : 32767;
    const int32_t magnitude = static_cast<int32_t>((0x800000 | fraction) >> (135 - exponent));
    return static_cast<int16_t>(negative ? -magnitude : magnitude);
}

constexpr uint32_t subframe(int16_t sample, uint32_t frame, unsigned channel, uint8_t iec_rate) noexcept {
    const unsigned block_frame = frame % kBlockFrames;
    const uint8_t status[] = {0x04, 0, 0, iec_rate, 0x02}; // Consumer PCM, 16 bits
    const bool status_bit =
        block_frame < sizeof(status) * 8 && ((status[block_frame / 8] >> (block_frame % 8)) & 1);
    uint32_t word = (static_cast<uint32_t>(static_cast<uint16_t>(sample)) << 12) |
                    (static_cast<uint32_t>(status_bit) << 30);
    // Fold bits 4 through 30 to an even parity bit. The preamble is outside parity.
    uint32_t parity = word;
    parity ^= parity >> 16;
    parity ^= parity >> 8;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    return word | ((parity & 1) << 31) | (channel ? 4u : (block_frame == 0 ? 8u : 2u));
}

struct AudioInfoFrame {
    uint32_t words[9]{};
};

constexpr AudioInfoFrame stereo_info_frame() noexcept {
    // Type, version, length, checksum, PB1 (two channels), and stream-defined format.
    return {{0x000a0184u, 0x00000170u}};
}

struct DmaControlBlock {
    uint32_t transfer_info, source, source_info, dest, dest_info, length, next, reserved;
};
static_assert(sizeof(DmaControlBlock) == 32);

constexpr bool dma_block(uint64_t samples, uint64_t block, uint64_t fifo, uint32_t dreq,
                         DmaControlBlock &out) noexcept {
    constexpr uint64_t kRamLimit = 0x1000000000ULL;
    if (samples == 0 || block == 0 || fifo == 0 || (fifo & 3) || fifo >= (1ULL << 40) || dreq == 0 ||
        dreq > 31 || (samples & 15) || (block & 31) || samples > kRamLimit - kDmaBytes ||
        block > kRamLimit - sizeof(out) || ((samples + kDmaBytes) >> 32) != (samples >> 32) ||
        (block < samples + kDmaBytes && block + sizeof(out) > samples))
        return false;
    constexpr uint32_t kWaitResponse = 1u << 2;
    constexpr uint32_t kDestDreq = 1u << 15;
    constexpr uint32_t kSourceIncrement = 1u << 12;
    constexpr uint32_t kSource128Bit = 2u << 13;
    out = {kWaitResponse | (dreq << 9) | kDestDreq,
           static_cast<uint32_t>(samples),
           static_cast<uint32_t>(samples >> 32) | kSourceIncrement | kSource128Bit,
           static_cast<uint32_t>(fifo),
           static_cast<uint32_t>(fifo >> 32),
           kDmaBytes,
           static_cast<uint32_t>(block >> 5),
           0};
    return true;
}

struct HdmiAudioRoute {
    bool valid = false;
    uint32_t dma_request = 0;
    const char *compatible = nullptr;
};

inline HdmiAudioRoute discover_hdmi_audio_route(const firmware::Tree &tree, uint32_t port) noexcept {
    if (port >= 2u) return {};
    constexpr char kDmaPath[] = "/axi/dma@10600";
    constexpr char kDmaCompat[] = "brcm,bcm2712-dma";
    const auto dma_compat = tree.get(kDmaPath, "compatible");
    if (!dma_compat.bytes || dma_compat.size < sizeof(kDmaCompat)) return {};
    for (size_t i = 0; i < sizeof(kDmaCompat); ++i) {
        if (dma_compat.bytes[i] != static_cast<uint8_t>(kDmaCompat[i])) return {};
    }
    const uint32_t dma_phandle = tree.ph(kDmaPath);
    const auto dma_cells = tree.get(kDmaPath, "#dma-cells");
    const auto dma_mask = tree.get(kDmaPath, "brcm,dma-channel-mask");
    if (!dma_phandle || dma_cells.size != 4u || firmware::load_be32(dma_cells.bytes) != 1u ||
        dma_mask.size != 4u || (firmware::load_be32(dma_mask.bytes) & (1u << 10)) == 0u) {
        return {};
    }

    const char *hdmi_path = port == 0u ? "/soc@107c000000/hdmi@7c701400" : "/soc@107c000000/hdmi@7c706400";
    const char *expected_compat = port == 0u ? "brcm,bcm2712-hdmi0" : "brcm,bcm2712-hdmi1";
    constexpr size_t kCompatLen = sizeof("brcm,bcm2712-hdmi0");
    const auto hdmi_compat = tree.get(hdmi_path, "compatible");
    if (!hdmi_compat.bytes || hdmi_compat.size < kCompatLen) return {};
    for (size_t i = 0; i < kCompatLen; ++i) {
        if (hdmi_compat.bytes[i] != static_cast<uint8_t>(expected_compat[i])) return {};
    }

    const auto dmas = tree.get(hdmi_path, "dmas");
    if (!dmas.bytes || dmas.size != 8u) return {};
    const uint32_t parent = firmware::load_be32(dmas.bytes);
    const uint32_t request = firmware::load_be32(dmas.bytes + 4);
    if (parent != dma_phandle || (request & 31u) == 0u) return {};

    return {true, request, expected_compat};
}

} // namespace ravyn::hdmi_audio
