#pragma once
/* Card facts for System Information > Card Reader: SD Physical Layer field decoding only.
 *
 * resp[] is the SDHCI R2 response as the controller returns it (CRC stripped, CID[127:8] in
 * RESP3..RESP0, see sd_cid.hpp). SCR is the 8-byte ACMD51 register, most significant byte first.
 * Ported from Pectin (github.com/Cosmo/pectin, 3c57ff2, drivers/storage/sdhci) by Cosmo; used with
 * permission.
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::sd {

/* SCR SD_SPEC / SD_SPEC3 / SD_SPEC4 / SD_SPECX -> "Specification Version" as System Information prints it. */
inline const char *spec_version(const uint8_t scr[8]) noexcept {
    if (!scr) return "";
    const uint32_t spec = scr[0] & 0x0Fu;
    const uint32_t spec3 = (scr[2] >> 7) & 1u;
    const uint32_t spec4 = (scr[2] >> 2) & 1u;
    const uint32_t specx = ((scr[2] & 0x03u) << 2) | ((scr[3] >> 6) & 0x03u);
    if (spec == 2u && spec3) {
        if (specx >= 5u) return "9.xx";
        if (specx == 4u) return "8.xx";
        if (specx == 3u) return "7.xx";
        if (specx == 2u) return "6.xx";
        if (specx == 1u) return "5.xx";
        if (spec4) return "4.xx";
        return "3.00";
    }
    if (spec == 2u) return "2.00";
    if (spec == 1u) return "1.10";
    return "1.01";
}

/* SDXC above 32 GiB, otherwise SDHC for a block-addressed card and SD for a byte-addressed one. */
constexpr const char *card_type(uint64_t capacity_bytes, bool sdhc) noexcept {
    return capacity_bytes > (32ULL << 30) ? "SDXC" : (sdhc ? "SDHC" : "SD");
}

/* PSN, CID[55:24]. */
constexpr uint32_t cid_serial(const uint32_t resp[4]) noexcept {
    return ((resp[1] & 0xFFFFu) << 16) | (resp[0] >> 16);
}

/* MDT, CID[19:8]: "YYYY-MM", or "" when the month is not 1..12. */
inline void cid_date(const uint32_t resp[4], char (&out)[8]) noexcept {
    out[0] = '\0';
    const uint32_t mdt = resp[0] & 0xFFFu;
    const uint32_t year = 2000u + ((mdt >> 4) & 0xFFu);
    const uint32_t month = mdt & 0x0Fu;
    if (month < 1u || month > 12u) return;
    out[0] = static_cast<char>('0' + (year / 1000u) % 10u);
    out[1] = static_cast<char>('0' + (year / 100u) % 10u);
    out[2] = static_cast<char>('0' + (year / 10u) % 10u);
    out[3] = static_cast<char>('0' + year % 10u);
    out[4] = '-';
    out[5] = static_cast<char>('0' + month / 10u);
    out[6] = static_cast<char>('0' + month % 10u);
    out[7] = '\0';
}

/* OID, CID[119:104], for "Application ID". System Information prints it as two characters in
 * front of the product name, so 0 (leave it out) unless both bytes are printable ASCII. */
constexpr uint16_t cid_application_id(const uint32_t resp[4]) noexcept {
    const uint32_t a = (resp[3] >> 8) & 0xFFu, b = resp[3] & 0xFFu;
    return (a >= 0x20u && a < 0x7Fu && b >= 0x20u && b < 0x7Fu) ? static_cast<uint16_t>((a << 8) | b) : 0u;
}

} // namespace ravyn::sd
