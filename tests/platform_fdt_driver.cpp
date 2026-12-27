/* Host test driver for Phase 1 platform foundations:
 *   - BCM2712 C0/D0 stepping guards (board_info.hpp, led_bcm2712.hpp)
 *   - CM5 / Pi 500+ product & SoC detection, MR5 / bootloader parsing (sysinfo_pi5.hpp)
 *   - Bounded firmware FDT reader (firmware_fdt.hpp)
 *   - FDT cooling topology (fdt_cooling.hpp) and console routing (fdt_console.hpp)
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "board_info.hpp"
#include "fdt_console.hpp"
#include "fdt_cooling.hpp"
#include "firmware_fdt.hpp"
#include "led_bcm2712.hpp"
#include "sysinfo_pi5.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

struct FdtBuilder {
    std::vector<uint8_t> structs;
    std::vector<uint8_t> strings;

    static void push_be32(std::vector<uint8_t> &buf, uint32_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        buf.push_back(static_cast<uint8_t>(v & 0xffu));
    }

    static void pad4(std::vector<uint8_t> &buf) {
        while (buf.size() & 3u)
            buf.push_back(0u);
    }

    uint32_t add_string(const char *s) {
        const uint32_t off = static_cast<uint32_t>(strings.size());
        const size_t n = std::strlen(s);
        strings.insert(strings.end(), s, s + n + 1);
        return off;
    }

    void begin_node(const char *name) {
        push_be32(structs, 1u); // FDT_BEGIN_NODE
        const size_t n = std::strlen(name);
        structs.insert(structs.end(), name, name + n + 1);
        pad4(structs);
    }

    void end_node() { push_be32(structs, 2u); }

    void prop_bytes(const char *name, const uint8_t *data, size_t len) {
        push_be32(structs, 3u); // FDT_PROP
        push_be32(structs, static_cast<uint32_t>(len));
        push_be32(structs, add_string(name));
        structs.insert(structs.end(), data, data + len);
        pad4(structs);
    }

    void prop_str(const char *name, const char *val) {
        prop_bytes(name, reinterpret_cast<const uint8_t *>(val), std::strlen(val) + 1);
    }

    void prop_u32(const char *name, uint32_t val) {
        uint8_t b[4] = {
            static_cast<uint8_t>((val >> 24) & 0xffu),
            static_cast<uint8_t>((val >> 16) & 0xffu),
            static_cast<uint8_t>((val >> 8) & 0xffu),
            static_cast<uint8_t>(val & 0xffu),
        };
        prop_bytes(name, b, 4);
    }

    void prop_u32s(const char *name, std::initializer_list<uint32_t> vals) {
        std::vector<uint8_t> b;
        for (uint32_t v : vals)
            push_be32(b, v);
        prop_bytes(name, b.data(), b.size());
    }

    std::vector<uint8_t> finish() {
        std::vector<uint8_t> s = structs;
        push_be32(s, 9u); // FDT_END
        const uint32_t off_struct = 40u;
        const uint32_t sz_struct = static_cast<uint32_t>(s.size());
        const uint32_t off_strings = off_struct + sz_struct;
        const uint32_t sz_strings = static_cast<uint32_t>(strings.size());
        const uint32_t total = off_strings + sz_strings;

        std::vector<uint8_t> out;
        push_be32(out, 0xd00dfeedu); // magic
        push_be32(out, total);       // totalsize
        push_be32(out, off_struct);  // off_dt_struct
        push_be32(out, off_strings); // off_dt_strings
        push_be32(out, 40u);         // off_mem_rsvmap
        push_be32(out, 17u);         // version
        push_be32(out, 16u);         // last_comp_version
        push_be32(out, 0u);          // boot_cpuid_phys
        push_be32(out, sz_strings);  // size_dt_strings
        push_be32(out, sz_struct);   // size_dt_struct
        out.insert(out.end(), s.begin(), s.end());
        out.insert(out.end(), strings.begin(), strings.end());
        return out;
    }
};

void test_d0_stepping() {
    using malum::board::is_bcm2712_d0;
    CHECK(!is_bcm2712_d0(0xd04170u)); // Pi 5 Model B 8GB Rev 1.0 (C0)
    CHECK(is_bcm2712_d0(0xd04171u));  // Pi 5 Model B 8GB Rev 1.1 (D0)
    CHECK(is_bcm2712_d0(0xe04171u));  // Pi 5 Model B 16GB Rev 1.1 (D0)
    CHECK(is_bcm2712_d0(0xe04180u));  // CM5 eMMC Rev 1.0 (D0)
    CHECK(is_bcm2712_d0(0xd04190u));  // Pi 500 Rev 1.0 (D0)
    CHECK(is_bcm2712_d0(0xe04190u));  // Pi 500+ Rev 1.0 (D0)
    CHECK(is_bcm2712_d0(0xe041a0u));  // CM5 Lite Rev 1.0 (D0)
    CHECK(!is_bcm2712_d0(0xc03111u)); // Pi 4 Model B (not BCM2712 D0)
    CHECK(!is_bcm2712_d0(0u));

    // LED mux shift uses D0 stepping
    CHECK(malum::led::mux_shift(0xd04170u) == 4u);
    CHECK(malum::led::mux_shift(0xd04171u) == 0u);
    CHECK(malum::led::mux_shift(0xe04180u) == 0u);
    CHECK(malum::led::mux_shift(0xe04190u) == 0u);
}

void test_product_name() {
    auto check_name = [](uint32_t rev, const char *expected) {
        char name[96]{};
        CHECK(malum::sysinfo::format_product_name(rev, name, sizeof(name)));
        CHECK(std::strcmp(name, expected) == 0);
    };
    check_name(0xd04170u, "Raspberry Pi 5 (Model B, Rev 1.0)");
    check_name(0xe04171u, "Raspberry Pi 5 (Model B, Rev 1.1)");
    check_name(0xe04180u, "Raspberry Pi CM5 (eMMC, Rev 1.0)");
    check_name(0xe041a0u, "Raspberry Pi CM5 (Lite, Rev 1.0)");
    check_name(0xd04190u, "Raspberry Pi 500 (Rev 1.0)");
    check_name(0xe04190u, "Raspberry Pi 500+ (Rev 1.0)");
    check_name(0xd041b2u, "Raspberry Pi (Board 0x1b, Rev 1.2)");

    char tiny[16]{};
    static constexpr uint32_t kColors[][2] = {
        {0xe04171u, 23u}, {0xe04180u, 24u}, {0xd04190u, 25u}, {0xe04190u, 281u}, {0xe041a0u, 26u}}; // MalumTypes.bundle
    for (const auto &[revision, expected] : kColors) {
        uint32_t color[4];
        CHECK(malum::sysinfo::format_housing_color(revision, color));
        CHECK(color[0] == 0u && color[1] == 0u && color[2] == 0u && color[3] == expected);
    }
    uint32_t unknown[4];
    CHECK(!malum::sysinfo::format_housing_color(0x000010u, unknown));
    CHECK(!malum::sysinfo::format_product_name(0xd04170u, tiny, sizeof(tiny)));
    CHECK(!malum::sysinfo::format_product_name(0x000010u, tiny, sizeof(tiny))); // old-style rev

    CHECK(std::strcmp(malum::sysinfo::decode_soc_name(0xd04170u), "Broadcom BCM2712") == 0);
    CHECK(std::strcmp(malum::sysinfo::decode_soc_name(0xc03111u), "Broadcom BCM2711") == 0);
    CHECK(malum::sysinfo::decode_soc_name(0x000010u) == nullptr);
}

void test_sysinfo_parse() {
    uint32_t v = 0;
    CHECK(malum::sysinfo::parse_readmr("SD: MR addr: 5 device: 0 channel: 0 data: 255", &v) && v == 255u);
    CHECK(malum::sysinfo::parse_readmr("data: 0x01", &v) && v == 1u);
    CHECK(malum::sysinfo::parse_readmr("data: 0x06 trailing", &v) && v == 6u);
    CHECK(!malum::sysinfo::parse_readmr("no value here", &v));
    CHECK(!malum::sysinfo::parse_readmr("data: 0x10000", &v)); // > 0xFFFF

    CHECK(std::strcmp(malum::sysinfo::jedec_vendor_name(0x01u), "Samsung") == 0);
    CHECK(std::strcmp(malum::sysinfo::jedec_vendor_name(0x06u), "SK hynix") == 0);
    CHECK(std::strcmp(malum::sysinfo::jedec_vendor_name(0xFFu), "Micron") == 0);
    CHECK(malum::sysinfo::jedec_vendor_name(0x42u) == nullptr);

    char out[128]{};
    malum::sysinfo::one_line("2025/05/08 15:13:17\nCopyright (c) 2025\nversion   abc123\t(release)\r\n", out,
                             sizeof(out));
    CHECK(std::strcmp(out, "2025/05/08 15:13:17 version abc123 (release)") == 0);
}

void test_fdt_reader() {
    using namespace malum::firmware;
    CHECK(range_valid(0x100000u, 0x1000u));
    CHECK(!range_valid(0u, 0x1000u));
    CHECK(!range_valid(0x100004u, 0x1000u)); // unaligned
    CHECK(!range_valid(0x100000u, 39u));     // < header
    CHECK(!range_valid(0x100000u, kFirmwareFdtMax + 1u));

    FdtBuilder b;
    b.begin_node("");
    b.begin_node("chosen");
    b.prop_str("bootargs", "root=PARTUUID=1234");
    b.end_node();
    b.begin_node("soc@107c000000");
    b.prop_str("status", "okay");
    b.prop_u32("phandle", 0x42u);
    b.end_node();
    b.begin_node("disabled_node");
    b.prop_str("status", "disabled");
    b.prop_u32("phandle", 0xffffffffu);
    b.end_node();
    b.end_node();

    const auto blob = b.finish();
    Tree t{blob.data(), static_cast<uint32_t>(blob.size())};
    CHECK(text(t.get("/chosen", "bootargs"), "root=PARTUUID=1234"));
    CHECK(t.enabled("/soc@107c000000"));
    CHECK(t.ph("/soc@107c000000") == 0x42u);
    CHECK(!t.enabled("/disabled_node"));
    CHECK(t.ph("/disabled_node") == 0u);
    CHECK(!t.get("/nonexistent", "foo").bytes);

    // Malformed / adversarial blobs must return empty without crashing
    auto bad_magic = blob;
    bad_magic[0] = 0u;
    CHECK(!find_fdt_property(bad_magic.data(), static_cast<uint32_t>(bad_magic.size()), "/chosen", "bootargs").bytes);
    CHECK(!find_fdt_property(blob.data(), 32u, "/chosen", "bootargs").bytes);
    CHECK(!find_fdt_property(blob.data(), static_cast<uint32_t>(blob.size() - 1u), "/chosen", "bootargs").bytes);
    CHECK(!find_fdt_property(nullptr, 100u, "/chosen", "bootargs").bytes);

    // Excessive nesting (> 32)
    FdtBuilder deep;
    for (int i = 0; i < 35; ++i)
        deep.begin_node(i == 0 ? "" : "n");
    for (int i = 0; i < 35; ++i)
        deep.end_node();
    const auto deep_blob = deep.finish();
    CHECK(!find_fdt_property(deep_blob.data(), static_cast<uint32_t>(deep_blob.size()), "/n", "x").bytes);
}

void test_fdt_cooling() {
    using namespace malum::firmware;
    using namespace malum::firmware::cooling;

    auto build_tree = [](bool disable_fan, bool bad_crit) {
        FdtBuilder b;
        b.begin_node("");
        b.begin_node("cooling_fan");
        b.prop_str("compatible", "pwm-fan");
        b.prop_str("status", disable_fan ? "disabled" : "okay");
        b.prop_u32("phandle", 10u);
        b.prop_u32("#cooling-cells", 2u);
        b.prop_u32s("pwms", {1u, 3u, 41566u, 1u});
        b.prop_u32("rpm-regmap", 1u);
        b.prop_u32("rpm-offset", 0x3cu);
        b.prop_u32s("cooling-levels", {0u, 75u, 125u, 175u, 250u});
        b.end_node();

        b.begin_node("axi");
        b.begin_node("pcie@1000120000");
        b.begin_node("rp1");
        b.begin_node("pwm@9c000");
        b.prop_u32("phandle", 1u);
        b.prop_str("compatible", "raspberrypi,rp1-pwm");
        b.prop_u32s("reg", {0xc0u, 0x4009c000u, 0u, 256u});
        b.prop_u32("#pwm-cells", 3u);
        b.prop_u32("pinctrl-0", 2u);
        b.prop_u32s("clocks", {3u, 18u});
        b.prop_u32("assigned-clock-rates", 50000000u);
        b.end_node();
        b.begin_node("gpio@d0000");
        b.begin_node("rp1_pwm1_gpio45");
        b.prop_u32("phandle", 2u);
        b.prop_str("pins", "gpio45");
        b.prop_str("function", "pwm1");
        b.end_node();
        b.end_node();
        b.begin_node("clocks@18000");
        b.prop_u32("phandle", 3u);
        b.end_node();
        b.end_node();
        b.end_node();
        b.end_node();

        b.begin_node("thermal-zones");
        b.begin_node("cpu-thermal");
        b.prop_u32("polling-delay", 1000u);
        b.begin_node("trips");
        const char *tnames[4] = {"cpu-tepid", "cpu-warm", "cpu-hot", "cpu-vhot"};
        const uint32_t ttemps[4] = {50000u, 60000u, 67500u, 75000u};
        for (uint32_t i = 0; i < 4; ++i) {
            b.begin_node(tnames[i]);
            b.prop_u32("phandle", 20u + i);
            b.prop_str("type", "active");
            b.prop_u32("temperature", ttemps[i]);
            b.prop_u32("hysteresis", 5000u);
            b.end_node();
        }
        b.begin_node("cpu-crit");
        b.prop_str("type", "critical");
        b.prop_u32("temperature", bad_crit ? 200000u : 110000u);
        b.end_node();
        b.end_node();

        b.begin_node("cooling-maps");
        const char *mnames[4] = {"tepid", "warm", "hot", "vhot"};
        for (uint32_t i = 0; i < 4; ++i) {
            b.begin_node(mnames[i]);
            b.prop_u32("trip", 20u + i);
            b.prop_u32s("cooling-device", {10u, i + 1u, i + 1u});
            b.end_node();
        }
        b.end_node();
        b.end_node();
        b.end_node();
        b.end_node();
        return b.finish();
    };

    const auto ok_blob = build_tree(false, false);
    const auto cfg = discover(Tree{ok_blob.data(), static_cast<uint32_t>(ok_blob.size())});
    CHECK(cfg.route == Route::Connector);
    CHECK(cfg.tach);
    CHECK(cfg.valid);
    CHECK(cfg.period_ns == 41566u);
    CHECK(cfg.poll_ms == 1000u);
    CHECK(cfg.critical == 110000u);
    CHECK(cfg.steps[0].enter == 50000u && cfg.steps[0].level == 75u);
    CHECK(cfg.steps[3].enter == 75000u && cfg.steps[3].level == 250u);

    const auto dis_blob = build_tree(true, false);
    const auto dis = discover(Tree{dis_blob.data(), static_cast<uint32_t>(dis_blob.size())});
    CHECK(dis.route == Route::Disabled);
    CHECK(!dis.valid);

    const auto bad_blob = build_tree(false, true);
    const auto bad = discover(Tree{bad_blob.data(), static_cast<uint32_t>(bad_blob.size())});
    CHECK(bad.route == Route::Connector);
    CHECK(!bad.valid);
}

void test_fdt_console() {
    using namespace malum::firmware;
    using namespace malum::firmware::console;

    auto make = [](const char *console_alias, const char *stdout_path, bool enable_debug, bool enable_header) {
        FdtBuilder b;
        b.begin_node("");
        b.begin_node("aliases");
        if (console_alias) b.prop_str("console", console_alias);
        b.prop_str("uart10", debugNode);
        b.prop_str("uart0", headerNode);
        b.end_node();
        if (stdout_path) {
            b.begin_node("chosen");
            b.prop_str("stdout-path", stdout_path);
            b.end_node();
        }
        b.begin_node("soc@107c000000");
        b.begin_node("serial@7d001000");
        b.prop_str("status", enable_debug ? "okay" : "disabled");
        b.prop_u32s("reg", {0x7d001000u, 0x200u});
        b.end_node();
        b.end_node();
        b.begin_node("axi");
        b.begin_node("pcie@1000120000");
        b.begin_node("rp1");
        b.begin_node("serial@30000");
        b.prop_str("status", enable_header ? "okay" : "disabled");
        b.prop_u32s("reg", {0xc0u, 0x40030000u, 0u, 0x100u});
        b.end_node();
        b.end_node();
        b.end_node();
        b.end_node();
        b.end_node();
        return b.finish();
    };

    const auto b_dbg = make(debugNode, nullptr, true, false);
    CHECK(select(Tree{b_dbg.data(), static_cast<uint32_t>(b_dbg.size())}) == Route::debug);

    const auto b_hdr = make(headerNode, nullptr, true, true);
    CHECK(select(Tree{b_hdr.data(), static_cast<uint32_t>(b_hdr.size())}) == Route::header);

    const auto b_std = make(nullptr, "uart0:115200n8", false, true);
    CHECK(select(Tree{b_std.data(), static_cast<uint32_t>(b_std.size())}) == Route::header);

    const auto b_dis = make(headerNode, nullptr, true, false);
    CHECK(select(Tree{b_dis.data(), static_cast<uint32_t>(b_dis.size())}) == Route::silent);
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
        return 2;
    }
    const std::string tc = argv[1];
    if (tc == "d0_stepping")
        test_d0_stepping();
    else if (tc == "product_name")
        test_product_name();
    else if (tc == "sysinfo_parse")
        test_sysinfo_parse();
    else if (tc == "fdt_reader")
        test_fdt_reader();
    else if (tc == "fdt_cooling")
        test_fdt_cooling();
    else if (tc == "fdt_console")
        test_fdt_console();
    else {
        std::fprintf(stderr, "unknown test case: %s\n", tc.c_str());
        return 2;
    }
    return g_failures ? 1 : 0;
}
