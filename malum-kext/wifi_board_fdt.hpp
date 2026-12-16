#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::wifi_native {

inline constexpr uint32_t kFirmwareFdtMax = 0x100000u;
inline constexpr uint32_t kFirmwareFdtHeader = 40u;

constexpr uint32_t load_be32(const uint8_t *value) noexcept {
    return (static_cast<uint32_t>(value[0]) << 24) | (static_cast<uint32_t>(value[1]) << 16) |
           (static_cast<uint32_t>(value[2]) << 8) | value[3];
}

constexpr bool wifi_mac_valid(const uint8_t (&mac)[6]) noexcept {
    return !(mac[0] & 1u) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}

struct FdtValue {
    const uint8_t *bytes = nullptr;
    uint32_t size = 0;
};

[[clang::minsize]] inline FdtValue find_fdt_property(const uint8_t *fdt, uint32_t size, const char *path,
                                                     const char *property) noexcept {
    if (!fdt || size < kFirmwareFdtHeader || size > kFirmwareFdtMax || load_be32(fdt) != 0xd00dfeedu ||
        load_be32(fdt + 4) != size || load_be32(fdt + 20) < 17u)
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

inline bool wifi_mac_from_fdt(const uint8_t *fdt, uint32_t size, uint8_t (&out)[6]) noexcept {
    const FdtValue alias = find_fdt_property(fdt, size, "/aliases", "wifi0");
    if (alias.size < 2 || alias.size > 256 || alias.bytes[0] != '/' || alias.bytes[alias.size - 1])
        return false;
    for (unsigned i = 0; i + 1 < alias.size; ++i)
        if (!alias.bytes[i]) return false;
    const FdtValue value =
        find_fdt_property(fdt, size, reinterpret_cast<const char *>(alias.bytes), "local-mac-address");
    if (value.size != 6) return false;
    uint8_t mac[6]{};
    for (unsigned i = 0; i < 6; ++i)
        mac[i] = value.bytes[i];
    if (!wifi_mac_valid(mac)) return false;
    for (unsigned i = 0; i < 6; ++i)
        out[i] = mac[i];
    return true;
}

} // namespace ravyn::wifi_native
