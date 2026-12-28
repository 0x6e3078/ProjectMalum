#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Bounded, freestanding Flattened Device Tree (FDT v17+) reader for the Raspberry Pi 5
 * firmware DTB handed to Stage-1 in x0 and recorded in /chosen "firmware-fdt".
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::firmware {

inline constexpr uint32_t kFirmwareFdtMax = 0x100000u;
inline constexpr uint32_t kFirmwareFdtHeader = 40u;

constexpr uint32_t load_be32(const uint8_t *value) noexcept {
    return (static_cast<uint32_t>(value[0]) << 24) | (static_cast<uint32_t>(value[1]) << 16) |
           (static_cast<uint32_t>(value[2]) << 8) | value[3];
}

constexpr bool range_valid(uint64_t pa, uint64_t size) noexcept {
    return pa != 0u && (pa & 7u) == 0u && size >= kFirmwareFdtHeader && size <= kFirmwareFdtMax;
}

struct FdtValue {
    const uint8_t *bytes = nullptr;
    uint32_t size = 0;
};

[[clang::minsize]] inline FdtValue find_fdt_property(const uint8_t *fdt, uint32_t size, const char *path,
                                                     const char *property) noexcept {
    if (!fdt || !path || !property || size < kFirmwareFdtHeader || size > kFirmwareFdtMax ||
        load_be32(fdt) != 0xd00dfeedu || load_be32(fdt + 4) != size || load_be32(fdt + 20) < 17u)
        return {};
    const uint32_t structure = load_be32(fdt + 8), strings = load_be32(fdt + 12);
    const uint32_t strings_size = load_be32(fdt + 32), structure_size = load_be32(fdt + 36);
    if ((structure & 3u) || structure < kFirmwareFdtHeader || structure > size ||
        structure_size > size - structure || strings > size || strings_size > size - strings)
        return {};

    uint32_t cursor = structure;
    const uint32_t end = structure + structure_size;
    constexpr unsigned kNoMatch = 0xffffu;
    unsigned matched[32]; // Each entry is set before increasing depth.
    unsigned depth = 0;
    while (end - cursor >= 4u) {
        const uint32_t token = load_be32(fdt + cursor);
        cursor += 4;
        switch (token) {
        case 1: { // FDT_BEGIN_NODE
            if (depth == sizeof(matched) / sizeof(matched[0])) return {};
            const uint32_t start = cursor;
            while (cursor < end && fdt[cursor])
                ++cursor;
            if (cursor == end) return {};
            unsigned length = cursor - start;
            unsigned prefix = depth ? matched[depth - 1] : 0;
            if (depth && prefix != kNoMatch) {
                if (path[prefix] != '/')
                    prefix = kNoMatch;
                else {
                    ++prefix;
                    for (unsigned i = 0; i < length; ++i) {
                        if (!path[prefix] || fdt[start + i] != static_cast<uint8_t>(path[prefix])) {
                            prefix = kNoMatch;
                            break;
                        }
                        ++prefix;
                    }
                    if (prefix != kNoMatch && path[prefix] && path[prefix] != '/') prefix = kNoMatch;
                }
            } else if (!depth && length)
                return {};
            matched[depth++] = prefix;
            cursor = (cursor + 4u) & ~3u;
            break;
        }
        case 2: // FDT_END_NODE
            if (!depth) return {};
            --depth;
            break;
        case 3: { // FDT_PROP
            if (!depth || end - cursor < 8u) return {};
            const uint32_t length = load_be32(fdt + cursor), offset = load_be32(fdt + cursor + 4);
            cursor += 8;
            if (length > end - cursor || offset >= strings_size) return {};
            const unsigned prefix = matched[depth - 1];
            if (prefix != kNoMatch && !path[prefix]) {
                uint32_t i = 0;
                while (i < strings_size - offset && property[i] &&
                       fdt[strings + offset + i] == static_cast<uint8_t>(property[i]))
                    ++i;
                if (i < strings_size - offset && !property[i] && !fdt[strings + offset + i])
                    return {fdt + cursor, length};
            }
            cursor += (length + 3u) & ~3u;
            break;
        }
        case 4: // FDT_NOP
            break;
        default:
            return {};
        }
        if (cursor > end) return {};
    }
    return {};
}

template <size_t N> bool text(FdtValue v, const char (&s)[N]) noexcept {
    if (!v.bytes || v.size != N) return false;
    for (size_t i = 0; i < N; ++i)
        if (v.bytes[i] != static_cast<uint8_t>(s[i])) return false;
    return true;
}

template <size_t N> bool cells(FdtValue v, const uint32_t (&a)[N]) noexcept {
    if (!v.bytes || v.size != N * 4u) return false;
    for (size_t i = 0; i < N; ++i)
        if (load_be32(v.bytes + 4u * i) != a[i]) return false;
    return true;
}

struct Tree {
    constexpr Tree(const uint8_t *p, uint32_t n) noexcept : data(p), size(n) {}
    const uint8_t *data;
    uint32_t size;

    FdtValue get(const char *node, const char *key) const noexcept {
        return find_fdt_property(data, size, node, key);
    }

    bool enabled(const char *node) const noexcept {
        const auto v = get(node, "status");
        return !v.bytes || text(v, "okay") || text(v, "ok");
    }

    uint32_t ph(const char *node) const noexcept {
        const auto v = get(node, "phandle");
        const uint32_t h = v.size == 4u ? load_be32(v.bytes) : 0u;
        return h == 0xffffffffu ? 0u : h;
    }
};

} // namespace malum::firmware

/* Forward bridge for the Malum -> Malum rename (chore/rename-malum-2): the clean-room HDMI audio sources
 * (hdmi_audio_*) are already written against malum::. Drop this block when the rename lands. */
namespace malum {
using namespace malum;
} // namespace malum
