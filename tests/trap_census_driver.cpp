/*
 * Host unit test driver for trap_census.{hpp,cpp}.
 *
 * Verifies:
 *   1. classify(): assembled samples of every class (encodings from llvm-mc), and that ordinary ARMv8.2
 *      instructions land in OTHER, SYS or NATIVE
 *   2. State::record(): class, outcome, process and site accounting, table overflow, totals under 4 threads
 *   3. report(): interval deltas and their order, quiet intervals, site ageing; Line and next_top helpers
 *   4. start() and the shim ABI: off by default, malum_trapstat values, allocation and thread failures,
 *      and that a record through the published pointer reaches the log and the registry
 *   5. pac_rewrite_policy() and configure_shim(): malum_pacrw and fips_mode decide the corecrypto flag
 *   6. flagm_policy() and configure_shim(): malum_flagm_patch decides the FlagM flags and the kept table
 */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "jit_code.hpp"
#include "trap_census.hpp"
#include "vma2_kpi.hpp"

using namespace malum::trap_census;

namespace {

bool g_has_arg = false;
uint32_t g_arg = 0;
bool g_has_pacrw = false;
uint32_t g_pacrw = 0;
bool g_has_fips = false;
uint32_t g_fips = 0;
bool g_has_flagm = false;
uint32_t g_flagm = 0;
bool g_has_rcpu = false;
uint32_t g_rcpu = 0;
int g_ncpu = 4;
int g_malloc_calls = 0;
int g_malloc_fail_at = 0; /* 1-based call number that returns nullptr; 0 = never */
int g_free_calls = 0;
bool g_thread_ok = true;
int g_thread_calls = 0;
const char *g_proc_name = "testproc";
std::vector<std::string> g_logs;
std::vector<std::string> g_dict_keys;
std::vector<std::string> g_published;

bool g_jit_starts = true; /* jit_code::start() */
void reset_stubs() {
    g_has_arg = false;
    g_arg = 0;
    g_has_pacrw = false;
    g_pacrw = 0;
    g_has_fips = false;
    g_fips = 0;
    g_has_flagm = false;
    g_flagm = 0;
    g_has_rcpu = false;
    g_rcpu = 0;
    g_ncpu = 4;
    g_malloc_calls = 0;
    g_malloc_fail_at = 0;
    g_free_calls = 0;
    g_thread_ok = true;
    g_thread_calls = 0;
    g_logs.clear();
    g_dict_keys.clear();
    g_published.clear();
}

bool has_line(const std::vector<std::string> &lines, const std::string &want) {
    for (const auto &l : lines)
        if (l == want) return true;
    return false;
}

bool has_key(const std::string &want) {
    for (const auto &k : g_dict_keys)
        if (k == want) return true;
    return false;
}

struct Sample {
    uint32_t word;
    Insn cls;
    const char *text;
};

const Sample kSamples[] = {
    {0xd65f0bffu, Insn::kPacRet, "retaa"},
    {0xd65f0fffu, Insn::kPacRet, "retab"},
    {0xd71f0822u, Insn::kPacBr, "braa x1, x2"},
    {0xd71f0c7fu, Insn::kPacBr, "brab x3, sp"},
    {0xd61f089fu, Insn::kPacBr, "braaz x4"},
    {0xd61f0cbfu, Insn::kPacBr, "brabz x5"},
    {0xd73f08c7u, Insn::kPacBr, "blraa x6, x7"},
    {0xd73f0d1fu, Insn::kPacBr, "blrab x8, sp"},
    {0xd63f093fu, Insn::kPacBr, "blraaz x9"},
    {0xd63f0d5fu, Insn::kPacBr, "blrabz x10"},
    {0xd69f0bffu, Insn::kPacEret, "eretaa"},
    {0xd69f0fffu, Insn::kPacEret, "eretab"},
    {0xdac10020u, Insn::kPacSign, "pacia x0, x1"},
    {0xdac107e2u, Insn::kPacSign, "pacib x2, sp"},
    {0xdac10883u, Insn::kPacSign, "pacda x3, x4"},
    {0xdac10cc5u, Insn::kPacSign, "pacdb x5, x6"},
    {0xdac11107u, Insn::kPacSign, "autia x7, x8"},
    {0xdac11549u, Insn::kPacSign, "autib x9, x10"},
    {0xdac1198bu, Insn::kPacSign, "autda x11, x12"},
    {0xdac11dcdu, Insn::kPacSign, "autdb x13, x14"},
    {0xdac123efu, Insn::kPacSign, "paciza x15"},
    {0xdac127f0u, Insn::kPacSign, "pacizb x16"},
    {0xdac12bf1u, Insn::kPacSign, "pacdza x17"},
    {0xdac12ff3u, Insn::kPacSign, "pacdzb x19"},
    {0xdac133f4u, Insn::kPacSign, "autiza x20"},
    {0xdac137f5u, Insn::kPacSign, "autizb x21"},
    {0xdac13bf6u, Insn::kPacSign, "autdza x22"},
    {0xdac13ff7u, Insn::kPacSign, "autdzb x23"},
    {0xdac143f8u, Insn::kPacStrip, "xpaci x24"},
    {0xdac147f9u, Insn::kPacStrip, "xpacd x25"},
    {0x9ac23020u, Insn::kPacGa, "pacga x0, x1, x2"},
    {0x9adf33beu, Insn::kPacGa, "pacga x30, x29, sp"},
    {0xf8200420u, Insn::kLdraa, "ldraa x0, [x1]"},
    {0xf8600462u, Insn::kLdraa, "ldraa x2, [x3, #-4096]"},
    {0xf8bfffe4u, Insn::kLdraa, "ldrab x4, [sp, #4088]!"},
    {0xf8a014c5u, Insn::kLdraa, "ldrab x5, [x6, #8]"},
    {0x1e7e0020u, Insn::kJscvt, "fjcvtzs w0, d1"},
    {0x1e7e03feu, Insn::kJscvt, "fjcvtzs w30, d31"},
    {0x6e82cc20u, Insn::kFcma, "fcmla v0.4s, v1.4s, v2.4s, #90"},
    {0x6ec5dc83u, Insn::kFcma, "fcmla v3.2d, v4.2d, v5.2d, #270"},
    {0x6e48c4e6u, Insn::kFcma, "fcmla v6.8h, v7.8h, v8.8h, #0"},
    {0x6e8be549u, Insn::kFcma, "fcadd v9.4s, v10.4s, v11.4s, #90"},
    {0x6ecef5acu, Insn::kFcma, "fcadd v12.2d, v13.2d, v14.2d, #270"},
    {0x6f825820u, Insn::kFcma, "fcmla v0.4s, v1.4s, v2.s[1], #180"},
    {0x6f653883u, Insn::kFcma, "fcmla v3.8h, v4.8h, v5.h[3], #90"},
    {0xd9400020u, Insn::kRcpc2, "ldapur x0, [x1]"},
    {0x99500062u, Insn::kRcpc2, "ldapur w2, [x3, #-256]"},
    {0x194ff3e4u, Insn::kRcpc2, "ldapurb w4, [sp, #255]"},
    {0x594020c5u, Insn::kRcpc2, "ldapurh w5, [x6, #2]"},
    {0x19801107u, Insn::kRcpc2, "ldapursb x7, [x8, #1]"},
    {0x19c01149u, Insn::kRcpc2, "ldapursb w9, [x10, #1]"},
    {0x5980418bu, Insn::kRcpc2, "ldapursh x11, [x12, #4]"},
    {0x998081cdu, Insn::kRcpc2, "ldapursw x13, [x14, #8]"},
    {0xd901020fu, Insn::kRcpc2, "stlur x15, [x16, #16]"},
    {0x991fc271u, Insn::kRcpc2, "stlur w17, [x19, #-4]"},
    {0x190002b4u, Insn::kRcpc2, "stlurb w20, [x21]"},
    {0x590063f6u, Insn::kRcpc2, "stlurh w22, [sp, #6]"},
    {0xd500401fu, Insn::kFlagM, "cfinv"},
    {0xba018425u, Insn::kFlagM, "rmif x1, #3, #5"},
    {0x3a00084du, Insn::kFlagM, "setf8 w2"},
    {0x3a00486du, Insn::kFlagM, "setf16 w3"},
    {0xd500405fu, Insn::kFlagM2, "axflag"},
    {0xd500403fu, Insn::kFlagM2, "xaflag"},
    {0x0e22ec20u, Insn::kFhm, "fmlal v0.2s, v1.2h, v2.2h"},
    {0x4ea5ec83u, Insn::kFhm, "fmlsl v3.4s, v4.4h, v5.4h"},
    {0x2e28cce6u, Insn::kFhm, "fmlal2 v6.2s, v7.2h, v8.2h"},
    {0x6eabcd49u, Insn::kFhm, "fmlsl2 v9.4s, v10.4h, v11.4h"},
    {0x4fb20820u, Insn::kFhm, "fmlal v0.4s, v1.4h, v2.h[7]"},
    {0x0f854083u, Insn::kFhm, "fmlsl v3.2s, v4.2h, v5.h[0]"},
    {0x6fb880e6u, Insn::kFhm, "fmlal2 v6.4s, v7.4h, v8.h[3]"},
    {0x2f9bc949u, Insn::kFhm, "fmlsl2 v9.2s, v10.2h, v11.h[5]"},
    {0xd503415fu, Insn::kDit, "msr DIT, #1"},
    {0xd503405fu, Insn::kDit, "msr DIT, #0"},
    {0xd51b42a3u, Insn::kDit, "msr DIT, x3"},
    {0xd53b42a4u, Insn::kDit, "mrs x4, DIT"},
    {0xce020c20u, Insn::kSha3, "eor3 v0.16b, v1.16b, v2.16b, v3.16b"},
    {0xce261ca4u, Insn::kSha3, "bcax v4.16b, v5.16b, v6.16b, v7.16b"},
    {0xce6a8d28u, Insn::kSha3, "rax1 v8.2d, v9.2d, v10.2d"},
    {0xce8dfd8bu, Insn::kSha3, "xar v11.2d, v12.2d, v13.2d, #63"},
    {0xce628020u, Insn::kSha512, "sha512h q0, q1, v2.2d"},
    {0xce658483u, Insn::kSha512, "sha512h2 q3, q4, v5.2d"},
    {0xcec080e6u, Insn::kSha512, "sha512su0 v6.2d, v7.2d"},
    {0xce6a8928u, Insn::kSha512, "sha512su1 v8.2d, v9.2d, v10.2d"},
    {0xce420c20u, Insn::kSm3Sm4, "sm3ss1 v0.4s, v1.4s, v2.4s, v3.4s"},
    {0xce4690a4u, Insn::kSm3Sm4, "sm3tt1a v4.4s, v5.4s, v6.s[1]"},
    {0xce49a507u, Insn::kSm3Sm4, "sm3tt1b v7.4s, v8.4s, v9.s[2]"},
    {0xce4cb96au, Insn::kSm3Sm4, "sm3tt2a v10.4s, v11.4s, v12.s[3]"},
    {0xce4f8dcdu, Insn::kSm3Sm4, "sm3tt2b v13.4s, v14.4s, v15.s[0]"},
    {0xce72c230u, Insn::kSm3Sm4, "sm3partw1 v16.4s, v17.4s, v18.4s"},
    {0xce75c693u, Insn::kSm3Sm4, "sm3partw2 v19.4s, v20.4s, v21.4s"},
    {0xcec086f6u, Insn::kSm3Sm4, "sm4e v22.4s, v23.4s"},
    {0xce7acb38u, Insn::kSm3Sm4, "sm4ekey v24.4s, v25.4s, v26.4s"},
    {0x1e284020u, Insn::kFrintTs, "frint32z s0, s1"},
    {0x1e68c062u, Insn::kFrintTs, "frint32x d2, d3"},
    {0x1e2940a4u, Insn::kFrintTs, "frint64z s4, s5"},
    {0x1e69c0e6u, Insn::kFrintTs, "frint64x d6, d7"},
    {0x4e21e928u, Insn::kFrintTs, "frint32z v8.4s, v9.4s"},
    {0x6e61e96au, Insn::kFrintTs, "frint32x v10.2d, v11.2d"},
    {0x0e21f9acu, Insn::kFrintTs, "frint64z v12.2s, v13.2s"},
    {0x6e61f9eeu, Insn::kFrintTs, "frint64x v14.2d, v15.2d"},
    {0xd50330ffu, Insn::kSb, "sb"},
    {0xd51b42c1u, Insn::kSsbs, "msr SSBS, x1"},
    {0xd53b42c2u, Insn::kSsbs, "mrs x2, SSBS"},
    {0xd503419fu, Insn::kMte, "msr TCO, #1"},
    {0xd51b42e3u, Insn::kMte, "msr TCO, x3"},
    {0xd53b42e4u, Insn::kMte, "mrs x4, TCO"},
    {0x9ac21020u, Insn::kMte, "irg x0, x1, x2"},
    {0x9ac51483u, Insn::kMte, "gmi x3, x4, x5"},
    {0x918104e6u, Insn::kMte, "addg x6, x7, #16, #1"},
    {0xd1820928u, Insn::kMte, "subg x8, x9, #32, #2"},
    {0x9acc016au, Insn::kMte, "subp x10, x11, x12"},
    {0xbacf01cdu, Insn::kMte, "subps x13, x14, x15"},
    {0xd9200820u, Insn::kMte, "stg x0, [x1]"},
    {0xd9601c62u, Insn::kMte, "stzg x2, [x3, #16]!"},
    {0xd9a024a4u, Insn::kMte, "st2g x4, [x5], #32"},
    {0xd9fffbe6u, Insn::kMte, "stz2g x6, [sp, #-16]"},
    {0xd9600107u, Insn::kMte, "ldg x7, [x8]"},
    {0x69012969u, Insn::kMte, "stgp x9, x10, [x11, #32]"},
    {0xd53b2400u, Insn::kRng, "mrs x0, RNDR"},
    {0xd53b2421u, Insn::kRng, "mrs x1, RNDRRS"},
    {0xd53be0c2u, Insn::kEcv, "mrs x2, CNTVCTSS_EL0"},
    {0xd53be0a3u, Insn::kEcv, "mrs x3, CNTPCTSS_EL0"},
    {0x6e42fc20u, Insn::kBf16, "bfdot v0.4s, v1.8h, v2.8h"},
    {0x0f65f083u, Insn::kBf16, "bfdot v3.2s, v4.4h, v5.2h[1]"},
    {0x6e48ece6u, Insn::kBf16, "bfmmla v6.4s, v7.8h, v8.8h"},
    {0x2ecbfd49u, Insn::kBf16, "bfmlalb v9.4s, v10.8h, v11.8h"},
    {0x4feef1acu, Insn::kBf16, "bfmlalt v12.4s, v13.8h, v14.h[2]"},
    {0x1e63420fu, Insn::kBf16, "bfcvt h15, s16"},
    {0x0ea16a51u, Insn::kBf16, "bfcvtn v17.4h, v18.4s"},
    {0x4ea16a93u, Insn::kBf16, "bfcvtn2 v19.8h, v20.4s"},
    {0x4e82a420u, Insn::kI8mm, "smmla v0.4s, v1.16b, v2.16b"},
    {0x6e85a483u, Insn::kI8mm, "ummla v3.4s, v4.16b, v5.16b"},
    {0x4e88ace6u, Insn::kI8mm, "usmmla v6.4s, v7.16b, v8.16b"},
    {0x4e8b9d49u, Insn::kI8mm, "usdot v9.4s, v10.16b, v11.16b"},
    {0x0faef1acu, Insn::kI8mm, "usdot v12.2s, v13.8b, v14.4b[1]"},
    {0x4f31fa0fu, Insn::kI8mm, "sudot v15.4s, v16.16b, v17.4b[3]"},
    {0xd5031001u, Insn::kWfxt, "wfet x1"},
    {0xd5031022u, Insn::kWfxt, "wfit x2"},
    {0xf83fd0a4u, Insn::kLs64, "ld64b x4, [x5]"},
    {0xf83f90e6u, Insn::kLs64, "st64b x6, [x7]"},
    {0xf828b16au, Insn::kLs64, "st64bv x8, x10, [x11]"},
    {0xf829a1acu, Insn::kLs64, "st64bv0 x9, x12, [x13]"},
    {0x19010440u, Insn::kMops, "cpyfp [x0]!, [x1]!, x2!"},
    {0x19410440u, Insn::kMops, "cpyfm [x0]!, [x1]!, x2!"},
    {0x19810440u, Insn::kMops, "cpyfe [x0]!, [x1]!, x2!"},
    {0x1d0404a3u, Insn::kMops, "cpyp [x3]!, [x4]!, x5!"},
    {0x1d4404a3u, Insn::kMops, "cpym [x3]!, [x4]!, x5!"},
    {0x1d8404a3u, Insn::kMops, "cpye [x3]!, [x4]!, x5!"},
    {0x1907d506u, Insn::kMops, "cpyfpwtn [x6]!, [x7]!, x8!"},
    {0x19c20420u, Insn::kMops, "setp [x0]!, x1!, x2"},
    {0x19c24420u, Insn::kMops, "setm [x0]!, x1!, x2"},
    {0x19c28420u, Insn::kMops, "sete [x0]!, x1!, x2"},
    {0x1dc50483u, Insn::kMops, "setgp [x3]!, x4!, x5"},
    {0x19c824e6u, Insn::kMops, "setpn [x6]!, x7!, x8"},
    {0xdac02020u, Insn::kCssc, "abs x0, x1"},
    {0x5ac02062u, Insn::kCssc, "abs w2, w3"},
    {0xdac01ca4u, Insn::kCssc, "cnt x4, x5"},
    {0x5ac018e6u, Insn::kCssc, "ctz w6, w7"},
    {0x9aca6128u, Insn::kCssc, "smax x8, x9, x10"},
    {0x1acd698bu, Insn::kCssc, "smin w11, w12, w13"},
    {0x9ad065eeu, Insn::kCssc, "umax x14, x15, x16"},
    {0x1ad46e71u, Insn::kCssc, "umin w17, w19, w20"},
    {0x91c3ec20u, Insn::kCssc, "smax x0, x1, #-5"},
    {0x11cf2062u, Insn::kCssc, "umin w2, w3, #200"},
    {0x2518e3e0u, Insn::kSve, "ptrue p0.b"},
    {0x04e20020u, Insn::kSve, "add z0.d, z1.d, z2.d"},
    {0xa5e14403u, Insn::kSve, "ld1d { z3.d }, p1/z, [x0, x1, lsl #3]"},
    {0x25a41c62u, Insn::kSve, "whilelo p2.s, x3, x4"},
    {0x04e0e3e5u, Insn::kSve, "cntd x5"},
    {0xd503477fu, Insn::kSme, "smstart"},
    {0xd503467fu, Insn::kSme, "smstop"},
    {0xc00800ffu, Insn::kSme, "zero {za}"},
    {0xc0902040u, Insn::kSme, "addha za0.s, p0/m, p1/m, z2.s"},
    {0x80856881u, Insn::kSme, "fmopa za1.s, p2/m, p3/m, z4.s, z5.s"},
    {0x00201000u, Insn::kApple, ".inst 0x201000"},
    {0x00201220u, Insn::kApple, ".inst 0x201220"},
    {0x00201420u, Insn::kApple, ".inst 0x201420"},
    {0x00201400u, Insn::kApple, ".inst 0x201400"},
    {0xd53cf080u, Insn::kSysImpdef, "mrs x0, S3_4_C15_C0_4"},
    {0xd518f101u, Insn::kSysImpdef, "msr S3_0_C15_C1_0, x1"},
    {0xd53eb002u, Insn::kSysImpdef, "mrs x2, S3_6_C11_C0_0"},
    {0xd508f003u, Insn::kSysImpdef, "sys #0, c15, c0, #0, x3"},
    {0xd5380004u, Insn::kSys, "mrs x4, MIDR_EL1"},
    {0xd518d085u, Insn::kSys, "msr TPIDR_EL1, x5"},
    {0xd5380606u, Insn::kSys, "mrs x6, ID_AA64ISAR0_EL1"},
    {0xd50b7d27u, Insn::kSys, "dc cvadp, x7"},
    {0xd53b9d08u, Insn::kSys, "mrs x8, PMCCNTR_EL0"},
    {0xd50343dfu, Insn::kSys, "msr DAIFSet, #3"},
    {0x00000000u, Insn::kUdf, "udf #0"},
    {0x0000ffffu, Insn::kUdf, "udf #65535"},
    {0xd503201fu, Insn::kNative, "nop"},
    {0xd65f03c0u, Insn::kNative, "ret"},
    {0xd5033fdfu, Insn::kNative, "isb"},
    {0xd63f0060u, Insn::kNative, "blr x3"},
    {0xd61f0080u, Insn::kNative, "br x4"},
    {0xaa1f03e5u, Insn::kNative, "mov x5, xzr"},
    {0xd53be046u, Insn::kNative, "mrs x6, CNTVCT_EL0"},
    {0xd53be027u, Insn::kNative, "mrs x7, CNTPCT_EL0"},
    {0x1e6200a3u, Insn::kNative, "scvtf d3, w5"},
    {0x8b020020u, Insn::kOther, "add x0, x1, x2"},
    {0xf9400483u, Insn::kOther, "ldr x3, [x4, #8]"},
    {0xf8bfc0c5u, Insn::kOther, "ldapr x5, [x6]"},
    {0xc89ffd07u, Insn::kOther, "stlr x7, [x8]"},
    {0x4e22cc20u, Insn::kOther, "fmla v0.4s, v1.4s, v2.4s"},
    {0x4e859483u, Insn::kOther, "sdot v3.4s, v4.16b, v5.16b"},
    {0x6fa8e0e6u, Insn::kOther, "udot v6.4s, v7.16b, v8.4b[1]"},
    {0x6e8b8549u, Insn::kOther, "sqrdmlah v9.4s, v10.4s, v11.4s"},
    {0xf8ec01cdu, Insn::kOther, "ldaddal x12, x13, [x14]"},
    {0xc8effe30u, Insn::kOther, "casal x15, x16, [x17]"},
    {0x4e284820u, Insn::kOther, "aese v0.16b, v1.16b"},
    {0x5e044062u, Insn::kOther, "sha256h q2, q3, v4.4s"},
    {0x0ee7e0c5u, Insn::kOther, "pmull v5.1q, v6.1d, v7.1d"},
    {0x9aca5d28u, Insn::kOther, "crc32cx w8, w9, x10"},
    {0x6fad918bu, Insn::kOther, "fmulx v11.4s, v12.4s, v13.s[1]"},
    {0x6f90f9eeu, Insn::kOther, "sqrdmlsh v14.4s, v15.4s, v16.s[2]"},
    {0x1e674251u, Insn::kOther, "frintx d17, d18"},
    {0x1e780293u, Insn::kOther, "fcvtzs w19, d20"},
    {0xf85f82d5u, Insn::kOther, "ldur x21, [x22, #-8]"},
    {0xb8003317u, Insn::kOther, "stur w23, [x24, #3]"},
    {0xb8804359u, Insn::kOther, "ldursw x25, [x26, #4]"},
    {0xf8801360u, Insn::kOther, "prfum pldl1keep, [x27, #1]"},
    {0xfa411002u, Insn::kOther, "ccmp x0, x1, #2, ne"},
    {0xba040062u, Insn::kOther, "adcs x2, x3, x4"},
    {0x9b477cc5u, Insn::kOther, "smulh x5, x6, x7"},
    {0x0e4a0d28u, Insn::kOther, "fmla v8.4h, v9.4h, v10.4h"},
    {0xd4001001u, Insn::kOther, "svc #0x80"},
    {0xd4200020u, Insn::kOther, "brk #0x1"},
};

void test_classify() {
    bool seen[kInsnCount] = {};
    for (const Sample &s : kSamples) {
        const Insn got = classify(s.word);
        if (got != s.cls) {
            std::fprintf(stderr, "classify(%#010x '%s') = %s, want %s\n", s.word, s.text,
                         kInsnNames[static_cast<uint32_t>(got)], kInsnNames[static_cast<uint32_t>(s.cls)]);
            std::abort();
        }
        seen[static_cast<uint32_t>(got)] = true;
    }
    /* Every class has a sample, except UNREAD, which is an outcome and not an encoding. */
    for (uint32_t i = 0; i < kInsnCount; ++i)
        assert(seen[i] || i == static_cast<uint32_t>(Insn::kUnread));

    assert(repeats(Disp::kEmulTier1) && repeats(Disp::kEmulTier3) && repeats(Disp::kDataAbort) &&
           repeats(Disp::kUnhandled));
    assert(!repeats(Disp::kPageRewrite) && !repeats(Disp::kWordRewrite) && !repeats(Disp::kRetry) &&
           !repeats(Disp::kRefetch) && !repeats(Disp::kNoRead));
}

uint32_t idx(Insn c) {
    return static_cast<uint32_t>(c);
}
uint32_t idx(Disp d) {
    return static_cast<uint32_t>(d);
}

uint32_t used_sites(const State &st) {
    uint32_t n = 0;
    for (const SiteSlot &s : st.sites)
        n += s.pc != 0 ? 1u : 0u;
    return n;
}

const ProcSlot *find_proc(const State &st, const char *name) {
    for (const ProcSlot &p : st.procs)
        if (p.key != 0 && std::strcmp(p.name, name) == 0) return &p;
    return nullptr;
}

const SiteSlot *find_site(const State &st, uint64_t pc) {
    for (const SiteSlot &s : st.sites)
        if (s.pc == pc) return &s;
    return nullptr;
}

void test_record() {
    auto st = std::make_unique<State>();

    st->record(0x1a0001000ULL, 0x1e7e0020u, idx(Disp::kEmulTier3), 0u, "Safari"); /* fjcvtzs */
    st->record(0x1a0001000ULL, 0x1e7e0020u, idx(Disp::kEmulTier3), 0u, "Safari");
    assert(st->total == 2 && st->by_insn[idx(Insn::kJscvt)] == 2 && st->by_disp[idx(Disp::kEmulTier3)] == 2);
    const ProcSlot *safari = find_proc(*st, "Safari");
    assert(safari && safari->total == 2 && safari->by_insn[idx(Insn::kJscvt)] == 2);
    const SiteSlot *site = find_site(*st, 0x1a0001000ULL);
    assert(site && site->count == 2 && site->insn == 0x1e7e0020u && site->cls == idx(Insn::kJscvt) &&
           site->disp == idx(Disp::kEmulTier3) && std::strcmp(site->name, "Safari") == 0);
    assert(used_sites(*st) == 1);

    /* A rewrite fixes its site, so it gets no site slot; the replaced words are summed. */
    st->record(0x1a0002000ULL, 0xd65f0fffu, idx(Disp::kPageRewrite), 37u, "WindowServer");
    st->record(0x1a0003000ULL, 0xd65f0fffu, idx(Disp::kWordRewrite), 5u, "WindowServer");
    assert(st->rewritten_words == 37 && used_sites(*st) == 1);
    assert(st->by_insn[idx(Insn::kPacRet)] == 2 && st->by_disp[idx(Disp::kPageRewrite)] == 1);

    /* An unread word is UNREAD whatever the shim passed as the instruction (0 would decode as UDF). */
    st->record(0x1a0004000ULL, 0u, idx(Disp::kNoRead), 0u, "WindowServer");
    st->record(0x1a0004000ULL, 0u, idx(Disp::kRefetch), 0u, "WindowServer");
    assert(st->by_insn[idx(Insn::kUnread)] == 2 && st->by_insn[idx(Insn::kUdf)] == 0);
    assert(used_sites(*st) == 1);

    /* An outcome number the kext does not know counts as unhandled instead of indexing out of range. */
    st->record(0x1a0005000ULL, 0xd500401fu, 99u, 0u, "WindowServer"); /* cfinv */
    assert(st->by_disp[idx(Disp::kUnhandled)] == 1 && st->by_insn[idx(Insn::kFlagM)] == 1);
    assert(find_site(*st, 0x1a0005000ULL) != nullptr);
    assert(find_proc(*st, "WindowServer")->total == 5);

    /* A long name is cut to fit and still found again. */
    const char *longname = "com.apple.WebKit.WebContent.Development.Extra";
    st->record(0x1a0006000ULL, 0x99500062u, idx(Disp::kEmulTier3), 0u, longname);
    st->record(0x1a0006000ULL, 0x99500062u, idx(Disp::kEmulTier3), 0u, longname);
    const ProcSlot *cut = find_proc(*st, "com.apple.WebKit.WebContent.Dev");
    assert(cut && cut->total == 2 && std::strlen(cut->name) == kNameLen - 1);
    assert(std::strcmp(find_site(*st, 0x1a0006000ULL)->name, "com.apple.WebKi") == 0);

    /* More sites and more processes than there are slots: the rest is counted as overflow, nothing is lost. */
    auto big = std::make_unique<State>();
    for (uint32_t i = 0; i < 5000u; ++i)
        big->record(0x100000000ULL + 4u * i, 0x99500062u, idx(Disp::kEmulTier3), 0u, "p");
    uint64_t site_sum = 0;
    for (const SiteSlot &s : big->sites)
        site_sum += s.count;
    assert(used_sites(*big) <= kSiteSlots && big->site_overflow > 0 && site_sum + big->site_overflow == 5000);
    for (uint32_t i = 0; i < 3000u; ++i) {
        char name[kNameLen];
        std::snprintf(name, sizeof(name), "proc%u", i);
        big->record(0, 0xd65f0fffu, idx(Disp::kPageRewrite), 1u, name);
    }
    uint64_t proc_sum = 0;
    for (const ProcSlot &p : big->procs)
        proc_sum += p.total;
    assert(big->proc_overflow > 0 && proc_sum + big->proc_overflow == big->total && big->total == 8000);

    /* Four threads on one State: every count is still accounted for. */
    auto shared = std::make_unique<State>();
    const uint32_t kPerThread = 100000u;
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < 4u; ++t) {
        threads.emplace_back([&shared, t] {
            static const char *const names[] = {"WindowServer", "Safari", "backboardd"};
            for (uint32_t i = 0; i < kPerThread; ++i) {
                const bool emul = (i & 1u) != 0u;
                shared->record(0x180000000ULL + 4u * ((i + t) % 8u), emul ? 0x99500062u : 0xd65f0fffu,
                               emul ? idx(Disp::kEmulTier3) : idx(Disp::kPageRewrite), 1u,
                               names[(i + t) % 3u]);
            }
        });
    }
    for (auto &th : threads)
        th.join();
    uint64_t by_insn = 0, by_disp = 0, procs = 0, sites = 0;
    for (uint64_t v : shared->by_insn)
        by_insn += v;
    for (uint64_t v : shared->by_disp)
        by_disp += v;
    for (const ProcSlot &p : shared->procs)
        procs += p.total;
    for (const SiteSlot &s : shared->sites)
        sites += s.count;
    assert(shared->total == 4u * kPerThread && by_insn == shared->total && by_disp == shared->total);
    assert(procs == shared->total && shared->proc_overflow == 0);
    assert(sites == 2u * kPerThread && used_sites(*shared) == 8 &&
           shared->rewritten_words == 2u * kPerThread);
}

void test_helpers() {
    Line l;
    l.hex(0);
    l.ch(' ');
    l.hex(0x1a2bULL);
    l.ch(' ');
    l.hex(0xfffffe000ad1e000ULL);
    l.ch(' ');
    l.dec(0);
    l.ch(' ');
    l.dec(18446744073709551615ULL);
    l.kv("k", 7);
    assert(std::string(l.buf) == "0x0 0x1a2b 0xfffffe000ad1e000 0 18446744073709551615 k=7");

    Line full;
    for (int i = 0; i < 1000; ++i)
        full.ch('x');
    assert(full.len == sizeof(full.buf) - 1 && full.buf[full.len] == '\0' &&
           std::strlen(full.buf) == full.len);

    /* Descending by value, ties in index order, zeros skipped. */
    const uint64_t v[] = {5, 0, 9, 5, 1, 9};
    uint64_t last_v = ~0ULL;
    uint32_t last_i = 6;
    std::vector<uint32_t> order;
    while (next_top(6, [&](uint32_t i) { return v[i]; }, last_v, last_i))
        order.push_back(last_i);
    assert((order == std::vector<uint32_t>{2, 5, 0, 3, 4}));

    assert(period_seconds(0) == 0 && period_seconds(1) == 10 && period_seconds(2) == 2 &&
           period_seconds(30) == 30 && period_seconds(100000) == 3600);
}

void test_report() {
    auto st = std::make_unique<State>();
    auto prev = std::make_unique<Prev>();
    std::vector<std::string> lines;
    auto emit = [&lines](const char *line) { lines.emplace_back(line); };

    assert(!report(*st, *prev, 110u, 10u, emit) && lines.empty());

    const uint64_t a = 0x1a0001000ULL, b = 0x1a0002000ULL, c = 0x1a0003000ULL;
    for (int i = 0; i < 5; ++i)
        st->record(a, 0x99500062u, idx(Disp::kEmulTier3), 0u, "backboardd"); /* ldapur */
    for (int i = 0; i < 3; ++i)
        st->record(b, 0xf8200420u, idx(Disp::kEmulTier3), 0u, "backboardd"); /* ldraa */
    for (int i = 0; i < 2; ++i)
        st->record(0x1a0009000ULL, 0xd65f0fffu, idx(Disp::kPageRewrite), 10u, "Safari"); /* retab */
    st->record(c, 0xd500401fu, idx(Disp::kUnhandled), 0u, "Safari");                     /* cfinv */

    assert(report(*st, *prev, 120u, 10u, emit));
    assert(lines.size() == 6);
    assert(lines[0] == "[malum:trap] up=120s dt=10s traps=11 total=11 page=2 emu3=8 sigill=1 words=20");
    assert(lines[1] == "[malum:trap] class RCPC2=5 LDRAA=3 PACRET=2 FLAGM=1");
    assert(lines[2] == "[malum:trap] proc backboardd=8(RCPC2) Safari=3(PACRET)");
    assert(lines[3] == "[malum:trap] site pc=0x1a0001000 insn=0x99500062 RCPC2 emu3 n=5 total=5 backboardd");
    assert(lines[4] == "[malum:trap] site pc=0x1a0002000 insn=0xf8200420 LDRAA emu3 n=3 total=3 backboardd");
    assert(lines[5] == "[malum:trap] site pc=0x1a0003000 insn=0xd500401f FLAGM sigill n=1 total=1 Safari");

    /* Nothing new: nothing printed. */
    lines.clear();
    assert(!report(*st, *prev, 130u, 10u, emit) && lines.empty());

    /* Only the interval's traps are reported; totals keep running. */
    st->record(b, 0xf8200420u, idx(Disp::kEmulTier3), 0u, "backboardd");
    st->record(b, 0xf8200420u, idx(Disp::kEmulTier3), 0u, "backboardd");
    assert(report(*st, *prev, 140u, 10u, emit));
    assert(lines.size() == 4);
    assert(lines[0] == "[malum:trap] up=140s dt=10s traps=2 total=13 emu3=2");
    assert(lines[1] == "[malum:trap] class LDRAA=2");
    /* backboardd now has 5 RCPC2 and 5 LDRAA in total; the earlier class in the list is named. */
    assert(lines[2] == "[malum:trap] proc backboardd=2(LDRAA)");
    assert(lines[3] == "[malum:trap] site pc=0x1a0002000 insn=0xf8200420 LDRAA emu3 n=2 total=5 backboardd");

    /* Ageing: once the table is three quarters full, sites that were quiet for a whole interval go. */
    for (uint32_t i = 0; i < 450u; ++i)
        st->record(0x200000000ULL + 4u * i, 0x1e7e0020u, idx(Disp::kEmulTier3), 0u, "jit");
    st->record(a, 0x99500062u, idx(Disp::kEmulTier3), 0u, "backboardd");
    lines.clear();
    assert(report(*st, *prev, 150u, 10u, emit));
    /* Everything that trapped in this interval stays; b and c did not, and the table was crowded. */
    assert(used_sites(*st) >= (kSiteSlots / 4u) * 3u);
    assert(find_site(*st, b) == nullptr && find_site(*st, c) == nullptr);
    assert(find_site(*st, a) != nullptr && find_site(*st, a)->count == 6);
    st->record(a, 0x99500062u, idx(Disp::kEmulTier3), 0u, "backboardd");
    lines.clear();
    assert(report(*st, *prev, 160u, 10u, emit));
    assert(used_sites(*st) == 1 && find_site(*st, a) != nullptr && find_site(*st, a)->count == 7);
    assert(has_line(lines,
                    "[malum:trap] site pc=0x1a0001000 insn=0x99500062 RCPC2 emu3 n=1 total=7 backboardd"));
    /* A freed slot starts from zero for its next owner. */
    st->record(0x200000000ULL, 0x1e7e0020u, idx(Disp::kEmulTier3), 0u, "jit");
    lines.clear();
    assert(report(*st, *prev, 170u, 10u, emit));
    assert(has_line(lines, "[malum:trap] site pc=0x200000000 insn=0x1e7e0020 JSCVT emu3 n=1 total=1 jit"));
}

void test_start_and_abi() {
    /* The slot the shim reads is switched off until start() succeeds. */
    assert(malum_trap_census_abi.magic == kAbiMagic && malum_trap_census_abi.record == nullptr);
    assert(malum_trap_census_abi.flags == 0u);
    assert(sizeof(Abi) == 384 && offsetof(Abi, record) == 8 && offsetof(Abi, flags) == 16 &&
           offsetof(Abi, flagm_kept) == 24 && offsetof(Abi, t1_hvc_logs) == 32 &&
           offsetof(Abi, frint) == 40 && offsetof(Abi, no_relay) == 64 && offsetof(Abi, irqs) == 128);

    reset_stubs();
    assert(!start());
    assert(g_malloc_calls == 0 && g_thread_calls == 0 && malum_trap_census_abi.record == nullptr);
    malum_trap_census_record(0x1000, 0xd65f0fffu, 0u, 0u); /* harmless while off */
    tick(1u, 1u);
    assert(g_logs.empty());

    reset_stubs();
    g_has_arg = true;
    g_arg = 0;
    assert(!start() && g_malloc_calls == 0);

    for (int fail_at = 1; fail_at <= 2; ++fail_at) {
        reset_stubs();
        g_has_arg = true;
        g_arg = 1;
        g_malloc_fail_at = fail_at;
        assert(!start());
        assert(g_malloc_calls == 2 && g_free_calls == 1 && g_thread_calls == 0);
        assert(malum_trap_census_abi.record == nullptr);
    }

    reset_stubs();
    g_has_arg = true;
    g_arg = 1;
    g_thread_ok = false;
    assert(!start());
    assert(g_thread_calls == 1 && g_free_calls == 2 && malum_trap_census_abi.record == nullptr);

    reset_stubs();
    g_has_arg = true;
    g_arg = 5;
    assert(start());
    assert(g_malloc_calls == 2 && g_free_calls == 0 && g_thread_calls == 1);
    assert(malum_trap_census_abi.record == &malum_trap_census_record);
    assert(g_logs.size() == 1 && g_logs[0].find("census on") != std::string::npos);

    /* What the shim does: call through the slot, in the trapping process. */
    g_logs.clear();
    g_proc_name = "MalumStatus";
    malum_trap_census_abi.record(0x1a0002000ULL, 0x1e7e0020u, static_cast<uint32_t>(Disp::kEmulTier3), 0u);
    malum_trap_census_abi.record(0x1a0002000ULL, 0x1e7e0020u, static_cast<uint32_t>(Disp::kEmulTier3), 0u);
    tick(130u, 5u);
    assert(g_logs.size() == 4);
    assert(g_logs[0] == "[malum:trap] up=130s dt=5s traps=2 total=2 emu3=2");
    assert(g_logs[1] == "[malum:trap] class JSCVT=2");
    assert(g_logs[2] == "[malum:trap] proc MalumStatus=2(JSCVT)");
    assert(g_logs[3] ==
           "[malum:trap] site pc=0x1a0002000 insn=0x1e7e0020 JSCVT emu3 n=2 total=2 MalumStatus");
    assert(g_published.size() == 1 && g_published[0] == "TrapCensus");
    for (const char *key : {"Total", "Classes", "Outcomes", "Processes", "Sites", "JSCVT", "emu3",
                            "MalumStatus", "0x1a0002000", "Count", "Insn", "Class", "Outcome", "Process"})
        assert(has_key(key));

    /* A quiet interval prints nothing and leaves the registry alone. */
    g_logs.clear();
    tick(135u, 5u);
    assert(g_logs.empty() && g_published.size() == 1);
}

void test_pac_rewrite_policy() {
    /* No boot-args: cc_fips_test runs the integrity test, so corecrypto stays pristine. */
    assert(!pac_rewrite_policy(false, 0u, false, 0u));
    /* fips_mode as integ_build.sh (4, POST disabled) and the installer (0x40, integrity skipped) set it. */
    assert(pac_rewrite_policy(false, 0u, true, 4u));
    assert(pac_rewrite_policy(false, 0u, true, 0x40u));
    assert(pac_rewrite_policy(true, 1u, true, 0x44u));
    /* Other fips_mode bits leave the integrity test running. */
    assert(!pac_rewrite_policy(false, 0u, true, 0u));
    assert(!pac_rewrite_policy(false, 0u, true, 0x2u));
    assert(!pac_rewrite_policy(false, 0u, true, 0x100u));
    assert(!pac_rewrite_policy(true, 1u, true, 0x3bu));
    /* malum_pacrw=0 always wins; =2 forces it; any other value decides from fips_mode. */
    assert(!pac_rewrite_policy(true, 0u, true, 4u));
    assert(pac_rewrite_policy(true, 2u, false, 0u));
    assert(pac_rewrite_policy(true, 2u, true, 0u));
    assert(!pac_rewrite_policy(true, 7u, false, 0u));
    assert(pac_rewrite_policy(true, 7u, true, 4u));

    /* configure_shim() publishes the result in the word the shim reads and says so once. */
    const struct {
        bool has_pacrw;
        uint32_t pacrw;
        bool has_fips;
        uint32_t fips;
        uint64_t flags;
        const char *log;
    } cases[] = {
        {false, 0u, true, 4u, kFlagCorecryptoRw,
         "[malum:trap] corecrypto pages: %s (malum_pacrw=%u fips_mode=0x%x)\n"},
        {true, 0u, true, 4u, 0u, "[malum:trap] corecrypto pages: %s (malum_pacrw=%u fips_mode=0x%x)\n"},
        {false, 0u, false, 0u, 0u, "[malum:trap] corecrypto pages: %s (malum_pacrw=%u, no fips_mode)\n"},
        {true, 2u, false, 0u, kFlagCorecryptoRw,
         "[malum:trap] corecrypto pages: %s (malum_pacrw=%u, no fips_mode)\n"},
    };
    for (const auto &c : cases) {
        reset_stubs();
        g_has_pacrw = c.has_pacrw;
        g_pacrw = c.pacrw;
        g_has_fips = c.has_fips;
        g_fips = c.fips;
        g_has_flagm = true; /* malum_flagm_patch=0: only the corecrypto flag */
        g_flagm = 0u;
        assert(configure_shim() == c.flags);
        assert(malum_trap_census_abi.flags == c.flags);
        assert(malum_trap_census_abi.magic == kAbiMagic);
        assert(g_logs.size() == 2 && g_logs[1] == c.log);
    }
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 0u;
    assert(configure_shim() == 0u && malum_trap_census_abi.flags == 0u);
}

void test_flagm_policy() {
    /* Absent: the default, all. */
    static_assert(kFlagmPatchDefault == 7u && kFlagmPatchFrint == 4u);
    assert(flagm_policy(false, 0u) == (kFlagFlagmFast | kFlagFlagmNop));
    assert(flagm_policy(false, 1u) == (kFlagFlagmFast | kFlagFlagmNop));
    assert(flagm_patch_arg(false, 0u) == 7u && flagm_patch_arg(true, 0u) == 0u);
    assert(flagm_policy(true, 0u) == 0u);
    assert(flagm_policy(true, 1u) == kFlagFlagmFast);
    assert(flagm_policy(true, 2u) == kFlagFlagmNop);
    assert(flagm_policy(true, 3u) == (kFlagFlagmFast | kFlagFlagmNop));
    assert(flagm_policy(true, 0xfffffffcu) == 0u);
    /* The flags must not collide with the corecrypto one. */
    static_assert((kFlagCorecryptoRw & (kFlagFlagmFast | kFlagFlagmNop)) == 0u);

    /* Off (=0): no flag, no table; both lines are logged. */
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 0u;
    malum_trap_census_abi.flagm_kept = nullptr;
    assert(configure_shim() == 0u && malum_trap_census_abi.flagm_kept == nullptr && g_malloc_calls == 0);
    assert(malum_trap_census_abi.frint == nullptr);
    assert(g_logs.size() == 2 &&
           g_logs[0] == "[malum:trap] flagm: fast=%u nop=%u frint=%u (malum_flagm_patch=%u%s)\n");

    /* =1: the vector fast path only; nothing to allocate. */
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 1u;
    assert(configure_shim() == kFlagFlagmFast && g_malloc_calls == 0);
    assert(malum_trap_census_abi.frint == nullptr);
    assert(g_logs.size() == 2 &&
           g_logs[0] == "[malum:trap] flagm: fast=%u nop=%u frint=%u (malum_flagm_patch=%u%s)\n");

    /* Absent (the default, 7) with fips_mode=4: every flag, and a zeroed kept table published before the
     * flags. */
    reset_stubs();
    g_has_fips = true;
    g_fips = 4u;
    assert(configure_shim() == (kFlagCorecryptoRw | kFlagFlagmFast | kFlagFlagmNop));
    assert(g_malloc_calls == 1);
    assert(malum_trap_census_abi.frint == &malum::jit_code::replace_frint);
    uint64_t *kept = malum_trap_census_abi.flagm_kept;
    assert(kept != nullptr);
    for (uint32_t i = 0; i < kFlagmKeptSlots; ++i)
        assert(kept[i] == 0u);
    std::free(kept);
    malum_trap_census_abi.flagm_kept = nullptr;
    /* The same in the TrapShim property of MalumPi5Status, which outlives the boot log. */
    g_published.clear();
    assert(publish_policy());
    assert(g_published.size() == 1 && g_published[0] == "TrapShim");

    const auto with = [](uint32_t bits) {
        reset_stubs();
        std::free(malum_trap_census_abi.flagm_kept);
        malum_trap_census_abi.flagm_kept = nullptr;
        g_has_flagm = true;
        g_flagm = bits;
    };
    /* =3: Rosetta's as before, and JavaScript's FRINT32Z stay as they are. */
    with(3u);
    assert(configure_shim() == (kFlagFlagmFast | kFlagFlagmNop));
    assert(malum_trap_census_abi.flagm_kept != nullptr && malum_trap_census_abi.frint == nullptr);

    /* =5: JavaScript's without the NOPs for Rosetta; it needs the table as well. */
    with(5u);
    assert(configure_shim() == kFlagFlagmFast);
    assert(malum_trap_census_abi.flagm_kept != nullptr &&
           malum_trap_census_abi.frint == &malum::jit_code::replace_frint);

    /* =7, no memory for the table: nothing is replaced; the fast path does not need it. */
    with(7u);
    g_malloc_fail_at = 1;
    assert(configure_shim() == kFlagFlagmFast && malum_trap_census_abi.flagm_kept == nullptr);
    assert(malum_trap_census_abi.frint == nullptr);

    /* =7, no memory for jit_code.cpp: FRINT32Z is emulated every time, the rest is as usual. */
    with(7u);
    g_jit_starts = false;
    assert(configure_shim() == (kFlagFlagmFast | kFlagFlagmNop));
    assert(malum_trap_census_abi.flagm_kept != nullptr && malum_trap_census_abi.frint == nullptr);
    std::free(malum_trap_census_abi.flagm_kept);
    malum_trap_census_abi.flagm_kept = nullptr;
    g_jit_starts = true;
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 0u;
    assert(configure_shim() == 0u);
}

void test_rosetta_cpu() {
    using namespace malum::trap_census;
    /* Absent, or no CPU count: the shim keeps its default. */
    assert(rosetta_cpu_flags(false, 2u, 4) == 0u && rosetta_cpu(0u) == kRosettaCpuDefault);
    assert(rosetta_cpu_flags(true, 2u, 0) == 0u);
    /* In range: the CPU itself. */
    assert(rosetta_cpu(rosetta_cpu_flags(true, 2u, 4)) == 2u &&
           rosetta_cpu(rosetta_cpu_flags(true, 0u, 4)) == 0u);
    /* Past the last CPU: the last CPU, never an index cpu_to_processor() would read junk at (a Pi with 63). */
    assert(rosetta_cpu(rosetta_cpu_flags(true, 63u, 4)) == 3u);
    assert(rosetta_cpu(rosetta_cpu_flags(true, 63u, 64)) == 63u);
    assert(rosetta_cpu(rosetta_cpu_flags(true, 200u, 128)) == kRosettaCpuMax);
    assert((rosetta_cpu_flags(true, 200u, 128) & ~kRosettaCpuMask) == 0u);
    static_assert((kRosettaCpuMask & (kFlagCorecryptoRw | kFlagFlagmFast | kFlagFlagmNop)) == 0u);
    /* Through configure_shim(): the flags carry it and one more line is logged. */
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 0u;
    g_has_rcpu = true;
    g_rcpu = 63u;
    assert(configure_shim() == (uint64_t{4} << kRosettaCpuShift));
    assert(g_logs.size() == 3);
    reset_stubs();
    g_has_flagm = true;
    g_flagm = 0u;
    assert(configure_shim() == 0u && g_logs.size() == 2);
}

} // namespace

namespace malum::status {
bool set_object(const char *key, OSObject *) noexcept {
    g_published.emplace_back(key);
    return true;
}
} // namespace malum::status

extern "C" {

void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *args, size_t count) {
    if (!fmt) return;
    if (std::strcmp(fmt, "%s\n") == 0 && count == 1) {
        g_logs.emplace_back(reinterpret_cast<const char *>(args[0]));
    } else {
        g_logs.emplace_back(fmt);
    }
}

int kpi_PE_parse_boot_argn(const char *name, void *out, int max_len) {
    if (!name || !out || max_len < 4) return 0;
    const struct {
        const char *name;
        bool has;
        uint32_t value;
    } args[] = {{"malum_trapstat", g_has_arg, g_arg},
                {"malum_pacrw", g_has_pacrw, g_pacrw},
                {"fips_mode", g_has_fips, g_fips},
                {"malum_flagm_patch", g_has_flagm, g_flagm},
                {"malum_rosetta_cpu", g_has_rcpu, g_rcpu}};
    for (const auto &a : args) {
        if (std::strcmp(name, a.name) != 0) continue;
        if (!a.has) return 0;
        std::memcpy(out, &a.value, sizeof(a.value));
        return 1;
    }
    return 0;
}

int kpi_ml_get_cpu_count(void) {
    return g_ncpu;
}

void *kpi_IOMallocData(size_t size) {
    ++g_malloc_calls;
    if (g_malloc_calls == g_malloc_fail_at) return nullptr;
    void *p = std::malloc(size);
    if (p) std::memset(p, 0xa5, size); /* the kernel does not hand out zeroed memory either */
    return p;
}

void kpi_IOFreeData(void *address, size_t) {
    ++g_free_calls;
    std::free(address);
}

void *kpi_IOCreateThread(malum::IOThreadFunc, void *) {
    ++g_thread_calls;
    return g_thread_ok ? reinterpret_cast<void *>(0x1) : nullptr;
}

void kpi_IOSleep(unsigned int) {}

void kpi_proc_selfname(char *buf, int size) {
    std::snprintf(buf, static_cast<size_t>(size), "%s", g_proc_name);
}

void kpi_clock_get_uptime(uint64_t *result) {
    if (result) *result = 0;
}

void kpi_absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) {
    if (result) *result = abstime;
}

malum::OSObject *kpi_OSDictionary_withCapacity(unsigned int) {
    return reinterpret_cast<malum::OSObject *>(new char);
}

bool kpi_OSDictionary_setObject(malum::OSObject *, const char *key, const malum::OSObject *) {
    g_dict_keys.emplace_back(key);
    return true;
}

malum::OSObject *kpi_OSNumber_withNumber(uint64_t, uint32_t) {
    return reinterpret_cast<malum::OSObject *>(new char);
}

malum::OSObject *kpi_OSString_withCString(const char *) {
    return reinterpret_cast<malum::OSObject *>(new char);
}

void kpi_OSObject_release(const malum::OSObject *self) {
    delete reinterpret_cast<const char *>(self);
}

} // extern "C"

int main() {
    test_classify();
    test_record();
    test_helpers();
    test_report();
    test_start_and_abi();
    test_pac_rewrite_policy();
    test_flagm_policy();
    test_rosetta_cpu();
    std::printf("trap_census_driver: all assertions passed\n");
    return 0;
}

namespace malum::jit_code {
bool replace_frint(uint64_t, uint64_t, uint64_t) noexcept {
    return false;
}
bool start(uint64_t *) noexcept {
    return g_jit_starts;
}
} // namespace malum::jit_code
