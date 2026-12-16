#pragma once
/* Clean-room SDHCI R2 (136-bit) CID decoder and boot-benchmark policy.
 *
 * SDHCI host controllers strip the trailing 8-bit CRC7 + end bit from R2 responses,
 * placing CID[127:104] in RESP3[23:0], CID[103:72] in RESP2[31:0], CID[71:40] in
 * RESP1[31:0], and CID[39:8] in RESP0[31:0]. Verified against Linux
 * drivers/mmc/host/sdhci.c (sdhci_read_rsp_136) and Pi 5 hardware CMD2 output
 * (CID=001b534d:38453453 -> MID=0x1b Samsung, OID="SM", PNM="8E4S...").
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::sd {

struct CardIdentity {
    bool valid;
    uint8_t mid;
    char oid[3];
    char pnm[6];
    uint8_t prv_major;
    uint8_t prv_minor;
    char vendor[24];
    char product[32];
    char revision[8];
};

namespace detail {
inline void copy_str(char *dst, size_t cap, const char *src) noexcept {
    if (!cap) return;
    size_t i = 0;
    while (src && src[i] && i + 1u < cap) {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

inline void append_str(char *dst, size_t cap, const char *src) noexcept {
    if (!cap) return;
    size_t len = 0;
    while (len < cap && dst[len])
        ++len;
    size_t i = 0;
    while (src && src[i] && len + 1u < cap) {
        dst[len++] = src[i++];
    }
    if (len < cap) dst[len] = '\0';
}

inline bool is_printable_ascii(uint8_t ch) noexcept {
    return ch >= 0x20u && ch <= 0x7Eu;
}

inline char hex_digit(uint8_t nib) noexcept {
    nib &= 0xFu;
    return static_cast<char>(nib < 10u ? ('0' + nib) : ('a' + (nib - 10u)));
}

inline const char *mid_vendor_name(uint8_t mid) noexcept {
    switch (mid) {
    case 0x01u:
        return "Panasonic";
    case 0x02u:
        return "Toshiba/Kioxia";
    case 0x03u:
        return "SanDisk";
    case 0x1Bu:
        return "Samsung";
    case 0x27u:
        return "Phison";
    case 0x28u:
        return "Lexar";
    case 0x41u:
        return "Kingston";
    case 0x74u:
        return "Transcend";
    case 0x82u:
        return "Sony";
    default:
        return nullptr;
    }
}
} // namespace detail

inline CardIdentity decode_sdhci_cid(const uint32_t resp[4], bool sdhc) noexcept {
    CardIdentity out{};
    detail::copy_str(out.vendor, sizeof(out.vendor), "Broadcom");
    detail::copy_str(out.product, sizeof(out.product), "BCM2712 SDHCI UHS-I SDXC");
    detail::copy_str(out.revision, sizeof(out.revision), "2.0");

    if (!resp) return out;
    const uint32_t r3 = resp[3];
    const uint32_t r2 = resp[2];
    const uint32_t r1 = resp[1];
    if ((r3 | r2 | r1 | resp[0]) == 0u) return out;

    out.mid = static_cast<uint8_t>((r3 >> 16) & 0xFFu);
    const uint8_t oid0 = static_cast<uint8_t>((r3 >> 8) & 0xFFu);
    const uint8_t oid1 = static_cast<uint8_t>(r3 & 0xFFu);
    out.oid[0] = detail::is_printable_ascii(oid0) ? static_cast<char>(oid0) : ' ';
    out.oid[1] = detail::is_printable_ascii(oid1) ? static_cast<char>(oid1) : ' ';
    out.oid[2] = '\0';

    const uint8_t raw_pnm[5] = {
        static_cast<uint8_t>((r2 >> 24) & 0xFFu), static_cast<uint8_t>((r2 >> 16) & 0xFFu),
        static_cast<uint8_t>((r2 >> 8) & 0xFFu),  static_cast<uint8_t>(r2 & 0xFFu),
        static_cast<uint8_t>((r1 >> 24) & 0xFFu),
    };
    size_t pnm_end = 5u;
    while (pnm_end > 0u && (raw_pnm[pnm_end - 1u] == ' ' || raw_pnm[pnm_end - 1u] == 0u))
        --pnm_end;
    bool pnm_ok = pnm_end > 0u;
    for (size_t i = 0; i < pnm_end; ++i) {
        if (!detail::is_printable_ascii(raw_pnm[i])) {
            pnm_ok = false;
            break;
        }
        out.pnm[i] = static_cast<char>(raw_pnm[i]);
    }
    out.pnm[pnm_ok ? pnm_end : 0u] = '\0';

    const uint8_t prv = static_cast<uint8_t>((r1 >> 16) & 0xFFu);
    out.prv_major = static_cast<uint8_t>((prv >> 4) & 0xFu);
    out.prv_minor = static_cast<uint8_t>(prv & 0xFu);

    if (const char *known = detail::mid_vendor_name(out.mid)) {
        detail::copy_str(out.vendor, sizeof(out.vendor), known);
    } else if (out.mid != 0u) {
        char buf[16] = "SD MID 0x";
        buf[9] = detail::hex_digit(static_cast<uint8_t>(out.mid >> 4));
        buf[10] = detail::hex_digit(out.mid);
        buf[11] = '\0';
        detail::copy_str(out.vendor, sizeof(out.vendor), buf);
    }

    if (pnm_ok) {
        detail::copy_str(out.product, sizeof(out.product), out.pnm);
        detail::append_str(out.product, sizeof(out.product), sdhc ? " SDHC/SDXC" : " SD");
    }

    if (out.prv_major < 10u && out.prv_minor < 10u) {
        out.revision[0] = static_cast<char>('0' + out.prv_major);
        out.revision[1] = '.';
        out.revision[2] = static_cast<char>('0' + out.prv_minor);
        out.revision[3] = '\0';
    }

    out.valid = (out.mid != 0u || pnm_ok);
    return out;
}

inline constexpr bool bench_enabled(bool arg_present, int arg_val) noexcept {
    return !(arg_present && arg_val == 0);
}

/* bcm2712-rpi-5-b.dts (&sdio1): cd-gpios = <&gio_aon 5 GPIO_ACTIVE_LOW>;
 * pinctrl emmc_aon_cd_pins on aon_gpio5 (gio_aon bank 0 @ 0x107d517c00). */
inline constexpr uint32_t kCdPinBit = (1u << 5);

inline constexpr bool cd_pin_present(uint32_t gio_aon_data) noexcept {
    return (gio_aon_data & kCdPinBit) == 0u;
}

struct CardDetectDebounce {
    enum class Transition : uint8_t { None, Removed, Inserted };
    bool initialized{false};
    bool present{false};
    uint8_t streak{0u};

    Transition sample(bool now_present) noexcept {
        if (!initialized) {
            initialized = true;
            present = now_present;
            streak = 0u;
            return Transition::None;
        }
        if (now_present == present) {
            streak = 0u;
            return Transition::None;
        }
        ++streak;
        if (streak >= 2u) {
            present = now_present;
            streak = 0u;
            return present ? Transition::Inserted : Transition::Removed;
        }
        return Transition::None;
    }
};

} // namespace ravyn::sd
