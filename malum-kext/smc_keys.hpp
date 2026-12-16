#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
/* AppleSMC 80-byte ABI, key directory, attribute table, and integer-only binary32/sp78 encoders
 * shared between smc_pi5.cpp (freestanding, -mgeneral-regs-only) and host unit tests.
 */

#include <stddef.h>
#include <stdint.h>

#include "vc_mailbox.hpp"

namespace ravyn::smc {

/* Verified macOS 27.2.1 AppleSMC 80-byte ABI (selector 2 = KERNEL_INDEX_SMC) */
inline constexpr uint32_t kSmcSelOpen = 0u;
inline constexpr uint32_t kSmcSelClose = 1u;
inline constexpr uint32_t kSmcSelYpc = 2u;

inline constexpr uint8_t kSmcCmdReadKey = 5u;
inline constexpr uint8_t kSmcCmdWriteKey = 6u;
inline constexpr uint8_t kSmcCmdGetKeyFromIndex = 8u;
inline constexpr uint8_t kSmcCmdGetKeyInfo = 9u;

inline constexpr uint8_t kSmcResultSuccess = 0x00u;
inline constexpr uint8_t kSmcResultKeyNotFound = 0x84u;
inline constexpr uint8_t kSmcResultNotWritable = 0x86u;

inline constexpr uint8_t kSmcAttrReadable = 0x80u;

struct SmcKeyDataVers {
    uint8_t major;
    uint8_t minor;
    uint8_t build;
    uint8_t reserved;
    uint16_t release;
};

struct SmcKeyDataPLimit {
    uint16_t version;
    uint16_t length;
    uint32_t cpu_plimit;
    uint32_t gpu_plimit;
    uint32_t mem_plimit;
};

struct SmcKeyDataKeyInfo {
    uint32_t data_size;
    uint32_t data_type;
    uint8_t data_attributes;
    uint8_t _pad[3];
};

struct SmcKeyData {
    uint32_t key;               /* +0x00 */
    SmcKeyDataVers vers;        /* +0x04 (6B + 2B pad) */
    uint8_t _pad0[2];           /* +0x0A */
    SmcKeyDataPLimit plimit;    /* +0x0C (16B) */
    SmcKeyDataKeyInfo key_info; /* +0x1C (12B) */
    uint8_t result;             /* +0x28 */
    uint8_t status;             /* +0x29 */
    uint8_t data8;              /* +0x2A */
    uint8_t _pad1;              /* +0x2B */
    uint32_t data32;            /* +0x2C */
    uint8_t bytes[32];          /* +0x30 */
};

static_assert(sizeof(SmcKeyData) == 80u);
static_assert(offsetof(SmcKeyData, key_info) == 28u);
static_assert(offsetof(SmcKeyData, result) == 40u);
static_assert(offsetof(SmcKeyData, data8) == 42u);
static_assert(offsetof(SmcKeyData, data32) == 44u);
static_assert(offsetof(SmcKeyData, bytes) == 48u);

constexpr uint32_t fourcc(char a, char b, char c, char d) noexcept {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

inline constexpr uint32_t kTypeFlt = fourcc('f', 'l', 't', ' ');
inline constexpr uint32_t kTypeSp78 = fourcc('s', 'p', '7', '8');
inline constexpr uint32_t kTypeUi32 = fourcc('u', 'i', '3', '2');
inline constexpr uint32_t kTypeUi8 = fourcc('u', 'i', '8', ' ');

enum class KeyKind : uint8_t {
    KeyCount,
    SocTempFlt,
    SocTempSp78,
    NvmeTempFlt,
    VddCoreVolt,
    VddCoreCurr,
    FanNum,
    FanActualRpm,
    FanTargetRpm,
    FanMode,
};

struct KeyDef {
    uint32_t key;
    uint32_t data_type;
    uint32_t data_size;
    KeyKind kind;
    bool require_nvme;
    bool require_fan;
};

inline constexpr KeyDef kAllKeys[] = {
    {fourcc('#', 'K', 'E', 'Y'), kTypeUi32, 4u, KeyKind::KeyCount, false, false},
    {fourcc('T', 'p', '0', '1'), kTypeFlt, 4u, KeyKind::SocTempFlt, false, false},
    {fourcc('T', 'p', '0', '5'), kTypeFlt, 4u, KeyKind::SocTempFlt, false, false},
    {fourcc('T', 'C', '0', 'P'), kTypeSp78, 2u, KeyKind::SocTempSp78, false, false},
    {fourcc('T', 'C', '0', 'D'), kTypeSp78, 2u, KeyKind::SocTempSp78, false, false},
    {fourcc('T', 'g', '0', 'f'), kTypeFlt, 4u, KeyKind::SocTempFlt, false, false},
    {fourcc('T', 'H', '0', 'A'), kTypeFlt, 4u, KeyKind::NvmeTempFlt, true, false},
    {fourcc('V', 'D', '0', 'R'), kTypeFlt, 4u, KeyKind::VddCoreVolt, false, false},
    {fourcc('I', 'D', '0', 'R'), kTypeFlt, 4u, KeyKind::VddCoreCurr, false, false},
    {fourcc('F', 'N', 'u', 'm'), kTypeUi8, 1u, KeyKind::FanNum, false, false},
    {fourcc('F', '0', 'A', 'c'), kTypeFlt, 4u, KeyKind::FanActualRpm, false, true},
    {fourcc('F', '0', 'T', 'g'), kTypeFlt, 4u, KeyKind::FanTargetRpm, false, true},
    {fourcc('F', '0', 'm', 'd'), kTypeUi8, 1u, KeyKind::FanMode, false, true},
};

inline bool key_active(const KeyDef &k, bool has_nvme, const fan::Telemetry &ft) noexcept {
    if (k.require_nvme && !has_nvme) return false;
    if (k.require_fan && !ft.active) return false;
    if (k.kind == KeyKind::FanActualRpm) return ft.measured;
    if (k.kind == KeyKind::FanTargetRpm) return ft.controllable || ft.manual;
    if (k.kind == KeyKind::FanMode) return ft.automatic;
    return true;
}

inline uint32_t active_key_count(bool has_nvme, const fan::Telemetry &ft) noexcept {
    uint32_t n = 0u;
    for (const auto &k : kAllKeys) {
        if (key_active(k, has_nvme, ft)) ++n;
    }
    return n;
}

inline const KeyDef *find_key_by_index(uint32_t index, bool has_nvme, const fan::Telemetry &ft) noexcept {
    uint32_t cur = 0u;
    for (const auto &k : kAllKeys) {
        if (!key_active(k, has_nvme, ft)) continue;
        if (cur == index) return &k;
        ++cur;
    }
    return nullptr;
}

inline const KeyDef *find_key_by_code(uint32_t code, bool has_nvme, const fan::Telemetry &ft) noexcept {
    for (const auto &k : kAllKeys) {
        if (!key_active(k, has_nvme, ft)) continue;
        if (k.key == code) return &k;
    }
    return nullptr;
}

/* Observed on Mac17,7. Only advertise writable attributes for real controls. */
inline uint8_t attributes(KeyKind kind, const fan::Telemetry &ft) noexcept {
    if (kind == KeyKind::FanActualRpm) return 0x84u;
    if (kind == KeyKind::FanMode && (ft.controllable || ft.manual)) return 0xd0u;
    if (kind == KeyKind::FanTargetRpm) return ft.controllable ? 0xd4u : 0x84u;
    return kSmcAttrReadable;
}

/* Pure-integer IEEE-754 binary32 conversion (zero FP/NEON instructions for -mgeneral-regs-only). */
inline uint32_t u64_ratio_to_f32_bits(uint64_t num, uint64_t den) noexcept {
    if (num == 0ULL || den == 0ULL) return 0u;
    int exp = 0;
    while (((num | den) >> 38) != 0ULL) {
        num >>= 1;
        den >>= 1;
        if (den == 0ULL) return 0u;
    }
    while (num < den) {
        num <<= 1;
        --exp;
    }
    while (num >= (den << 1)) {
        den <<= 1;
        ++exp;
    }
    uint32_t sig = 0u;
    for (int bit = 23; bit >= 0; --bit) {
        if (num >= den) {
            sig |= (1u << bit);
            num -= den;
        }
        num <<= 1;
    }
    if (num >= den) {
        ++sig;
        if (sig == (1u << 24)) {
            sig >>= 1;
            ++exp;
        }
    }
    const int biased = exp + 127;
    if (biased <= 0) return 0u;
    if (biased >= 255) return 0x7F800000u;
    return (static_cast<uint32_t>(biased) << 23) | (sig & 0x7FFFFFu);
}

inline void put_le32(uint8_t *dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void put_be32(uint8_t *dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void put_sp78_from_millic(uint8_t *dst, uint32_t mc) noexcept {
    const uint32_t q8 = (mc * 256u + 500u) / 1000u;
    const uint16_t v = (q8 > 0x7FFFu) ? 0x7FFFu : static_cast<uint16_t>(q8);
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

/* Apple Silicon flt is little-endian binary32. Accept only positive finite
 * RPM, rounding to whole revolutions without using FP in the kernel. */
inline uint32_t target_rpm(const uint8_t *bytes) noexcept {
    uint32_t bits = 0u;
    for (unsigned i = 0u; i < 4u; ++i)
        bits |= static_cast<uint32_t>(bytes[i]) << (8u * i);
    const uint32_t exponent = bits >> 23;
    if (exponent < 127u || exponent > 150u) return 0u;
    const uint32_t shift = 150u - exponent;
    return ((bits & 0x7FFFFFu) + 0x800000u + ((1u << shift) >> 1)) >> shift;
}

} // namespace ravyn::smc
