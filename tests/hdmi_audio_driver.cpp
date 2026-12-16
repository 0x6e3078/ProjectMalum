/* Host test driver for Phase 9 HDMI audio pure logic:
 *   - EDID CTA-861 LPCM rate parsing (edid_lpcm_rates, supported_rate)
 *   - VC6 PLL/RM TMDS clock & ACR CTS computation (tmds_clock, audio_cts)
 *   - Integer IEEE-754 float32 -> int16 PCM scaling (pcm16)
 *   - IEC 60958 consumer PCM subframe packing & even parity (subframe)
 *   - HDMI Audio InfoFrame & BCM2712 DMA40 control block builder (stereo_info_frame, dma_block)
 *   - Firmware FDT HDMI audio DMA40 route discovery (discover_hdmi_audio_route)
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "firmware_fdt.hpp"
#include "hdmi_audio_format.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

uint32_t f32_bits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

void fix_edid_checksum(uint8_t *block) {
    uint8_t sum = 0;
    for (size_t i = 0; i < 127; ++i)
        sum = static_cast<uint8_t>(sum + block[i]);
    block[127] = static_cast<uint8_t>(0u - sum);
}

std::vector<uint8_t> make_edid_with_cta(uint8_t cta_flags, const std::vector<uint8_t> &dbc) {
    std::vector<uint8_t> edid(256, 0u);
    static constexpr uint8_t kHeader[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    std::memcpy(edid.data(), kHeader, sizeof(kHeader));
    edid[126] = 1; // 1 extension block
    fix_edid_checksum(edid.data());

    uint8_t *cta = edid.data() + 128;
    cta[0] = 0x02; // CTA-861 extension tag
    cta[1] = 0x03; // Revision 3
    cta[2] = static_cast<uint8_t>(4 + dbc.size());
    cta[3] = cta_flags;
    if (!dbc.empty()) std::memcpy(cta + 4, dbc.data(), dbc.size());
    fix_edid_checksum(cta);
    return edid;
}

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
        push_be32(structs, 1u);
        const size_t n = std::strlen(name);
        structs.insert(structs.end(), name, name + n + 1);
        pad4(structs);
    }

    void end_node() { push_be32(structs, 2u); }

    void prop_bytes(const char *name, const uint8_t *data, size_t len) {
        push_be32(structs, 3u);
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
        push_be32(structs, 9u); // FDT_END
        const uint32_t off_struct = 40u;
        const uint32_t size_struct = static_cast<uint32_t>(structs.size());
        const uint32_t off_strings = off_struct + size_struct;
        const uint32_t size_strings = static_cast<uint32_t>(strings.size());
        const uint32_t total = off_strings + size_strings;

        std::vector<uint8_t> fdt;
        fdt.reserve(total);
        push_be32(fdt, 0xd00dfeedu);
        push_be32(fdt, total);
        push_be32(fdt, off_struct);
        push_be32(fdt, off_strings);
        push_be32(fdt, 40u); // mem_rsvmap
        push_be32(fdt, 17u); // version
        push_be32(fdt, 16u); // last_comp_version
        push_be32(fdt, 0u);  // boot_cpuid
        push_be32(fdt, size_strings);
        push_be32(fdt, size_struct);
        fdt.insert(fdt.end(), structs.begin(), structs.end());
        fdt.insert(fdt.end(), strings.begin(), strings.end());
        return fdt;
    }
};

void test_edid_lpcm() {
    using namespace ravyn::hdmi_audio;

    // Basic audio flag (0x40) sets 32/44.1/48 kHz (bits 0..2 = 0x07).
    {
        auto edid = make_edid_with_cta(0x40, {});
        CHECK(edid_lpcm_rates(edid.data(), edid.size()) == 0x07u);
    }

    // Audio Data Block (tag=1, len=3): LPCM (fmt=1), 2ch (ch_minus_1=1), 48+96 kHz (0x14), 16-bit (bit 0).
    {
        std::vector<uint8_t> dbc = {static_cast<uint8_t>((1u << 5) | 3u), 0x09u, 0x14u, 0x01u};
        auto edid = make_edid_with_cta(0x00, dbc);
        CHECK(edid_lpcm_rates(edid.data(), edid.size()) == 0x14u);
    }

    // Non-16-bit LPCM (byte2 bit 0 == 0) and non-LPCM (AC-3, fmt=2) are ignored.
    {
        std::vector<uint8_t> dbc = {
            static_cast<uint8_t>((1u << 5) | 6u),
            0x09u, 0x7fu, 0x06u, // LPCM 20/24-bit only (no 16-bit)
            0x11u, 0x7fu, 0x01u, // AC-3 (fmt=2)
        };
        auto edid = make_edid_with_cta(0x00, dbc);
        CHECK(edid_lpcm_rates(edid.data(), edid.size()) == 0u);
    }

    // Invalid inputs: null, short, bad header, bad block 0 checksum, bad CTA checksum.
    {
        auto edid = make_edid_with_cta(0x40, {});
        CHECK(edid_lpcm_rates(nullptr, 256) == 0u);
        CHECK(edid_lpcm_rates(edid.data(), 128) == 0u);

        auto bad_hdr = edid;
        bad_hdr[0] = 0x55;
        fix_edid_checksum(bad_hdr.data());
        CHECK(edid_lpcm_rates(bad_hdr.data(), bad_hdr.size()) == 0u);

        auto bad_sum0 = edid;
        bad_sum0[127] ^= 1u;
        CHECK(edid_lpcm_rates(bad_sum0.data(), bad_sum0.size()) == 0u);

        auto bad_sum1 = edid;
        bad_sum1[255] ^= 1u;
        CHECK(edid_lpcm_rates(bad_sum1.data(), bad_sum1.size()) == 0u);
    }

    // supported_rate prefers 48 kHz when hz == 0 and honors explicit rate requests.
    {
        const PcmRate *r0 = supported_rate(0x7fu, 0);
        CHECK(r0 != nullptr && r0->hz == 48000u && r0->iec_code == 2u);
        const PcmRate *r44 = supported_rate(0x03u, 0);
        CHECK(r44 != nullptr && r44->hz == 44100u);
        const PcmRate *r96 = supported_rate(0x14u, 96000u);
        CHECK(r96 != nullptr && r96->hz == 96000u && r96->n == 12288u);
        CHECK(supported_rate(0x04u, 96000u) == nullptr);
        CHECK(supported_rate(0x00u, 0u) == nullptr);
    }
}

void test_tmds_and_cts() {
    using namespace ravyn::hdmi_audio;

    // 1080p60: TMDS = 148.5 MHz, divider = 6 => VCO = 8.91 GHz.
    // offset = VCO / (2 * 54 MHz) = 8910 / 108 = 82.5 -> 82.5 * 2^22 = 0x14a00000.
    const uint32_t rm_1080p = 0x80000000u | (165u << 21); // 82.5 in 9.22 fixed point
    const uint32_t vco_1080p = 0x400u | 6u;
    const uint32_t ref_ok = 0x2036u;
    const uint32_t post_ok = 9u;
    const uint32_t tmds = tmds_clock(rm_1080p, vco_1080p, ref_ok, post_ok);
    CHECK(tmds == 148500000u);

    const PcmRate *r48 = supported_rate(0x04u, 48000u);
    CHECK(r48 != nullptr);
    // HDMI 1.4 spec Table 7-1: 148.5 MHz @ 48 kHz -> N=6144, CTS=148500.
    CHECK(audio_cts(tmds, *r48) == 148500u);

    const PcmRate *r44 = supported_rate(0x02u, 44100u);
    CHECK(r44 != nullptr);
    // HDMI 1.4 spec Table 7-1: 148.5 MHz @ 44.1 kHz -> N=6272, CTS=165000.
    CHECK(audio_cts(tmds, *r44) == 165000u);

    // Invalid PHY/RM states must return 0.
    CHECK(tmds_clock(rm_1080p & ~0x80000000u, vco_1080p, ref_ok, post_ok) == 0u);
    CHECK(tmds_clock(rm_1080p, vco_1080p & ~0x400u, ref_ok, post_ok) == 0u);
    CHECK(tmds_clock(rm_1080p, 0x400u, ref_ok, post_ok) == 0u);
    CHECK(tmds_clock(rm_1080p, vco_1080p, 0x1036u, post_ok) == 0u);
    CHECK(tmds_clock(rm_1080p, vco_1080p, ref_ok, 8u) == 0u);
}

void test_pcm16_conversion() {
    using namespace ravyn::hdmi_audio;

    CHECK(pcm16(f32_bits(0.0f)) == 0);
    CHECK(pcm16(f32_bits(-0.0f)) == 0);
    CHECK(pcm16(f32_bits(0.5f)) == 16384);
    CHECK(pcm16(f32_bits(-0.5f)) == -16384);
    CHECK(pcm16(f32_bits(0.25f)) == 8192);
    CHECK(pcm16(f32_bits(-0.25f)) == -8192);
    CHECK(pcm16(f32_bits(1.0f)) == 32767);
    CHECK(pcm16(f32_bits(-1.0f)) == -32768);
    CHECK(pcm16(f32_bits(2.5f)) == 32767);
    CHECK(pcm16(f32_bits(-2.5f)) == -32768);
    CHECK(pcm16(f32_bits(1e-8f)) == 0);
    CHECK(pcm16(0x7fc00000u) == 0);  // Quiet NaN
    CHECK(pcm16(0x7f800000u) == 32767);  // +Inf
    CHECK(pcm16(0xff800000u) == -32768); // -Inf
}

void test_subframe_and_infoframe() {
    using namespace ravyn::hdmi_audio;

    // Preambles: frame 0 left = 8 (B), frame 1 left = 2 (M), any right = 4 (W).
    const uint32_t sf0_l = subframe(0x1234, 0, 0, 2);
    const uint32_t sf1_l = subframe(0x1234, 1, 0, 2);
    const uint32_t sf0_r = subframe(-0x1234, 0, 1, 2);
    CHECK((sf0_l & 0xfu) == 8u);
    CHECK((sf1_l & 0xfu) == 2u);
    CHECK((sf0_r & 0xfu) == 4u);

    // 16-bit sample sits in bits 12..27.
    CHECK(((sf0_l >> 12) & 0xffffu) == 0x1234u);
    CHECK(((sf0_r >> 12) & 0xffffu) == static_cast<uint16_t>(-0x1234));

    // Even parity over bits 4..31 for every frame in a 192-frame IEC 60958 block.
    for (uint32_t f = 0; f < kBlockFrames; ++f) {
        for (unsigned ch = 0; ch < 2; ++ch) {
            const uint32_t w = subframe(static_cast<int16_t>(f * 137 - 12000), f, ch, 2);
            const uint32_t payload = w >> 4;
            CHECK((__builtin_popcount(payload) & 1) == 0);
        }
    }

    // Channel status bits: byte 0 = 0x04 (bit 2 set), byte 3 = iec_rate (2 -> bit 25 set), byte 4 = 0x02 (bit 33 set).
    CHECK(((subframe(0, 2, 0, 2) >> 30) & 1u) == 1u);
    CHECK(((subframe(0, 0, 0, 2) >> 30) & 1u) == 0u);
    CHECK(((subframe(0, 25, 0, 2) >> 30) & 1u) == 1u);
    CHECK(((subframe(0, 33, 0, 2) >> 30) & 1u) == 1u);
    CHECK(((subframe(0, 40, 0, 2) >> 30) & 1u) == 0u);

    // Stereo Audio InfoFrame words.
    const AudioInfoFrame info = stereo_info_frame();
    CHECK(info.words[0] == 0x000a0184u);
    CHECK(info.words[1] == 0x00000170u);
    for (size_t i = 2; i < 9; ++i)
        CHECK(info.words[i] == 0u);
}

void test_dma_block() {
    using namespace ravyn::hdmi_audio;

    const uint64_t samples = 0x100000000ULL; // 4 GiB, 16-byte aligned
    const uint64_t cb_pa = samples + kDmaBytes;
    const uint64_t fifo = 0x107c72001cULL;
    const uint32_t dreq = 10u;

    DmaControlBlock cb{};
    CHECK(dma_block(samples, cb_pa, fifo, dreq, cb));
    CHECK(cb.transfer_info == ((1u << 2) | (dreq << 9) | (1u << 15)));
    CHECK(cb.source == 0u);
    CHECK(cb.source_info == (1u | (1u << 12) | (2u << 13)));
    CHECK(cb.dest == static_cast<uint32_t>(fifo));
    CHECK(cb.dest_info == static_cast<uint32_t>(fifo >> 32));
    CHECK(cb.length == kDmaBytes);
    CHECK(cb.next == static_cast<uint32_t>(cb_pa >> 5));
    CHECK(cb.reserved == 0u);

    // Reject invalid parameters.
    CHECK(!dma_block(0, cb_pa, fifo, dreq, cb));
    CHECK(!dma_block(samples, 0, fifo, dreq, cb));
    CHECK(!dma_block(samples, cb_pa, 0, dreq, cb));
    CHECK(!dma_block(samples + 8, cb_pa, fifo, dreq, cb));     // misaligned samples
    CHECK(!dma_block(samples, cb_pa + 16, fifo, dreq, cb));    // misaligned CB
    CHECK(!dma_block(samples, cb_pa, fifo + 2, dreq, cb));     // misaligned FIFO
    CHECK(!dma_block(samples, cb_pa, fifo, 0, cb));            // dreq == 0
    CHECK(!dma_block(samples, cb_pa, fifo, 32, cb));           // dreq > 31
    CHECK(!dma_block(samples, samples + 64, fifo, dreq, cb));  // overlapping CB & ring
    CHECK(!dma_block(0x100000000ULL - 0x1000u, 0x100020000ULL, fifo, dreq, cb)); // crosses 4 GiB
}

void test_fdt_hdmi_audio_route() {
    using namespace ravyn::hdmi_audio;
    using ravyn::firmware::Tree;

    // Valid Pi 5 FDT with DMA40 (phandle 0x2a, channel 10 enabled) and HDMI0/HDMI1.
    FdtBuilder b;
    b.begin_node("");
    b.begin_node("axi");
    b.begin_node("dma@10600");
    b.prop_str("compatible", "brcm,bcm2712-dma");
    b.prop_u32("phandle", 0x2au);
    b.prop_u32("#dma-cells", 1u);
    b.prop_u32("brcm,dma-channel-mask", 0x0fc0u); // bit 10 set
    b.end_node();
    b.end_node();
    b.begin_node("soc@107c000000");
    b.begin_node("hdmi@7c701400");
    b.prop_str("compatible", "brcm,bcm2712-hdmi0");
    b.prop_u32s("dmas", {0x2au, 10u});
    b.end_node();
    b.begin_node("hdmi@7c706400");
    b.prop_str("compatible", "brcm,bcm2712-hdmi1");
    b.prop_u32s("dmas", {0x2au, 11u | (0x04u << 16)});
    b.end_node();
    b.end_node();
    b.end_node();

    const auto fdt = b.finish();
    const Tree tree(fdt.data(), static_cast<uint32_t>(fdt.size()));

    const auto r0 = discover_hdmi_audio_route(tree, 0u);
    CHECK(r0.valid);
    CHECK(std::strcmp(r0.compatible, "brcm,bcm2712-hdmi0") == 0);
    CHECK(r0.dma_request == 10u);

    const auto r1 = discover_hdmi_audio_route(tree, 1u);
    CHECK(r1.valid);
    CHECK(std::strcmp(r1.compatible, "brcm,bcm2712-hdmi1") == 0);
    CHECK(r1.dma_request == (11u | (0x04u << 16)));

    CHECK(!discover_hdmi_audio_route(tree, 2u).valid);

    // Channel 10 masked out -> invalid.
    FdtBuilder bad_mask;
    bad_mask.begin_node("");
    bad_mask.begin_node("axi");
    bad_mask.begin_node("dma@10600");
    bad_mask.prop_str("compatible", "brcm,bcm2712-dma");
    bad_mask.prop_u32("phandle", 0x2au);
    bad_mask.prop_u32("#dma-cells", 1u);
    bad_mask.prop_u32("brcm,dma-channel-mask", 0x03ffu); // bit 10 clear
    bad_mask.end_node();
    bad_mask.end_node();
    bad_mask.begin_node("soc@107c000000");
    bad_mask.begin_node("hdmi@7c701400");
    bad_mask.prop_str("compatible", "brcm,bcm2712-hdmi0");
    bad_mask.prop_u32s("dmas", {0x2au, 10u});
    bad_mask.end_node();
    bad_mask.end_node();
    bad_mask.end_node();
    const auto fdt_mask = bad_mask.finish();
    CHECK(!discover_hdmi_audio_route(Tree(fdt_mask.data(), static_cast<uint32_t>(fdt_mask.size())), 0u).valid);

    // Phandle mismatch -> invalid.
    FdtBuilder bad_ph;
    bad_ph.begin_node("");
    bad_ph.begin_node("axi");
    bad_ph.begin_node("dma@10600");
    bad_ph.prop_str("compatible", "brcm,bcm2712-dma");
    bad_ph.prop_u32("phandle", 0x2au);
    bad_ph.prop_u32("#dma-cells", 1u);
    bad_ph.prop_u32("brcm,dma-channel-mask", 0x0fc0u);
    bad_ph.end_node();
    bad_ph.end_node();
    bad_ph.begin_node("soc@107c000000");
    bad_ph.begin_node("hdmi@7c701400");
    bad_ph.prop_str("compatible", "brcm,bcm2712-hdmi0");
    bad_ph.prop_u32s("dmas", {0x99u, 10u});
    bad_ph.end_node();
    bad_ph.end_node();
    bad_ph.end_node();
    const auto fdt_ph = bad_ph.finish();
    CHECK(!discover_hdmi_audio_route(Tree(fdt_ph.data(), static_cast<uint32_t>(fdt_ph.size())), 0u).valid);
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const std::string name = argv[1];
    if (name == "edid_lpcm") test_edid_lpcm();
    else if (name == "tmds_and_cts") test_tmds_and_cts();
    else if (name == "pcm16") test_pcm16_conversion();
    else if (name == "subframe") test_subframe_and_infoframe();
    else if (name == "dma_block") test_dma_block();
    else if (name == "fdt_route") test_fdt_hdmi_audio_route();
    else return 2;
    return g_failures == 0 ? 0 : 1;
}
