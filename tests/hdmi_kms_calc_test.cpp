// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* Host unit test for src/hdmi_kms_calc.hpp: every test vector listed in spec
 * section 16.2. Plain C++20 with main(), using only <cstdio> and <cstdint>. */

#include <cstdint>
#include <cstdio>

#include "hdmi_kms_calc.hpp"

namespace {

/* hdmi_kms_calc.hpp declares namespace ravyn::hdmi_kms::calc. This test sits in
 * an anonymous namespace at global scope, so the bare `calc::` names need an
 * alias to resolve; `Timing` is additionally brought in unqualified. */
namespace calc = ravyn::hdmi_kms::calc;

using ravyn::hdmi_kms::calc::Timing;

int g_checks = 0;
int g_failures = 0;

/* One integer check: prints the vector name plus expected and actual on failure. */
void check(const char *name, uint64_t actual, uint64_t expected) {
    ++g_checks;
    if (actual != expected) {
        ++g_failures;
        std::printf("FAIL %s: expected 0x%08llx (%llu), got 0x%08llx (%llu)\n", name,
                    static_cast<unsigned long long>(expected), static_cast<unsigned long long>(expected),
                    static_cast<unsigned long long>(actual), static_cast<unsigned long long>(actual));
    }
}

void check_bool(const char *name, bool actual, bool expected) {
    ++g_checks;
    if (actual != expected) {
        ++g_failures;
        std::printf("FAIL %s: expected %s, got %s\n", name, expected ? "true" : "false",
                    actual ? "true" : "false");
    }
}

/* ================================================================== */
/* PLL / PHY vectors (spec 16.2, sections 6.2 to 6.5). The Scramble    */
/* column of the spec table is for scdc_supported = true; the         */
/* scramble-without-SCDC quirk (spec 15.5) is checked additionally.   */
/* ================================================================== */

struct PllVector {
    uint32_t pclk_hz;
    uint64_t d_min, d_max, d, vco_hz;
    uint32_t rm_offset, rm_register, vco_div_register;
    uint32_t lane_data, lane_clock;
    uint32_t word_select;
    bool scramble;
};

const PllVector kPllVectors[] = {
    /* pclk | D_min D_max D | VCO | RM off | RM reg | div reg | data | clock | wsel | scr */
    {25000000u, 32, 47, 39, 9750000000ULL, 0x1691C71Cu, 0x9691C71Cu, 0x427u, 0x80828700u, 0x80828700u, 0u,
     false},
    {25175000u, 32, 47, 39, 9818250000ULL, 0x16BA38E3u, 0x96BA38E3u, 0x427u, 0x80828700u, 0x80828700u, 0u,
     false},
    {27000000u, 30, 44, 37, 9990000000ULL, 0x17200000u, 0x97200000u, 0x425u, 0x80828700u, 0x80828700u, 0u,
     false},
    {74250000u, 11, 16, 13, 9652500000ULL, 0x16580000u, 0x96580000u, 0x40Du, 0x80828700u, 0x80828700u, 0u,
     false},
    {108000000u, 8, 11, 9, 9720000000ULL, 0x16800000u, 0x96800000u, 0x409u, 0x80828700u, 0x80828700u, 0u,
     false},
    /* 148.5 MHz takes the MIDPOINT divider 7, not the smallest 6 (spec 16.2 sanity point). */
    {148500000u, 6, 8, 7, 10395000000ULL, 0x18100000u, 0x98100000u, 0x407u, 0x80828700u, 0x80828700u, 0u,
     false},
    {154000000u, 6, 7, 6, 9240000000ULL, 0x15638E38u, 0x95638E38u, 0x406u, 0x80828700u, 0x80828700u, 0u,
     false},
    /* 222 MHz is still the LOW band (lane drive edge). */
    {222000000u, 4, 5, 4, 8880000000ULL, 0x148E38E3u, 0x948E38E3u, 0x404u, 0x80828700u, 0x80828700u, 0u,
     false},
    {241500000u, 4, 4, 4, 9660000000ULL, 0x165C71C7u, 0x965C71C7u, 0x404u, 0xC0870000u, 0xC0870800u, 0u,
     false},
    {297000000u, 3, 4, 3, 8910000000ULL, 0x14A00000u, 0x94A00000u, 0x403u, 0xC0870000u, 0xC0870800u, 0u,
     false},
    /* 297 MHz + 1 is the HIGH band. */
    {297000001u, 3, 4, 3, 8910000030ULL, 0x14A00001u, 0x94A00001u, 0x403u, 0x848F8700u, 0x849F8F00u, 0u,
     false},
    {339999999u, 3, 3, 3, 10199999970ULL, 0x179C71C5u, 0x979C71C5u, 0x403u, 0x848F8700u, 0x849F8F00u, 0u,
     false},
    /* Exactly 340 MHz: word select switches to 3, scrambling stays OFF (quirk 2). */
    {340000000u, 3, 3, 3, 10200000000ULL, 0x179C71C7u, 0x979C71C7u, 0x403u, 0x848F8700u, 0x849F8F00u, 3u,
     false},
    {340000001u, 3, 3, 3, 10200000030ULL, 0x179C71C8u, 0x979C71C8u, 0x403u, 0x848F8700u, 0x849F8F00u, 3u,
     true},
    {497750000u, 2, 2, 2, 9955000000ULL, 0x170B425Eu, 0x970B425Eu, 0x402u, 0x848F8700u, 0x849F8F00u, 3u,
     true},
    {580000000u, 2, 2, 2, 11600000000ULL, 0x1ADA12F6u, 0x9ADA12F6u, 0x402u, 0x848F8700u, 0x849F8F00u, 3u,
     true},
    {594000000u, 2, 2, 2, 11880000000ULL, 0x1B800000u, 0x9B800000u, 0x402u, 0x848F8700u, 0x849F8F00u, 3u,
     true},
    /* 600 MHz lands the VCO exactly on 12 GHz (spec 16.2 sanity point). */
    {600000000u, 2, 2, 2, 12000000000ULL, 0x1BC71C71u, 0x9BC71C71u, 0x402u, 0x848F8700u, 0x849F8F00u, 3u,
     true},
};

void test_pll() {
    for (const PllVector &v : kPllVectors) {
        char label[96];
        const calc::VcoPlan plan = calc::vco_plan(v.pclk_hz);

        std::snprintf(label, sizeof label, "pll(%u Hz) D_min", v.pclk_hz);
        check(label, plan.d_min, v.d_min);
        std::snprintf(label, sizeof label, "pll(%u Hz) D_max", v.pclk_hz);
        check(label, plan.d_max, v.d_max);
        std::snprintf(label, sizeof label, "pll(%u Hz) D", v.pclk_hz);
        check(label, plan.d, v.d);
        std::snprintf(label, sizeof label, "pll(%u Hz) VCO", v.pclk_hz);
        check(label, plan.vco_hz, v.vco_hz);

        const uint32_t offset = calc::rm_offset(plan.vco_hz);
        std::snprintf(label, sizeof label, "pll(%u Hz) RM offset", v.pclk_hz);
        check(label, offset, v.rm_offset);
        std::snprintf(label, sizeof label, "pll(%u Hz) RM register", v.pclk_hz);
        check(label, calc::rm_offset_register(offset), v.rm_register);

        std::snprintf(label, sizeof label, "pll(%u Hz) VCO-div register", v.pclk_hz);
        check(label, calc::kPhyVcoDividerEnable | (plan.d & 0x3FFu), v.vco_div_register);

        const calc::LaneDrive drive = calc::lane_drive(v.pclk_hz);
        std::snprintf(label, sizeof label, "pll(%u Hz) lane drive data", v.pclk_hz);
        check(label, drive.data, v.lane_data);
        std::snprintf(label, sizeof label, "pll(%u Hz) lane drive clock", v.pclk_hz);
        check(label, drive.clock, v.lane_clock);

        std::snprintf(label, sizeof label, "pll(%u Hz) TMDS word select", v.pclk_hz);
        check(label, calc::tmds_word_select(v.pclk_hz), v.word_select);

        std::snprintf(label, sizeof label, "pll(%u Hz) scrambling (scdc_supported)", v.pclk_hz);
        check_bool(label, calc::scrambling_needed(v.pclk_hz, true), v.scramble);
        std::snprintf(label, sizeof label, "pll(%u Hz) scrambling (no scdc)", v.pclk_hz);
        check_bool(label, calc::scrambling_needed(v.pclk_hz, false), false);
    }
}

/* ================================================================== */
/* Firmware clock vectors (spec 16.2, section 6.6).                    */
/* ================================================================== */

struct FwVector {
    uint32_t p0, p1;
    uint32_t hsm, bvb;
};

const FwVector kFwVectors[] = {
    /* P[0]      P[1]      HSM         BVB */
    {148500000u, 0u, 149985000u, 75000000u},          {148500001u, 0u, 149985001u, 150000000u},
    {25175000u, 0u, 120000000u, 75000000u},           /* 120 MHz floor */
    {100000000u, 0u, 120000000u, 75000000u},          /* 120 MHz floor */
    {241500000u, 148500000u, 243915000u, 150000000u}, /* M = max(P0,P1) */
    {297000000u, 0u, 299970000u, 150000000u},         {297000001u, 0u, 299970001u, 300000000u},
    {594000000u, 0u, 599940000u, 300000000u},
};

void test_firmware_clocks() {
    for (const FwVector &v : kFwVectors) {
        char label[96];
        /* No firmware maximum is known for these rows. */
        const calc::FwClockChoice c = calc::firmware_clocks(v.p0, v.p1, false, 0u);
        std::snprintf(label, sizeof label, "fw(P=%u,%u) HSM", v.p0, v.p1);
        check(label, c.hsm_hz, v.hsm);
        std::snprintf(label, sizeof label, "fw(P=%u,%u) BVB", v.p0, v.p1);
        check(label, c.bvb_hz, v.bvb);
    }
    /* Extra case: M = 594 MHz with a firmware maximum of 500 MHz for clock 13. */
    const calc::FwClockChoice capped = calc::firmware_clocks(594000000u, 0u, true, 500000000u);
    check("fw max13 cap: HSM = 500 MHz", capped.hsm_hz, 500000000u);
    check_bool("hvs_max_clock(499999999) false", calc::hvs_max_clock(499999999u), false);
    check_bool("hvs_max_clock(500000000) true", calc::hvs_max_clock(500000000u), true);
}

/* ================================================================== */
/* HDMI core + PixelValve timing words and video-control bits         */
/* (spec 16.2, sections 6.7, 6.8, 6.12).                              */
/* ================================================================== */

struct TimingVector {
    const char *name;
    Timing t;
    uint32_t horza, horzb, verta, vertb0, vertb1;
    uint32_t pv_horza, pv_horzb, pv_vertra, pv_vertb;
    uint32_t vid_set;
};

const TimingVector kTimingVectors[] = {
    {"1920x1080 +H+V",
     {1920, 1080, 280, 88, 44, 45, 4, 5, 148500000u, 0, 0x0C, 0},
     0x0058C780u,
     0x0094002Cu,
     0x05040438u,
     0x00000024u,
     0x044C0024u,
     0x0094002Cu,
     0x00580780u,
     0x00240005u,
     0x00040438u,
     0xE0810000u},
    {"640x480 -H-V",
     {640, 480, 160, 16, 96, 45, 10, 2, 25175000u, 0, 0x00, 0},
     0x00100280u,
     0x00300060u,
     0x020A01E0u,
     0x00000021u,
     0x01900021u,
     0x00300060u,
     0x00100280u,
     0x00210002u,
     0x000A01E0u,
     0xF8810000u},
    {"2560x1440 +H-V",
     {2560, 1440, 160, 48, 32, 41, 3, 5, 148500000u, 0, 0x04, 0},
     0x00304A00u,
     0x00500020u,
     0x050305A0u,
     0x00000021u,
     0x05500021u,
     0x00500020u,
     0x00300A00u,
     0x00210005u,
     0x000305A0u,
     0xF0810000u},
    {"3840x2160 +H+V",
     {3840, 2160, 560, 176, 88, 90, 8, 10, 594000000u, 0, 0x0C, 0},
     0x00B0CF00u,
     0x01280058u,
     0x0A080870u,
     0x00000048u,
     0x08980048u,
     0x01280058u,
     0x00B00F00u,
     0x0048000Au,
     0x00080870u,
     0xE0810000u},
};

void test_timing_words() {
    for (const TimingVector &v : kTimingVectors) {
        char label[128];
        const bool hpos = calc::h_sync_positive(v.t);
        const bool vpos = calc::v_sync_positive(v.t);

        std::snprintf(label, sizeof label, "%s HORZA", v.name);
        check(label, calc::hdmi_horza(v.t), v.horza);
        std::snprintf(label, sizeof label, "%s HORZB", v.name);
        check(label, calc::hdmi_horzb(v.t), v.horzb);
        std::snprintf(label, sizeof label, "%s VERTA", v.name);
        check(label, calc::hdmi_verta(v.t), v.verta);
        std::snprintf(label, sizeof label, "%s VERTB0", v.name);
        check(label, calc::hdmi_vertb0(v.t), v.vertb0);
        std::snprintf(label, sizeof label, "%s VERTB1", v.name);
        check(label, calc::hdmi_vertb1(v.t), v.vertb1);

        std::snprintf(label, sizeof label, "%s PV HorzA", v.name);
        check(label, calc::pv_horiza(v.t), v.pv_horza);
        std::snprintf(label, sizeof label, "%s PV HorzB", v.name);
        check(label, calc::pv_horzb(v.t), v.pv_horzb);
        std::snprintf(label, sizeof label, "%s PV VertA", v.name);
        check(label, calc::pv_vertra(v.t), v.pv_vertra);
        std::snprintf(label, sizeof label, "%s PV VertB", v.name);
        check(label, calc::pv_vertb(v.t), v.pv_vertb);

        /* The set mask applied to a zero prior value equals the table's bits. */
        std::snprintf(label, sizeof label, "%s VID set bits", v.name);
        check(label, calc::video_control_value(0u, hpos, vpos), v.vid_set);
    }
    /* Worked example (spec 16.2): prior value 0x80840000 (bits 31, 23, 18, as
     * left by disable_port). The 1080p +H+V case writes 0xE0850000 first, then
     * 0xE0810000; the 640x480 -H-V case writes 0xF8850000, then 0xF8810000. */
    const uint32_t prior = 0x80840000u;
    check("VID example 1080p +H+V first write", calc::video_control_value(prior, true, true), 0xE0850000u);
    check("VID example 1080p +H+V second write",
          calc::video_control_value(prior, true, true) & ~calc::kVidBlankPixel, 0xE0810000u);
    check("VID example 640x480 -H-V first write", calc::video_control_value(prior, false, false),
          0xF8850000u);
    check("VID example 640x480 -H-V second write",
          calc::video_control_value(prior, false, false) & ~calc::kVidBlankPixel, 0xF8810000u);
}

/* ================================================================== */
/* HVS primary-plane descriptors (spec 16.2, section 6.9).             */
/* ================================================================== */

struct HvsVector {
    bool d0;
    uint32_t port, width, height, stride;
    uint64_t fb_pa;
    uint32_t words[8];
    uint32_t control0;
};

const HvsVector kHvsVectors[] = {
    {false,
     0u,
     1920u,
     1080u,
     7680u,
     0x3E000000ULL,
     {0x4900C007u, 0x00000000u, 0x4000FFF0u, 0x0437077Fu, 0xC0C0C0C0u, 0x00000400u, 0x3E000000u, 0x00001E00u},
     0x877F0437u},
    {true,
     0u,
     1920u,
     1080u,
     7680u,
     0x3E000000ULL,
     {0x490CC007u, 0x00000000u, 0x0000FFF0u, 0x0437077Fu, 0xC0C0C0C0u, 0x00000400u, 0x3E000000u, 0x00001E00u},
     0x877F0437u},
    {false,
     1u,
     3840u,
     2160u,
     15360u,
     0x120000000ULL,
     {0x4900C007u, 0x00000000u, 0x4000FFF0u, 0x086F0EFFu, 0xC0C0C0C0u, 0x01000801u, 0x20000000u, 0x00003C00u},
     0x8EFF086Fu},
    {true,
     1u,
     2560u,
     1440u,
     10240u,
     0x7F010000ULL,
     {0x490CC007u, 0x00000000u, 0x0000FFF0u, 0x059F09FFu, 0xC0C0C0C0u, 0x01000800u, 0x7F010000u, 0x00002800u},
     0x89FF059Fu},
    {false,
     0u,
     4096u,
     2160u,
     16384u,
     0x200000000ULL,
     {0x4900C007u, 0x00000000u, 0x4000FFF0u, 0x086F0FFFu, 0xC0C0C0C0u, 0x00000402u, 0x00000000u, 0x00004000u},
     0x8FFF086Fu},
};

void test_hvs_descriptors() {
    for (const HvsVector &v : kHvsVectors) {
        char label[128];
        const calc::HvsPlaneDescriptor d =
            calc::hvs_primary_descriptor(v.d0, v.port, v.width, v.height, v.fb_pa, v.stride);
        for (uint32_t i = 0; i < 8u; ++i) {
            std::snprintf(label, sizeof label, "HVS %s port%u word%u", v.d0 ? "D0" : "C0", v.port, i);
            check(label, d.words[i], v.words[i]);
        }
        std::snprintf(label, sizeof label, "HVS %s port%u control0", v.d0 ? "D0" : "C0", v.port);
        check(label, d.control0, v.control0);
    }
}

/* ================================================================== */
/* HVS per-channel register offsets (spec 16.2, section 5.10).         */
/* ================================================================== */

struct HvsOffVector {
    bool d0;
    uint32_t ch;
    uint32_t control0, control1, head, cob, status, active;
};

const HvsOffVector kHvsOffVectors[] = {
    {false, 0u, 0x030u, 0x034u, 0x03Cu, 0x040u, 0x044u, 0x048u},
    {false, 1u, 0x050u, 0x054u, 0x05Cu, 0x060u, 0x064u, 0x068u},
    {false, 2u, 0x070u, 0x074u, 0x07Cu, 0x080u, 0x084u, 0x088u},
    {true, 0u, 0x100u, 0x104u, 0x110u, 0x114u, 0x118u, 0x11Cu},
    {true, 1u, 0x140u, 0x144u, 0x150u, 0x154u, 0x158u, 0x15Cu},
    {true, 2u, 0x180u, 0x184u, 0x190u, 0x194u, 0x198u, 0x19Cu},
};

void test_hvs_channel_offsets() {
    for (const HvsOffVector &v : kHvsOffVectors) {
        char label[96];
        const calc::HvsChannelOffsets o = calc::hvs_channel_offsets(v.d0, v.ch);
        std::snprintf(label, sizeof label, "HVS %s ch%u control0", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.control0, v.control0);
        std::snprintf(label, sizeof label, "HVS %s ch%u control1", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.control1, v.control1);
        std::snprintf(label, sizeof label, "HVS %s ch%u head", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.list_head, v.head);
        std::snprintf(label, sizeof label, "HVS %s ch%u cob", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.cob_window, v.cob);
        std::snprintf(label, sizeof label, "HVS %s ch%u status", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.status, v.status);
        std::snprintf(label, sizeof label, "HVS %s ch%u active", v.d0 ? "D0" : "C0", v.ch);
        check(label, o.active_list, v.active);
    }
}

/* Display-list placement (spec 16.2): the slot is a 12-bit word index into the
 * list memory at HVS offset 0x4000. */
void test_list_placement() {
    check("list slot 0x600 -> 0x5800", calc::hvs_list_word_offset(0x600u), 0x5800u);
    check("list slot 0x660 -> 0x5980", calc::hvs_list_word_offset(0x660u), 0x5980u);
    check("list slot 0x1600 == 0x600", calc::hvs_list_word_offset(0x1600u), 0x5800u);
    check("list slot 0x0 -> 0x4000", calc::hvs_list_word_offset(0x0u), 0x4000u);
}

/* ================================================================== */
/* AVI InfoFrame (spec 16.2, section 6.10).                            */
/* ================================================================== */

struct AviVector {
    uint32_t vic, width, height;
    uint8_t bytes[17];
    uint32_t words[9];
};

const AviVector kAviVectors[] = {
    {16u,
     1920u,
     1080u,
     {0x82, 0x02, 0x0D, 0x2F, 0x00, 0x28, 0x08, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0828002Fu, 0x00000010u, 0, 0, 0, 0, 0, 0}},
    {0u,
     2560u,
     1080u,
     {0x82, 0x02, 0x0D, 0x5F, 0x00, 0x08, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0808005Fu, 0x00000000u, 0, 0, 0, 0, 0, 0}},
    {1u,
     640u,
     480u,
     {0x82, 0x02, 0x0D, 0x4E, 0x00, 0x18, 0x08, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0818004Eu, 0x00000001u, 0, 0, 0, 0, 0, 0}},
    {97u,
     3840u,
     2160u,
     {0x82, 0x02, 0x0D, 0xDE, 0x00, 0x28, 0x08, 0x61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x082800DEu, 0x00000061u, 0, 0, 0, 0, 0, 0}},
    {200u,
     1024u,
     768u,
     {0x82, 0x02, 0x0D, 0x4F, 0x00, 0x18, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0818004Fu, 0x00000000u, 0, 0, 0, 0, 0, 0}},
    {0u,
     2560u,
     1440u,
     {0x82, 0x02, 0x0D, 0x3F, 0x00, 0x28, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0828003Fu, 0x00000000u, 0, 0, 0, 0, 0, 0}},
    {0u,
     1280u,
     1024u,
     {0x82, 0x02, 0x0D, 0x5F, 0x00, 0x08, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
     {0x000D0282u, 0x0808005Fu, 0x00000000u, 0, 0, 0, 0, 0, 0}},
};

void test_avi_infoframe() {
    for (const AviVector &v : kAviVectors) {
        char label[128];
        const calc::AviInfoFrame f = calc::avi_infoframe(v.vic, v.width, v.height);
        /* Invariant: all 17 bytes sum to 0 mod 256. */
        uint32_t sum = 0;
        for (uint32_t i = 0; i < 17u; ++i)
            sum += f.bytes[i];
        std::snprintf(label, sizeof label, "AVI(vic=%u,%ux%u) checksum", v.vic, v.width, v.height);
        check(label, sum & 0xFFu, 0u);
        for (uint32_t i = 0; i < 17u; ++i) {
            std::snprintf(label, sizeof label, "AVI(vic=%u,%ux%u) B[%u]", v.vic, v.width, v.height, i);
            check(label, f.bytes[i], v.bytes[i]);
        }
        for (uint32_t i = 0; i < 9u; ++i) {
            std::snprintf(label, sizeof label, "AVI(vic=%u,%ux%u) word%u", v.vic, v.width, v.height, i);
            check(label, f.slot_words[i], v.words[i]);
        }
    }
    /* Slot placement: the AVI InfoFrame lives in packet-RAM slot 2 = 0x48. */
    check("AVI slot number", calc::kAviSlotNumber, 2u);
    check("AVI slot offset", calc::kAviSlotOffset, 0x48u);
    check("packet slot bytes", calc::kPacketSlotBytes, 0x24u);
}

/* ================================================================== */
/* Fixed constants (spec 16.2).                                       */
/* ================================================================== */

void test_fixed_constants() {
    check("PV control programmed", calc::kPvControlProgrammed, 0x00177002u);
    check("PV control enabled", calc::kPvControlEnabled, 0x00177003u);
    check("PV vertical control initial", calc::kPvVerticalControlInitial, 0x20000002u);
    check("PV pipe init", calc::kPvPipeInit, 0x111u);
    check("PV mux", calc::kPvMuxConfig, 0x20u);
    check("HVS global control", calc::kHvsGlobalControlValue, 0x802000F0u);
    check("COB channel 2", calc::kCobWindowChannel2, 0x0F000000u);
    check("COB channel 1", calc::kCobWindowChannel1, 0x4B000F10u);
    check("COB channel 0", calc::kCobWindowChannel0, 0x87004B10u);
    check("PHY reference clock", calc::kPhyReferenceClock, 0x2036u);
    check("PHY post divider run", calc::kPhyPostDividerRun, 0x09u);
    check("PHY post divider off", calc::kPhyPostDividerOff, 0x10u);
    check("PHY power up", calc::kPhyPowerUpRun, 0x1CFu);
    check("CSC control", calc::kCscControl, 0x7u);
    check("DVP crossbar", calc::kDvpVideoInterfaceXbar, 0x354021u);
}

/* ================================================================== */
/* Timing acceptance (spec 16.2, section 6.1). The base timing is      */
/* 1920x1080 with h_blank 280, h_fp 88, h_sw 44, v_blank 45, v_fp 4,   */
/* v_sw 5, pclk 148.5 MHz, fb_pa 0x3E000000, stride 7680. Each row     */
/* changes one thing.                                                 */
/* ================================================================== */

void test_timing_accepts() {
    Timing base;
    base.width = 1920;
    base.height = 1080;
    base.h_blank = 280;
    base.h_fp = 88;
    base.h_sw = 44;
    base.v_blank = 45;
    base.v_fp = 4;
    base.v_sw = 5;
    base.pclk_hz = 148500000u;
    base.refresh_mhz = 60;
    base.flags = calc::kFlagHPos | calc::kFlagVPos;
    base.vic = 97;
    const uint64_t fb = 0x3E000000ULL;

    check_bool("timing base accept", calc::timing_accepts(base, fb, 7680u), true);

    Timing t = base;
    t.width = 639;
    check_bool("timing width 639 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.width = 4096;
    check_bool("timing width 4096 stride 16384 accept", calc::timing_accepts(t, fb, 16384u), true);
    t = base;
    t.width = 4097;
    check_bool("timing width 4097 reject", calc::timing_accepts(t, fb, 16384u), false);
    t = base;
    t.height = 479;
    check_bool("timing height 479 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.height = 2160;
    check_bool("timing height 2160 accept", calc::timing_accepts(t, fb, 8640u), true);
    t = base;
    t.height = 2161;
    check_bool("timing height 2161 reject", calc::timing_accepts(t, fb, 8644u), false);
    t = base;
    t.pclk_hz = 24999999u;
    check_bool("timing pclk 24999999 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.pclk_hz = 25000000u;
    check_bool("timing pclk 25000000 accept", calc::timing_accepts(t, fb, 7680u), true);
    t = base;
    t.pclk_hz = 600000000u;
    check_bool("timing pclk 600000000 accept", calc::timing_accepts(t, fb, 7680u), true);
    t = base;
    t.pclk_hz = 600000001u;
    check_bool("timing pclk 600000001 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.h_blank = 132u; /* = h_fp + h_sw */
    check_bool("timing h_blank 132 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.h_blank = 133u; /* h_bp = 1 */
    check_bool("timing h_blank 133 accept", calc::timing_accepts(t, fb, 7680u), true);
    t = base;
    t.v_blank = 9u;
    check_bool("timing v_blank 9 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.v_blank = 10u;
    check_bool("timing v_blank 10 accept", calc::timing_accepts(t, fb, 7680u), true);
    t = base;
    t.h_sw = 0u;
    check_bool("timing h_sw 0 reject", calc::timing_accepts(t, fb, 7680u), false);
    t = base;
    t.v_sw = 0u;
    check_bool("timing v_sw 0 reject", calc::timing_accepts(t, fb, 7680u), false);
    check_bool("timing fb_pa 0 reject", calc::timing_accepts(base, 0u, 7680u), false);
    check_bool("timing stride 7679 reject", calc::timing_accepts(base, fb, 7679u), false);
    check_bool("timing stride 7680 accept", calc::timing_accepts(base, fb, 7680u), true);
    t = base;
    t.h_fp = 0u;
    check_bool("timing h_fp 0 accept", calc::timing_accepts(t, fb, 7680u), true);
}

} // namespace

int main() {
    test_pll();
    test_firmware_clocks();
    test_timing_words();
    test_hvs_descriptors();
    test_hvs_channel_offsets();
    test_list_placement();
    test_avi_infoframe();
    test_fixed_constants();
    test_timing_accepts();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}