/* Host test driver for malum-kext/smc_keys.hpp and malum-kext/pmic_rails.hpp.
 * Built and invoked by tests/test_sensors.py. */

#include "pmic_rails.hpp"
#include "smc_keys.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace ravyn::smc;
namespace pmic = ravyn::pmic;
using ravyn::fan::Telemetry;

#define CHECK(expr)                                                                                        \
    do {                                                                                                   \
        if (!(expr)) {                                                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                          \
            return 1;                                                                                      \
        }                                                                                                  \
    } while (0)

static float bits_to_float(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static int case_smc_abi_layout() {
    CHECK(sizeof(SmcKeyData) == 80u);
    CHECK(offsetof(SmcKeyData, key_info) == 28u);
    CHECK(offsetof(SmcKeyData, result) == 40u);
    CHECK(offsetof(SmcKeyData, data8) == 42u);
    CHECK(offsetof(SmcKeyData, data32) == 44u);
    CHECK(offsetof(SmcKeyData, bytes) == 48u);
    CHECK(fourcc('#', 'K', 'E', 'Y') == 0x234B4559u);
    CHECK(kTypeFlt == 0x666C7420u);
    CHECK(kTypeSp78 == 0x73703738u);
    return 0;
}

static int case_smc_directory_no_fan_no_nvme() {
    Telemetry ft{};
    const uint32_t count = active_key_count(false, ft);
    CHECK(count == 9u);
    CHECK(find_key_by_code(fourcc('#', 'K', 'E', 'Y'), false, ft) != nullptr);
    CHECK(find_key_by_code(fourcc('F', 'N', 'u', 'm'), false, ft)->data_size == 1u);
    CHECK(find_key_by_code(fourcc('T', 'H', '0', 'A'), false, ft) == nullptr);
    CHECK(find_key_by_code(fourcc('F', '0', 'A', 'c'), false, ft) == nullptr);
    CHECK(find_key_by_code(fourcc('F', '0', 'T', 'g'), false, ft) == nullptr);
    CHECK(find_key_by_code(fourcc('F', '0', 'm', 'd'), false, ft) == nullptr);
    CHECK(find_key_by_index(count, false, ft) == nullptr);
    for (uint32_t i = 0; i < count; ++i) {
        const KeyDef *k = find_key_by_index(i, false, ft);
        CHECK(k != nullptr);
        CHECK(find_key_by_code(k->key, false, ft) == k);
    }
    return 0;
}

static int case_smc_directory_readonly_fan_and_nvme() {
    /* Malum default: fan active, automatic, measured, NOT controllable/manual. */
    Telemetry ft{};
    ft.active = true;
    ft.automatic = true;
    ft.measured = true;
    ft.controllable = false;
    ft.manual = false;

    const uint32_t count = active_key_count(true, ft);
    CHECK(count == 12u); /* 9 base + TH0A + F0Ac + F0md (no F0Tg) */
    const KeyDef *nvme = find_key_by_code(fourcc('T', 'H', '0', 'A'), true, ft);
    CHECK(nvme != nullptr && nvme->data_type == kTypeFlt && nvme->data_size == 4u);
    const KeyDef *ac = find_key_by_code(fourcc('F', '0', 'A', 'c'), true, ft);
    CHECK(ac != nullptr && ac->data_type == kTypeFlt && attributes(ac->kind, ft) == 0x84u);
    const KeyDef *mode = find_key_by_code(fourcc('F', '0', 'm', 'd'), true, ft);
    CHECK(mode != nullptr && mode->data_size == 1u && attributes(mode->kind, ft) == 0x80u);
    /* F0Tg is omitted when fan is not manually controllable. */
    CHECK(find_key_by_code(fourcc('F', '0', 'T', 'g'), true, ft) == nullptr);

    for (uint32_t i = 0; i < count; ++i) {
        const KeyDef *k = find_key_by_index(i, true, ft);
        CHECK(k != nullptr);
        CHECK(find_key_by_code(k->key, true, ft) == k);
    }
    CHECK(find_key_by_index(count, true, ft) == nullptr);
    return 0;
}

static int case_smc_directory_controllable_attributes() {
    Telemetry ft{};
    ft.active = true;
    ft.automatic = true;
    ft.measured = true;
    ft.controllable = true;

    CHECK(active_key_count(false, ft) == 12u);
    const KeyDef *mode = find_key_by_code(fourcc('F', '0', 'm', 'd'), false, ft);
    const KeyDef *target = find_key_by_code(fourcc('F', '0', 'T', 'g'), false, ft);
    CHECK(mode != nullptr && attributes(mode->kind, ft) == 0xd0u);
    CHECK(target != nullptr && attributes(target->kind, ft) == 0xd4u);
    return 0;
}

static int case_f32_ratio_conversion() {
    CHECK(u64_ratio_to_f32_bits(0ULL, 1000ULL) == 0u);
    CHECK(u64_ratio_to_f32_bits(1000ULL, 0ULL) == 0u);

    auto near = [](uint64_t num, uint64_t den, float expected, float tol) {
        const float got = bits_to_float(u64_ratio_to_f32_bits(num, den));
        return std::fabs(got - expected) <= tol;
    };
    CHECK(near(45125ULL, 1000ULL, 45.125f, 1e-5f));
    CHECK(near(82000ULL, 1000ULL, 82.0f, 1e-5f));
    CHECK(near(875000ULL, 1000000ULL, 0.875f, 1e-6f));
    CHECK(near(3125000ULL, 1000000ULL, 3.125f, 1e-6f));
    CHECK(near(4500ULL, 1ULL, 4500.0f, 1e-3f));
    CHECK(near(1ULL, 1000000ULL, 1e-6f, 1e-9f));
    /* Large numbers (> 2^38) exercise the down-shift loop. */
    CHECK(near(1ULL << 42, 1ULL << 40, 4.0f, 1e-5f));
    return 0;
}

static int case_sp78_and_endian_helpers() {
    uint8_t buf[4] = {};
    put_sp78_from_millic(buf, 0u);
    CHECK(buf[0] == 0x00u && buf[1] == 0x00u);

    put_sp78_from_millic(buf, 45500u); /* 45.5 C -> 45*256 + 128 = 0x2D80 */
    CHECK(buf[0] == 0x2Du && buf[1] == 0x80u);

    put_sp78_from_millic(buf, 200000u); /* saturates at 0x7FFF */
    CHECK(buf[0] == 0x7Fu && buf[1] == 0xFFu);

    put_le32(buf, 0x12345678u);
    CHECK(buf[0] == 0x78u && buf[1] == 0x56u && buf[2] == 0x34u && buf[3] == 0x12u);

    put_be32(buf, 0x12345678u);
    CHECK(buf[0] == 0x12u && buf[1] == 0x34u && buf[2] == 0x56u && buf[3] == 0x78u);
    return 0;
}

static int case_target_rpm_decode() {
    const uint8_t rpm[] = {0x00u, 0xd0u, 0x10u, 0x45u}; /* 2317.0f */
    const uint8_t nan[] = {0x00u, 0x00u, 0xc0u, 0x7fu};
    const uint8_t neg[] = {0x00u, 0x00u, 0x80u, 0xbfu};
    const uint8_t zero[] = {0x00u, 0x00u, 0x00u, 0x00u};
    CHECK(target_rpm(rpm) == 2317u);
    CHECK(target_rpm(nan) == 0u);
    CHECK(target_rpm(neg) == 0u);
    CHECK(target_rpm(zero) == 0u);
    return 0;
}

static int case_pmic_parse_full_output() {
    static constexpr const char kSample[] =
        " 3V7_WL_SW_A current(0)=0.04880000A\n"
        "   3V3_SYS_A current(1)=0.12500000A\n"
        "   1V8_SYS_A current(2)=0.25000000A\n"
        "  VDD_CORE_A current(7)=3.50000000A\n"
        " 3V7_WL_SW_V volt(8)=3.70210000V\n"
        "   3V3_SYS_V volt(9)=3.30150000V\n"
        "   1V8_SYS_V volt(10)=1.80020000V\n"
        "  VDD_CORE_V volt(15)=0.88000000V\r\n"
        "     EXT5V_V volt(24)=5.11200000V\n"
        "      BATT_V volt(25)=3.02000000V\n";

    const auto core = pmic::read(kSample, "VDD_CORE");
    CHECK(core.paired());
    CHECK(core.uv == 880000u);
    CHECK(core.ua == 3500000u);
    CHECK(core.microwatts() == 3080000ULL);

    const auto wl = pmic::read(kSample, "3V7_WL_SW");
    CHECK(wl.paired());
    CHECK(wl.uv == 3702100u);
    CHECK(wl.ua == 48800u);

    const auto ext5v = pmic::read(kSample, "EXT5V");
    CHECK(ext5v.voltage && !ext5v.current && !ext5v.paired());
    CHECK(ext5v.uv == 5112000u);

    const auto missing = pmic::read(kSample, "HDMI");
    CHECK(!missing.voltage && !missing.current && !missing.paired());
    return 0;
}

static int case_pmic_parse_rejects_malformed() {
    CHECK(!pmic::read(nullptr, "VDD_CORE").paired());
    CHECK(!pmic::read("", "VDD_CORE").paired());
    /* Truncated value without trailing unit suffix */
    CHECK(!pmic::read("VDD_CORE_V volt(15)=0.8800", "VDD_CORE").voltage);
    /* Wrong unit suffix */
    CHECK(!pmic::read("VDD_CORE_V volt(15)=0.8800A\n", "VDD_CORE").voltage);
    /* Trailing garbage */
    CHECK(!pmic::read("VDD_CORE_V volt(15)=0.8800V junk\n", "VDD_CORE").voltage);
    /* Empty fractional digits */
    CHECK(!pmic::read("VDD_CORE_V volt(15)=1.V\n", "VDD_CORE").voltage);
    /* Integer overflow (> UINT32_MAX micro-units) */
    CHECK(!pmic::read("VDD_CORE_V volt(15)=5000.0V\n", "VDD_CORE").voltage);
    return 0;
}

struct Case {
    const char *name;
    int (*fn)();
};

static constexpr Case kCases[] = {
    {"smc_abi_layout", case_smc_abi_layout},
    {"smc_directory_no_fan_no_nvme", case_smc_directory_no_fan_no_nvme},
    {"smc_directory_readonly_fan_and_nvme", case_smc_directory_readonly_fan_and_nvme},
    {"smc_directory_controllable_attributes", case_smc_directory_controllable_attributes},
    {"f32_ratio_conversion", case_f32_ratio_conversion},
    {"sp78_and_endian_helpers", case_sp78_and_endian_helpers},
    {"target_rpm_decode", case_target_rpm_decode},
    {"pmic_parse_full_output", case_pmic_parse_full_output},
    {"pmic_parse_rejects_malformed", case_pmic_parse_rejects_malformed},
};

int main(int argc, char **argv) {
    if (argc == 1) {
        for (const auto &c : kCases)
            std::printf("%s\n", c.name);
        return 0;
    }
    for (const auto &c : kCases) {
        if (std::strcmp(argv[1], c.name) == 0) return c.fn();
    }
    std::fprintf(stderr, "unknown case: %s\n", argv[1]);
    return 2;
}
