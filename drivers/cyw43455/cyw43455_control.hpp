#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_boot_firmware.hpp"

namespace malum::wifi_native {

inline constexpr unsigned kSdpcmHeader = 12;
inline constexpr unsigned kBcdcHeader = 16;
inline constexpr unsigned kControlPayloadMax = 2048;
inline constexpr unsigned kSdpcmRxMaximum = 2048;
inline constexpr unsigned kSdioF2Block = 512;
inline constexpr unsigned kSdpcmFirstRead = 64;
inline constexpr unsigned kSdpcmDataChannel = 2;
inline constexpr unsigned kSdpcmGlomChannel = 3;
inline constexpr unsigned kSdpcmGlomMaximum = 32768;
inline constexpr unsigned kSdpcmGlomFrames = 64;

constexpr unsigned sdpcm_round_block(unsigned bytes) noexcept {
    return (bytes + kSdioF2Block - 1) & ~(kSdioF2Block - 1);
}

// Bytes to put on the bus for one frame. Above one block, padding to whole blocks makes it one command
// instead of a block transfer followed by a byte transfer. The frame header holds the real length.
constexpr unsigned sdpcm_tx_padded(unsigned bytes, bool whole_blocks) noexcept {
    return whole_blocks && bytes > kSdioF2Block ? sdpcm_round_block(bytes) : (bytes + 3u) & ~3u;
}

inline constexpr unsigned kControlFrameMax =
    sdpcm_round_block(kSdpcmHeader + kBcdcHeader + kControlPayloadMax);
inline constexpr unsigned kControlRxMaximum =
    kSdpcmFirstRead + sdpcm_round_block(kSdpcmHeader + kBcdcHeader + kControlPayloadMax - kSdpcmFirstRead);

constexpr void store_le16(uint8_t *bytes, uint16_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8);
}

constexpr void pack_sdpcm_control(uint8_t *frame, uint16_t size, uint8_t sequence) noexcept {
    store_le16(frame, size);
    store_le16(frame + 2, static_cast<uint16_t>(~size));
    for (unsigned i = 4; i < kSdpcmHeader; ++i)
        frame[i] = 0;
    frame[4] = sequence;
    frame[7] = kSdpcmHeader;
}

constexpr unsigned sdpcm_remaining(unsigned bytes, unsigned capacity = kSdpcmRxMaximum) noexcept {
    if (bytes <= kSdpcmFirstRead) return 0;
    const unsigned tail = bytes - kSdpcmFirstRead;
    const unsigned padded = (tail + kSdioF2Block - 1u) & ~(kSdioF2Block - 1u);
    if (tail > kSdioF2Block && padded + kSdpcmFirstRead <= capacity) return padded;
    return (tail + 3u) & ~3u;
}

struct SdpcmHeader {
    uint16_t size;
    uint8_t channel;
    uint8_t offset;
    uint8_t credit;
    uint8_t flow;
    bool descriptor;
};

constexpr bool parse_sdpcm_header(const uint8_t *frame, size_t available, SdpcmHeader &out,
                                  unsigned limit = kSdpcmRxMaximum) noexcept {
    if (!frame || available < kSdpcmHeader) return false;
    const uint32_t tag = load_le32(frame);
    const auto size = static_cast<uint16_t>(tag);
    const auto inverse = static_cast<uint16_t>(tag >> 16);
    if (static_cast<uint16_t>(~size) != inverse || size < kSdpcmHeader || size > limit ||
        frame[7] < kSdpcmHeader || frame[7] > size)
        return false;
    out = {size, static_cast<uint8_t>(frame[5] & 15u), frame[7], frame[9], frame[8], (frame[5] & 0x80) != 0};
    return true;
}

struct SdpcmGlom {
    uint16_t segments[kSdpcmGlomFrames];
    unsigned count;
    unsigned bytes;
};

constexpr bool parse_sdpcm_glom_descriptor(const uint8_t *bytes, unsigned count, SdpcmGlom &glom) noexcept {
    glom.count = 0;
    glom.bytes = 0;
    if (!bytes || !count || (count & 1u) || count > 2 * kSdpcmGlomFrames) return false;
    for (unsigned i = 0; i < count; i += 2) {
        const unsigned length = bytes[i] | (static_cast<unsigned>(bytes[i + 1]) << 8);
        if (length < (i ? kSdpcmHeader : 2 * kSdpcmHeader) || length > kSdpcmRxMaximum ||
            length > kSdpcmGlomMaximum - glom.bytes)
            return false;
        glom.segments[glom.count++] = static_cast<uint16_t>(length);
        glom.bytes += length;
    }
    return true;
}

constexpr bool sdpcm_glom_subframe(const uint8_t *buffer, unsigned offset, unsigned segment,
                                   SdpcmHeader &frame) noexcept {
    return parse_sdpcm_header(buffer + offset, segment, frame) && frame.size <= segment &&
           !frame.descriptor && (frame.channel == 1 || frame.channel == kSdpcmDataChannel);
}

constexpr bool validate_sdpcm_glom(const uint8_t *buffer, const SdpcmGlom &glom,
                                   SdpcmHeader &outer) noexcept {
    if (!glom.count || !parse_sdpcm_header(buffer, glom.bytes, outer, kSdpcmGlomMaximum) ||
        outer.channel != kSdpcmGlomChannel || outer.descriptor ||
        sdpcm_round_block(outer.size) != sdpcm_round_block(glom.bytes) ||
        outer.offset > glom.segments[0] - kSdpcmHeader)
        return false;
    unsigned offset = outer.offset;
    for (unsigned index = 0; index < glom.count; ++index) {
        const unsigned segment = glom.segments[index] - (index ? 0u : outer.offset);
        SdpcmHeader frame{};
        if (!sdpcm_glom_subframe(buffer, offset, segment, frame) || offset + frame.size > outer.size)
            return false;
        offset += segment;
    }
    return true;
}

inline constexpr uint32_t kGetIovar = 262;
inline constexpr uint32_t kSetIovar = 263;

constexpr void store_le32(uint8_t *bytes, uint32_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8);
    bytes[2] = static_cast<uint8_t>(value >> 16);
    bytes[3] = static_cast<uint8_t>(value >> 24);
}

constexpr void pack_bcdc(uint8_t *header, uint32_t command, uint32_t bytes, uint16_t id, bool set) noexcept {
    store_le32(header, command);
    store_le32(header + 4, bytes);
    store_le32(header + 8, (static_cast<uint32_t>(id) << 16) | (set ? 2u : 0u));
    store_le32(header + 12, 0);
}

// An answer to an earlier request that had already timed out. It says nothing about the current one.
constexpr bool stale_bcdc(const uint8_t *message, size_t length, uint16_t id) noexcept {
    return message && length >= kBcdcHeader && (load_le32(message + 8) >> 16) != id;
}

constexpr bool match_bcdc(const uint8_t *message, size_t length, uint32_t command, uint16_t id,
                          uint32_t &status) noexcept {
    if (!message || length < kBcdcHeader || load_le32(message) != command) return false;
    const uint32_t flags = load_le32(message + 8);
    if ((flags >> 16) != id || (flags & 0xf000u)) return false;
    status = (flags & 1u) ? load_le32(message + 12) : 0;
    return !(flags & 1u) || status != 0;
}

} // namespace malum::wifi_native
