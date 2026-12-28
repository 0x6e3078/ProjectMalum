/* Host test driver for boards/raspberry-pi-5/kext/smc_keys.hpp and drivers/bcm2712/pmic_rails.hpp.
 * Built and invoked by tests/test_sensors.py. */

#include "pmic_rails.hpp"
#include "smc_keys.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace malum::smc;
namespace pmic = malum::pmic;
using malum::fan::Telemetry;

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

    const uint32_t count = active_key_count(false, ft);
    CHECK(count == 18u);
    CHECK(active_key_count(true, ft) == 19u);

    const KeyDef *fnum = find_key_by_code(fourcc('F', 'N', 'u', 'm'), false, ft);
    const KeyDef *ac = find_key_by_code(fourcc('F', '0', 'A', 'c'), false, ft);
    const KeyDef *mn = find_key_by_code(fourcc('F', '0', 'M', 'n'), false, ft);
    const KeyDef *mx = find_key_by_code(fourcc('F', '0', 'M', 'x'), false, ft);
    const KeyDef *target = find_key_by_code(fourcc('F', '0', 'T', 'g'), false, ft);
    const KeyDef *mode_u = find_key_by_code(fourcc('F', '0', 'M', 'd'), false, ft);
    const KeyDef *mode_l = find_key_by_code(fourcc('F', '0', 'm', 'd'), false, ft);
    const KeyDef *desc = find_key_by_code(fourcc('F', '0', 'I', 'D'), false, ft);
    const KeyDef *force = find_key_by_code(fourcc('F', 'S', '!', ' '), false, ft);
    const KeyDef *test = find_key_by_code(fourcc('F', 't', 's', 't'), false, ft);

    CHECK(fnum != nullptr && fnum->data_type == kTypeUi8 && fnum->data_size == 1u &&
          attributes(fnum->kind, ft) == kSmcAttrReadable);
    CHECK(ac != nullptr && ac->data_type == kTypeFlt && ac->data_size == 4u &&
          attributes(ac->kind, ft) == 0x84u);
    CHECK(mn != nullptr && mn->data_type == kTypeFlt && mn->data_size == 4u &&
          attributes(mn->kind, ft) == 0x84u);
    CHECK(mx != nullptr && mx->data_type == kTypeFlt && mx->data_size == 4u &&
          attributes(mx->kind, ft) == 0x84u);
    CHECK(target != nullptr && target->data_type == kTypeFlt && target->data_size == 4u &&
          attributes(target->kind, ft) == 0xd4u);
    CHECK(mode_u != nullptr && mode_u->data_type == kTypeUi8 && mode_u->data_size == 1u &&
          attributes(mode_u->kind, ft) == 0xd0u);
    CHECK(mode_l != nullptr && mode_l->data_type == kTypeUi8 && mode_l->data_size == 1u &&
          attributes(mode_l->kind, ft) == 0xd0u);
    CHECK(desc != nullptr && desc->data_type == kTypeFds && desc->data_size == 16u &&
          attributes(desc->kind, ft) == kSmcAttrReadable);
    CHECK(force != nullptr && force->data_type == kTypeUi16 && force->data_size == 2u &&
          attributes(force->kind, ft) == 0xd0u);
    CHECK(test != nullptr && test->data_type == kTypeUi8 && test->data_size == 1u &&
          attributes(test->kind, ft) == 0xd0u);
    CHECK(find_key_by_code(fourcc('F', '0', 'S', 'f'), false, ft) == nullptr);

    for (uint32_t i = 0u; i < count; ++i) {
        const KeyDef *k = find_key_by_index(i, false, ft);
        CHECK(k != nullptr);
        CHECK(find_key_by_code(k->key, false, ft) == k);
    }
    CHECK(find_key_by_index(count, false, ft) == nullptr);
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

static SmcKeyData make_write(uint32_t key, uint32_t data_type, uint32_t data_size) {
    SmcKeyData in{};
    in.key = key;
    in.data8 = kSmcCmdWriteKey;
    in.key_info.data_type = data_type;
    in.key_info.data_size = data_size;
    return in;
}

static int case_smc_fan_encoding_and_decode() {
    CHECK(kTypeFpe2 == fourcc('f', 'p', 'e', '2'));
    CHECK(kTypeUi16 == fourcc('u', 'i', '1', '6'));
    CHECK(kTypeFds == fourcc('{', 'f', 'd', 's'));

    uint8_t be[2] = {};
    put_be16(be, 0x0001u);
    CHECK(be[0] == 0x00u && be[1] == 0x01u);
    put_be16(be, 0x1234u);
    CHECK(be[0] == 0x12u && be[1] == 0x34u);

    uint8_t desc[16] = {};
    std::memset(desc, 0xAA, sizeof(desc));
    put_fan0_desc(desc);
    CHECK(desc[0] == 1u && desc[1] == 1u && desc[2] == 0u && desc[3] == 0u);
    static constexpr char kExpectedName[12] = {'P', 'i', ' ', '5', ' ', 'F', 'a', 'n', 0, 0, 0, 0};
    CHECK(std::memcmp(desc + 4, kExpectedName, sizeof(kExpectedName)) == 0);

    auto f32_bytes = [](float f, uint8_t dst[4]) {
        uint32_t bits = 0u;
        std::memcpy(&bits, &f, sizeof(bits));
        put_le32(dst, bits);
    };

    uint8_t b[4] = {};
    uint32_t rpm = 999u;
    f32_bytes(0.0f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 0u);
    f32_bytes(-0.0f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 0u);
    f32_bytes(0.25f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 0u);
    f32_bytes(0.5f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 1u);
    f32_bytes(2317.0f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 2317u);
    f32_bytes(2500.6f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 2501u);
    f32_bytes(1.0e9f, b);
    CHECK(decode_f32_rpm(b, rpm) && rpm == 0xFFFFFFu);

    f32_bytes(-1.0f, b);
    CHECK(!decode_f32_rpm(b, rpm));
    const uint8_t nan_b[] = {0x00u, 0x00u, 0xC0u, 0x7Fu};
    const uint8_t inf_b[] = {0x00u, 0x00u, 0x80u, 0x7Fu};
    const uint8_t ninf_b[] = {0x00u, 0x00u, 0x80u, 0xFFu};
    CHECK(!decode_f32_rpm(nan_b, rpm));
    CHECK(!decode_f32_rpm(inf_b, rpm));
    CHECK(!decode_f32_rpm(ninf_b, rpm));
    return 0;
}

static int case_smc_write_permissions_and_validation() {
    Telemetry ro{};
    ro.active = true;
    ro.automatic = true;
    ro.measured = true;
    ro.controllable = false;
    ro.manual = false;

    /* Readonly fan rejects F0md write; controllable-only keys are not found. */
    SmcKeyData in = make_write(fourcc('F', '0', 'm', 'd'), kTypeUi8, 1u);
    in.bytes[0] = 1u;
    WriteOutcome w = decode_write(in, true, ro);
    CHECK(w.result == kSmcResultNotWritable && w.action == WriteAction::None);

    w = decode_write(make_write(fourcc('F', '0', 'M', 'd'), kTypeUi8, 1u), true, ro);
    CHECK(w.result == kSmcResultKeyNotFound && w.action == WriteAction::None);

    Telemetry ft = ro;
    ft.controllable = true;

    /* Unknown key returns KeyNotFound. */
    w = decode_write(make_write(fourcc('F', '0', 'S', 'f'), kTypeFlt, 4u), true, ft);
    CHECK(w.result == kSmcResultKeyNotFound && w.action == WriteAction::None);

    /* Read-only keys reject writes with NotWritable. */
    const uint32_t ro_keys[] = {
        fourcc('#', 'K', 'E', 'Y'), fourcc('T', 'C', '0', 'P'), fourcc('T', 'H', '0', 'A'),
        fourcc('F', 'N', 'u', 'm'), fourcc('F', '0', 'A', 'c'), fourcc('F', '0', 'M', 'n'),
        fourcc('F', '0', 'M', 'x'), fourcc('F', '0', 'I', 'D'),
    };
    for (uint32_t code : ro_keys) {
        w = decode_write(make_write(code, 0u, 0u), true, ft);
        CHECK(w.result == kSmcResultNotWritable && w.action == WriteAction::None);
    }

    /* Wrong sizes return KeySizeMismatch. */
    w = decode_write(make_write(fourcc('F', '0', 'M', 'd'), kTypeUi8, 2u), false, ft);
    CHECK(w.result == kSmcResultKeySizeMismatch && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', 'S', '!', ' '), kTypeUi16, 1u), false, ft);
    CHECK(w.result == kSmcResultKeySizeMismatch && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', '0', 'T', 'g'), kTypeFlt, 3u), false, ft);
    CHECK(w.result == kSmcResultKeySizeMismatch && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', '0', 'T', 'g'), kTypeFlt, 2u), false, ft);
    CHECK(w.result == kSmcResultKeySizeMismatch && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', 't', 's', 't'), kTypeUi8, 4u), false, ft);
    CHECK(w.result == kSmcResultKeySizeMismatch && w.action == WriteAction::None);

    /* Wrong types return BadParameter. */
    w = decode_write(make_write(fourcc('F', '0', 'M', 'd'), kTypeUi16, 1u), false, ft);
    CHECK(w.result == kSmcResultBadParameter && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', 'S', '!', ' '), kTypeUi8, 2u), false, ft);
    CHECK(w.result == kSmcResultBadParameter && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', '0', 'T', 'g'), kTypeUi32, 4u), false, ft);
    CHECK(w.result == kSmcResultBadParameter && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', '0', 'T', 'g'), kTypeFpe2, 4u), false, ft);
    CHECK(w.result == kSmcResultBadParameter && w.action == WriteAction::None);
    w = decode_write(make_write(fourcc('F', 't', 's', 't'), kTypeFlt, 1u), false, ft);
    CHECK(w.result == kSmcResultBadParameter && w.action == WriteAction::None);

    /* Out-of-range payload values return BadParameter. */
    in = make_write(fourcc('F', '0', 'M', 'd'), kTypeUi8, 1u);
    in.bytes[0] = 2u;
    CHECK(decode_write(in, false, ft).result == kSmcResultBadParameter);
    in = make_write(fourcc('F', '0', 'm', 'd'), kTypeUi8, 1u);
    in.bytes[0] = 0xFFu;
    CHECK(decode_write(in, false, ft).result == kSmcResultBadParameter);
    in = make_write(fourcc('F', 't', 's', 't'), kTypeUi8, 1u);
    in.bytes[0] = 2u;
    CHECK(decode_write(in, false, ft).result == kSmcResultBadParameter);

    in = make_write(fourcc('F', '0', 'T', 'g'), kTypeFlt, 4u);
    in.bytes[0] = 0x00u;
    in.bytes[1] = 0x00u;
    in.bytes[2] = 0xC0u;
    in.bytes[3] = 0x7Fu; /* NaN */
    CHECK(decode_write(in, false, ft).result == kSmcResultBadParameter);
    in.bytes[2] = 0x80u;
    in.bytes[3] = 0xBFu; /* -1.0f */
    CHECK(decode_write(in, false, ft).result == kSmcResultBadParameter);
    return 0;
}

static int case_smc_write_fan_semantics() {
    Telemetry ft{};
    ft.active = true;
    ft.automatic = true;
    ft.measured = true;
    ft.controllable = true;

    /* F0Md and F0md ui8 (explicit metadata and zero-wildcard metadata). */
    const uint32_t mode_keys[] = {fourcc('F', '0', 'M', 'd'), fourcc('F', '0', 'm', 'd')};
    for (uint32_t code : mode_keys) {
        SmcKeyData in = make_write(code, kTypeUi8, 1u);
        in.bytes[0] = 1u;
        WriteOutcome w = decode_write(in, false, ft);
        CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 1u);

        in = make_write(code, 0u, 0u);
        in.bytes[0] = 0u;
        w = decode_write(in, false, ft);
        CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 0u);
    }

    /* FS!  big-endian ui16 bit 0 controls manual mode. */
    SmcKeyData in = make_write(fourcc('F', 'S', '!', ' '), kTypeUi16, 2u);
    put_be16(in.bytes, 0x0001u);
    WriteOutcome w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 1u);

    put_be16(in.bytes, 0x0000u);
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 0u);

    put_be16(in.bytes, 0x0002u); /* bit 0 clear, other bit set */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 0u);

    put_be16(in.bytes, 0xFFFFu); /* bit 0 set */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetManual && w.value == 1u);

    /* F0Tg flt (little-endian IEEE-754 binary32). */
    in = make_write(fourcc('F', '0', 'T', 'g'), kTypeFlt, 4u);
    put_le32(in.bytes, u64_ratio_to_f32_bits(3200ULL, 1ULL));
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 3200u);

    put_le32(in.bytes, 0u); /* 0.0f */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 0u);

    /* F0Tg legacy fpe2 (2-byte big-endian 14.2 fixed point, rounded to nearest RPM). */
    in = make_write(fourcc('F', '0', 'T', 'g'), kTypeFpe2, 2u);
    put_be16(in.bytes, 10000u); /* 2500.00 RPM */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 2500u);

    put_be16(in.bytes, 2u); /* 0.50 RPM -> 1 */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 1u);

    put_be16(in.bytes, 1u); /* 0.25 RPM -> 0 */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 0u);

    /* Untyped 2-byte F0Tg write (data_type == 0, data_size == 2) also decodes as legacy fpe2. */
    in = make_write(fourcc('F', '0', 'T', 'g'), 0u, 2u);
    put_be16(in.bytes, 12000u); /* 3000.00 RPM */
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTargetRpm && w.value == 3000u);

    /* Ftst ui8 test mode flag. */
    in = make_write(fourcc('F', 't', 's', 't'), kTypeUi8, 1u);
    in.bytes[0] = 1u;
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTestMode && w.value == 1u);
    in.bytes[0] = 0u;
    w = decode_write(in, false, ft);
    CHECK(w.result == kSmcResultSuccess && w.action == WriteAction::SetTestMode && w.value == 0u);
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
    {"smc_fan_encoding_and_decode", case_smc_fan_encoding_and_decode},
    {"smc_write_permissions_and_validation", case_smc_write_permissions_and_validation},
    {"smc_write_fan_semantics", case_smc_write_fan_semantics},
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
