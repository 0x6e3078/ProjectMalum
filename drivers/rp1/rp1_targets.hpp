#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "firmware_fdt.hpp"

namespace malum::header {
// A declaration describes board wiring. It is never evidence that a
// peripheral responded. Only direct children of the two supported buses
// are eligible. Copy the first (most specific) compatible before FDT release.
struct Target {
    Target *next;
    char compatible[64];
    uint32_t hz;
    uint8_t address, mode;
    bool spi;
};

struct Declaration {
    firmware::FdtValue compatible, reg, status, frequency;
    bool phase, polarity, unsupported;

    bool decode(bool spi, Target &out) const noexcept {
        using namespace firmware;
        if (unsupported || (status.bytes && !text(status, "ok") && !text(status, "okay")) || reg.size != 4 ||
            !compatible.size || compatible.bytes[compatible.size - 1])
            return false;
        const auto address = load_be32(reg.bytes);
        if (spi) {
            if (address > 1 || frequency.size != 4 || text(compatible, "spidev")) return false;
            out.hz = load_be32(frequency.bytes);
            if (!out.hz) return false;
            out.mode = unsigned(phase) | (unsigned(polarity) << 1);
        } else if (address < 8 || address >= 0x78)
            return false;
        for (unsigned i = 0; compatible.bytes[i]; ++i) {
            if (i >= sizeof(out.compatible) - 1) return false;
            out.compatible[i] = char(compatible.bytes[i]);
        }
        out.spi = spi;
        out.address = uint8_t(address);
        return out.compatible[0] != 0;
    }
};

namespace detail {
inline bool fdt_str_eq(const char *a, const char *b) noexcept {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}
} // namespace detail

// Bounded FDT walk extracting direct peripheral children of RP1 I2C1 and SPI0.
template <class AllocFn>
inline bool walk_targets(const uint8_t *b, uint32_t size, Target *&targets, AllocFn alloc) noexcept {
    using namespace firmware;
    if (!b || size < kFirmwareFdtHeader || size > kFirmwareFdtMax || load_be32(b) != 0xd00dfeedu)
        return false;
    const uint32_t total = load_be32(b + 4);
    const uint32_t off_struct = load_be32(b + 8);
    const uint32_t off_strings = load_be32(b + 12);
    const uint32_t version = load_be32(b + 20);
    const uint32_t size_strings = load_be32(b + 32);
    const uint32_t size_struct = load_be32(b + 36);
    if (total > size || version < 17u || off_struct > total || size_struct > total - off_struct ||
        off_strings > total || size_strings > total - off_strings || (off_struct & 3u) != 0u)
        return false;

    enum NodeKind : uint8_t { kOther = 0, kRoot, kAxi, kPcie2, kRp1, kI2C1, kSpi0, kTarget };
    constexpr uint32_t kMaxDepth = 16u;
    const uint8_t *strings = b + off_strings;
    const uint8_t *p = b + off_struct;
    const uint8_t *end = p + size_struct;
    NodeKind kinds[kMaxDepth]{};
    uint32_t depth = 0;
    Declaration target{};

    while (p + 4 <= end) {
        const uint32_t tok = load_be32(p);
        p += 4;
        if (tok == 1u) { // FDT_BEGIN_NODE
            const uint8_t *name = p;
            while (p < end && *p)
                ++p;
            if (p >= end) return false;
            const uint32_t name_len = static_cast<uint32_t>(p - name);
            p = name + ((name_len + 1u + 3u) & ~3u);
            if (depth >= kMaxDepth) return false;
            const NodeKind parent = depth ? kinds[depth - 1u] : kOther;
            NodeKind kind = kOther;
            const char *n = reinterpret_cast<const char *>(name);
            if (depth == 0u)
                kind = kRoot;
            else if (parent == kRoot && detail::fdt_str_eq(n, "axi"))
                kind = kAxi;
            else if (parent == kAxi && detail::fdt_str_eq(n, "pcie@1000120000"))
                kind = kPcie2;
            else if (parent == kPcie2 && detail::fdt_str_eq(n, "rp1"))
                kind = kRp1;
            else if (parent == kRp1 && detail::fdt_str_eq(n, "i2c@74000"))
                kind = kI2C1;
            else if (parent == kRp1 && detail::fdt_str_eq(n, "spi@50000"))
                kind = kSpi0;
            else if (parent == kI2C1 || parent == kSpi0) {
                kind = kTarget;
                target = {};
            }
            kinds[depth++] = kind;
        } else if (tok == 2u) { // FDT_END_NODE
            if (depth == 0u) return false;
            --depth;
            if (depth && kinds[depth] == kTarget) {
                Target item{};
                if (!target.decode(kinds[depth - 1u] == kSpi0, item)) continue;
                auto *prev = targets;
                while (prev && (prev->address != item.address || prev->spi != item.spi))
                    prev = prev->next;
                if (prev) {
                    prev->compatible[0] = 0;
                    prev->hz = 0;
                    continue;
                }
                auto *d = static_cast<Target *>(alloc(sizeof(item)));
                if (!d) continue;
                item.next = targets;
                *d = item;
                targets = d;
            }
        } else if (tok == 3u) { // FDT_PROP
            if (p + 8 > end) return false;
            const uint32_t len = load_be32(p);
            const uint32_t nameoff = load_be32(p + 4);
            p += 8;
            if (len > static_cast<uint32_t>(end - p) || nameoff >= size_strings) return false;
            const uint8_t *nm = strings + nameoff;
            const uint8_t *nm_end = strings + size_strings;
            const uint8_t *q = nm;
            while (q < nm_end && *q)
                ++q;
            if (q >= nm_end) return false;
            if (depth && kinds[depth - 1u] == kTarget) {
                const auto *key = reinterpret_cast<const char *>(nm);
                if (detail::fdt_str_eq(key, "compatible"))
                    target.compatible = {p, len};
                else if (detail::fdt_str_eq(key, "reg"))
                    target.reg = {p, len};
                else if (detail::fdt_str_eq(key, "status"))
                    target.status = {p, len};
                else if (detail::fdt_str_eq(key, "spi-max-frequency"))
                    target.frequency = {p, len};
                else if (detail::fdt_str_eq(key, "spi-cpha"))
                    target.phase = true;
                else if (detail::fdt_str_eq(key, "spi-cpol"))
                    target.polarity = true;
                else if (detail::fdt_str_eq(key, "spi-cs-high") || detail::fdt_str_eq(key, "spi-3wire") ||
                         detail::fdt_str_eq(key, "spi-lsb-first"))
                    target.unsupported = true;
            }
            p += (len + 3u) & ~3u;
        } else if (tok == 4u) { // FDT_NOP
            continue;
        } else if (tok == 9u) { // FDT_END
            return depth == 0u;
        } else {
            return false;
        }
    }
    return false;
}

} // namespace malum::header
