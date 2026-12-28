#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Raspberry Pi 5 / CM5 / Pi 500+ facts for System Information (system_profiler) that only the
 * firmware knows: the LPDDR4X SDRAM vendor (mode register MR5), SPI EEPROM bootloader version,
 * board model/revision name, and Cortex-A76 cluster properties. Published on IODeviceTree:/chosen,
 * /product, and /cpus, where Apple silicon's reporters look for them.
 */

#include <stdint.h>

namespace malum::sysinfo {

inline bool str_eq_prefix(const char *s, const char *prefix) noexcept {
    for (; *prefix; ++s, ++prefix)
        if (*s != *prefix) return false;
    return true;
}

/* JEDEC LPDDR manufacturer IDs (MR5) of SDRAM makers; values per JESD209 / vendor datasheets.
 * An ID not listed here is published as dram-vendor-id only, never as a guessed name. */
inline const char *jedec_vendor_name(uint32_t id) noexcept {
    switch (id) {
    case 0x01u:
        return "Samsung";
    case 0x05u:
        return "Nanya";
    case 0x06u:
        return "SK hynix";
    case 0x08u:
        return "Winbond";
    case 0x09u:
        return "ESMT";
    case 0xFFu:
        return "Micron";
    default:
        return nullptr;
    }
}

/* Value after the last "data:" in a readmr response; decimal or 0x-hex. */
inline bool parse_readmr(const char *resp, uint32_t *out) noexcept {
    if (!resp || !out) return false;
    const char *data = nullptr;
    for (const char *p = resp; *p; ++p)
        if (str_eq_prefix(p, "data:")) data = p + 5;
    if (!data) return false;
    while (*data == ' ')
        ++data;
    uint32_t base = 10u;
    if (data[0] == '0' && (data[1] == 'x' || data[1] == 'X')) {
        base = 16u;
        data += 2;
    }
    uint32_t v = 0;
    bool any = false;
    for (;; ++data) {
        uint32_t d;
        const char c = *data;
        if (c >= '0' && c <= '9')
            d = static_cast<uint32_t>(c - '0');
        else if (base == 16u && c >= 'a' && c <= 'f')
            d = static_cast<uint32_t>(c - 'a' + 10);
        else if (base == 16u && c >= 'A' && c <= 'F')
            d = static_cast<uint32_t>(c - 'A' + 10);
        else
            break;
        v = v * base + d;
        any = true;
        if (v > 0xFFFFu) return false;
    }
    if (!any) return false;
    *out = v;
    return true;
}

/* Multi-line gencmd output -> one line: drop the "Copyright ..." line, collapse whitespace. */
inline void one_line(const char *in, char *out, uint32_t out_len) noexcept {
    if (!out || out_len == 0u) return;
    if (!in) {
        out[0] = '\0';
        return;
    }
    uint32_t o = 0;
    bool space = false;
    const char *line = in;
    while (*line && o + 1u < out_len) {
        const char *end = line;
        while (*end && *end != '\n')
            ++end;
        if (!str_eq_prefix(line, "Copyright")) {
            for (const char *p = line; p < end && o + 1u < out_len; ++p) {
                const char c = (*p == '\t' || *p == '\r') ? ' ' : *p;
                if (c == ' ') {
                    space = (o != 0u);
                    continue;
                }
                if (space && o + 2u < out_len) out[o++] = ' ';
                space = false;
                out[o++] = c;
            }
            space = (o != 0u);
        }
        line = *end ? end + 1 : end;
    }
    out[o] = '\0';
}

inline void append_cstr(char *dst, uint32_t cap, uint32_t &pos, const char *s) noexcept {
    while (*s && pos + 1u < cap)
        dst[pos++] = *s++;
    dst[pos] = '\0';
}

inline void append_u32(char *dst, uint32_t cap, uint32_t &pos, uint32_t v) noexcept {
    char tmp[12];
    uint32_t n = 0u;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    } while (v && n < sizeof(tmp));
    while (n > 0u && pos + 1u < cap)
        dst[pos++] = tmp[--n];
    dst[pos] = '\0';
}

/* Both keyboard models share type 0x19. The factory memory field (bits 22:20) distinguishes the 16 GB 500+ from the
 * 8 GB 500. */
inline bool is_500_plus(uint32_t rev) noexcept {
    return ((rev >> 4) & 0xFFu) == 0x19u && ((rev >> 20) & 7u) == 6u;
}

/* macOS picks the picture in About This Mac by model and colour. The board type stands in for the colour
 * (MalumTypes.bundle), bit 8 marks the 500+. MobileGestalt reads the last of four words. From Pectin 13973282. */
inline bool format_housing_color(uint32_t rev, uint32_t (&out)[4]) noexcept {
    if ((rev & (1u << 23)) == 0u) return false;
    out[0] = out[1] = out[2] = 0u;
    out[3] = (rev >> 4) & 0xFFu;
    if (is_500_plus(rev)) out[3] |= 0x100u;
    return true;
}

// About This Mac displays the model and the parenthesized revision separately.
inline bool format_product_name(uint32_t rev, char *out, uint32_t cap) noexcept {
    if ((rev & (1u << 23)) == 0u || !out || cap < 32u) return false;
    const uint32_t type = (rev >> 4) & 0xFFu;
    const uint32_t pcb_rev = rev & 0xFu;
    uint32_t pos = 0u;
    out[0] = '\0';

    switch (type) {
    case 0x17u:
        append_cstr(out, cap, pos, "Raspberry Pi 5 (Model B, Rev 1.");
        break;
    case 0x18u:
        append_cstr(out, cap, pos, "Raspberry Pi CM5 (eMMC, Rev 1.");
        break;
    case 0x19u:
        append_cstr(out, cap, pos,
                    is_500_plus(rev) ? "Raspberry Pi 500+ (Rev 1." : "Raspberry Pi 500 (Rev 1.");
        break;
    case 0x1au:
        append_cstr(out, cap, pos, "Raspberry Pi CM5 (Lite, Rev 1.");
        break;
    default: {
        static constexpr char kHex[] = "0123456789abcdef";
        append_cstr(out, cap, pos, "Raspberry Pi (Board 0x");
        if (pos + 2u < cap) {
            out[pos++] = kHex[(type >> 4) & 0xFu];
            out[pos++] = kHex[type & 0xFu];
            out[pos] = '\0';
        }
        append_cstr(out, cap, pos, ", Rev 1.");
        break;
    }
    }
    append_u32(out, cap, pos, pcb_rev);
    append_cstr(out, cap, pos, ")");
    return pos > 0u;
}

inline const char *decode_soc_name(uint32_t rev) noexcept {
    if ((rev & (1u << 23)) == 0u) return nullptr;
    switch ((rev >> 12) & 0xFu) {
    case 0u:
        return "Broadcom BCM2835";
    case 1u:
        return "Broadcom BCM2836";
    case 2u:
        return "Broadcom BCM2837";
    case 3u:
        return "Broadcom BCM2711";
    case 4u:
        return "Broadcom BCM2712";
    default:
        return nullptr;
    }
}

/* Needs malum::mbox::init() first. Safe to call once; failures only leave fields unset. */
void publish() noexcept;

} // namespace malum::sysinfo
