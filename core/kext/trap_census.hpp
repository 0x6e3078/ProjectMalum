// SPDX-License-Identifier: MIT
#pragma once
/* Trap census: what the EL1 shim's undefined-instruction path is being asked to do, and by whom.
 *
 * The Cortex-A76 is an ARMv8.2 core. macOS 27 userland is built for ARMv8.3 and later cores, so some of its
 * instructions trap and core/kernel/malum_el1_shim.c rewrites or emulates them. With malum_trapstat=1 the
 * shim calls record() for every trap it sees and this module counts them
 *   - by instruction class (classify()),
 *   - by what the shim did with the trap (Disp),
 *   - by process name,
 *   - by site (PC), for the outcomes that repeat: a rewritten site never traps again, an emulated one traps
 *     on every execution, so only those get a table slot.
 *
 * Everything in this header is arithmetic on a caller-provided State, so tests/trap_census_driver.cpp runs it
 * on the host. record() runs in the trapping thread on any core and must never block: counters are lock-free
 * atomics and table slots are claimed with a compare-and-swap. A report can therefore be a few counts out
 * between its lines, which does not matter for a census. */

#include <stddef.h>
#include <stdint.h>

namespace malum::trap_census {

/* First three words of the kext's RW region. The shim (which has no data of its own) reads them on every trap
 * and calls `record` when the magic matches and the pointer lies inside the kext's code. The magic keeps a
 * kernel built without the kext, where FairPlayIOKit's own data is still at that address, switched off.
 * Mirrored by TRAP_ABI_* in core/kernel/malum_el1_shim.c; tests/test_trap_census.py checks the two agree. */
inline constexpr uint64_t kAbiMagic = 0x32534e4350415254ULL; /* "TRAPCNS2" */
/* flags: rewrite PAC instructions in libcorecrypto's pages too (pac_rewrite_policy()). */
inline constexpr uint64_t kFlagCorecryptoRw = 1ULL;
/* flags: emulate FlagM, FJCVTZS and FRINTTS traps in the EL0 vector, before XNU saves any state
 * (flagm_policy()). */
inline constexpr uint64_t kFlagFlagmFast = 2ULL;
/* flags: replace FlagM instructions whose flags are dead by NOPs (flagm_policy()); needs flagm_kept. */
inline constexpr uint64_t kFlagFlagmNop = 4ULL;
/* flags bits 15:8: malum_rosetta_cpu + 1, the CPU the EL1 shim binds every x86_64 (Rosetta 2) thread to (it
 * takes the highest CPU present at or below it); 0 keeps the shim's default, kRosettaCpuDefault. Capped at the
 * last CPU (ncpu - 1, from ml_get_cpu_count()) and at kRosettaCpuMax: cpu_to_processor() does not check its
 * index, and the entries past the real CPUs are not all null. With no CPU count the default stays. */
inline constexpr uint64_t kRosettaCpuShift = 8u;
inline constexpr uint64_t kRosettaCpuMask = 0xffULL << kRosettaCpuShift;
inline constexpr uint32_t kRosettaCpuDefault = 3u;
inline constexpr uint32_t kRosettaCpuMax = 63u;
constexpr uint64_t rosetta_cpu_flags(bool has_arg, uint32_t arg, int ncpu) noexcept {
    if (!has_arg || ncpu <= 0) return 0u;
    uint32_t last = static_cast<uint32_t>(ncpu - 1);
    if (last > kRosettaCpuMax) last = kRosettaCpuMax;
    return static_cast<uint64_t>((arg > last ? last : arg) + 1u) << kRosettaCpuShift;
}
constexpr uint32_t rosetta_cpu(uint64_t flags) noexcept {
    const uint64_t v = (flags & kRosettaCpuMask) >> kRosettaCpuShift;
    return v != 0u ? static_cast<uint32_t>(v - 1u) : kRosettaCpuDefault;
}
/* Slots of the flagm_kept table: physical addresses (| 1) of FlagM sites the shim has seen and kept. */
inline constexpr uint32_t kFlagmKeptSlots = 16384u;
using RecordFn = void (*)(uint64_t pc, uint32_t insn, uint32_t disp, uint32_t detail);
/* Where pa is in it: flagm_kept_slot() in the shim, KEPT_SLOT_MASK in flagm_fast.S. */
constexpr uint32_t kept_slot(uint64_t pa) noexcept {
    return static_cast<uint32_t>((pa >> 2) ^ (pa >> 16)) & (kFlagmKeptSlots - 1u);
}
/* The dyld shared cache of arm64 programs (XNU: SHARED_REGION_BASE_ARM64, SHARED_REGION_SIZE_ARM64) */
constexpr bool in_shared_cache(uint64_t pc) noexcept {
    return pc - 0x180000000ULL < 0x100000000ULL;
}
using FrintFn = bool (*)(uint64_t pc, uint64_t pa, uint64_t kva) noexcept;
struct Abi {
    uint64_t magic;
    RecordFn record;      /* nullptr until start() has enabled the census */
    uint64_t flags;       /* set once by configure_shim(), before userland runs */
    uint64_t *flagm_kept; /* kFlagmKeptSlots words, or nullptr; set before kFlagFlagmNop and frint */
    uint64_t t1_hvc_logs; /* EL1 gate for MALUM_HVC_EL0_TIER1 (capped at 12 boot logs) */
    FrintFn frint;        /* jit_code::replace_frint, or nullptr */
    uint64_t reserved[2];
    /* Interrupts. EL2 writes no_relay before XNU starts (and clears it if a later CPU needs the relay), so it
     * has a cache line that nothing in EL1 writes. sleh_irq counts every interrupt entry in irqs, with one
     * 64-byte cache line per CPU to avoid 4-core false sharing. */
    uint64_t no_relay;
    uint64_t no_relay_line[7];
    uint64_t irqs[4][8]; /* TRAP_ABI_IRQ_CPUS x TRAP_ABI_IRQ_STRIDE (64B per CPU) */
};

/* Trap fast-path policy from malum_flagm_patch, a bit mask; absent = kFlagmPatchDefault, 0 = all off:
 *   1  emulate in the EL0 vector (core/kernel/flagm_fast.S) the traps it can do without XNU: CFINV RMIF SETF8
 *      SETF16 AXFLAG XAFLAG (Rosetta 2) and FJCVTZS FRINT32Z/32X/64Z/64X (JavaScript JITs)
 *   2  replace each FlagM instruction whose flags are dead by a NOP the first time it traps
 *      (core/kernel/flagm_sites.h)
 *   4  replace each FRINT32Z in what JavaScriptCore generates in Apple's programs by a SCVTF (frint_site.h,
 *      jit_code.hpp)
 * Other bits are ignored. */
inline constexpr uint32_t kFlagmPatchDefault = 7u;
inline constexpr uint32_t kFlagmPatchFrint = 4u;
constexpr uint32_t flagm_patch_arg(bool has_arg, uint32_t arg) noexcept {
    return has_arg ? arg : kFlagmPatchDefault;
}
constexpr uint64_t flagm_policy(bool has_arg, uint32_t arg) noexcept {
    const uint32_t v = flagm_patch_arg(has_arg, arg);
    return ((v & 1u) != 0u ? kFlagFlagmFast : 0u) | ((v & 2u) != 0u ? kFlagFlagmNop : 0u);
}

/* Whether the shim may rewrite libcorecrypto's 36 __text pages.
 *
 * Their HMAC (__TEXT,__fips_hmacs) is checked by fipspost_post_integrity, which cc_fips_test (a launchd
 * boot task) runs through fipspost_post(fips_mode). In 26B131's libcorecrypto, fipspost_post returns
 * success before any test when fips_mode bit 2 is set (`tbnz w19, #2` at 0x184be1314 unslid), and the test
 * list skips the integrity test when bit 6 is set (`tbnz w21, #6` at 0x184be0e20). With either bit the HMAC
 * is never computed, so rewritten pages cannot fail it. Without them the pages must stay pristine or
 * launchd panics on the -74.
 *
 * malum_pacrw: 0 = never rewrite them (the old behaviour), 1 or absent = decide from fips_mode,
 * 2 = always (for installs whose cc_fips_test does not run the POST, e.g. the NVMe image's /usr/bin/true). */
inline constexpr uint32_t kFipsModeDisable = 1u << 2;
inline constexpr uint32_t kFipsModeNoInteg = 1u << 6;
constexpr bool pac_rewrite_policy(bool has_pacrw, uint32_t pacrw, bool has_fips_mode,
                                  uint32_t fips_mode) noexcept {
    if (has_pacrw && pacrw == 0u) return false;
    if (has_pacrw && pacrw == 2u) return true;
    return has_fips_mode && (fips_mode & (kFipsModeDisable | kFipsModeNoInteg)) != 0u;
}

/* Instruction classes. One per architecture feature the A76 lacks, so a count answers "is FEAT_x costing us".
 * Hint-space PAC and BTI (PACIASP, AUTIBSP, BTI ...) execute as NOPs on the A76 and never get here. */
enum class Insn : uint8_t {
    kUnread,    /* the instruction word could not be read */
    kNative,    /* already a plain ARMv8.2 instruction: another core rewrote the page first */
    kPacRet,    /* RETAA RETAB */
    kPacBr,     /* BRAA BRAB BRAAZ BRABZ BLRAA BLRAB BLRAAZ BLRABZ */
    kPacEret,   /* ERETAA ERETAB */
    kPacSign,   /* PACIA..PACDB AUTIA..AUTDB and their Z forms (the non-hint encodings) */
    kPacStrip,  /* XPACI XPACD */
    kPacGa,     /* PACGA */
    kLdraa,     /* LDRAA LDRAB */
    kJscvt,     /* FJCVTZS */
    kFcma,      /* FCMLA FCADD */
    kRcpc2,     /* LDAPUR* STLUR* */
    kFlagM,     /* CFINV RMIF SETF8 SETF16 */
    kFlagM2,    /* AXFLAG XAFLAG */
    kFhm,       /* FMLAL FMLSL FMLAL2 FMLSL2 */
    kDit,       /* MSR/MRS DIT */
    kSha3,      /* EOR3 BCAX RAX1 XAR */
    kSha512,    /* SHA512H SHA512H2 SHA512SU0 SHA512SU1 */
    kSm3Sm4,    /* SM3* SM4* */
    kFrintTs,   /* FRINT32Z FRINT32X FRINT64Z FRINT64X */
    kSb,        /* SB */
    kSsbs,      /* MSR/MRS SSBS */
    kMte,       /* IRG GMI ADDG SUBG SUBP(S) STG..LDG STGP, MSR/MRS TCO */
    kRng,       /* MRS RNDR / RNDRRS */
    kEcv,       /* MRS CNTVCTSS_EL0 / CNTPCTSS_EL0 */
    kBf16,      /* BFDOT BFMMLA BFMLAL* BFCVT* */
    kI8mm,      /* SMMLA UMMLA USMMLA USDOT SUDOT */
    kWfxt,      /* WFET WFIT */
    kLs64,      /* LD64B ST64B ST64BV ST64BV0 */
    kMops,      /* CPY* SET* */
    kCssc,      /* ABS CNT CTZ SMAX SMIN UMAX UMIN */
    kSve,       /* SVE / SVE2 encoding space */
    kSme,       /* SME encoding space, SMSTART / SMSTOP */
    kApple,     /* Apple AMX and GXF (0x00201000..0x002017ff) */
    kSysImpdef, /* MRS/MSR/SYS on an implementation-defined register (CRn 11 or 15) */
    kSys,       /* any other MRS/MSR/SYS/hint that trapped */
    kUdf,       /* UDF #imm16 */
    kOther,
    kCount
};
inline constexpr uint32_t kInsnCount = static_cast<uint32_t>(Insn::kCount);
inline constexpr const char *const kInsnNames[] = {
    "UNREAD", "NATIVE", "PACRET", "PACBR",  "PACERET", "PACSIGN", "PACSTRIP", "PACGA",  "LDRAA",  "JSCVT",
    "FCMA",   "RCPC2",  "FLAGM",  "FLAGM2", "FHM",     "DIT",     "SHA3",     "SHA512", "SM3SM4", "FRINTTS",
    "SB",     "SSBS",   "MTE",    "RNG",    "ECV",     "BF16",    "I8MM",     "WFXT",   "LS64",   "MOPS",
    "CSSC",   "SVE",    "SME",    "APPLE",  "SYSIMP",  "SYS",     "UDF",      "OTHER",
};
static_assert(sizeof(kInsnNames) / sizeof(kInsnNames[0]) == kInsnCount);

/* What the shim did with the trap. The numbers are the CENSUS_* values in malum_el1_shim.c. */
enum class Disp : uint8_t {
    kPageRewrite, /* Tier 1: the whole 16 KiB page was rewritten; detail = words replaced */
    kWordRewrite, /* only the trapping word was rewritten: Tier 1 on an execute-only page, or a dead FlagM */
    kEmulTier1,   /* a Tier 1 instruction on a page that may not be written: emulated on every execution */
    kEmulTier3,   /* no ARMv8.2 equivalent: emulated on every execution */
    kRetry,       /* another core had already rewritten the word; re-executed */
    kRefetch,     /* the page was gone when the shim looked; re-executed so the fetch faults it back in */
    kDataAbort, /* the emulated load or store faulted; passed on as a data abort, the instruction traps again */
    kUnhandled, /* not something the shim handles: the process gets SIGILL */
    kNoRead,    /* the instruction could not be read: SIGILL */
    kCount
};
inline constexpr uint32_t kDispCount = static_cast<uint32_t>(Disp::kCount);
inline constexpr const char *const kDispNames[] = {
    "page", "word", "emu1", "emu3", "retry", "refetch", "dabt", "sigill", "noread",
};
static_assert(sizeof(kDispNames) / sizeof(kDispNames[0]) == kDispCount);

/* True for the outcomes that leave the site as it was, so it traps again the next time it runs. */
constexpr bool repeats(Disp d) noexcept {
    return d == Disp::kEmulTier1 || d == Disp::kEmulTier3 || d == Disp::kDataAbort || d == Disp::kUnhandled;
}

constexpr bool is(uint32_t w, uint32_t mask, uint32_t match) noexcept {
    return (w & mask) == match;
}

/* Class of one A64 instruction word. Encodings are from the Arm A-profile A64 instruction set tables;
 * tests/trap_census_driver.cpp holds an assembled sample of every class. */
constexpr Insn classify(uint32_t w) noexcept {
    /* What our own rewrites leave behind: NOP, RET, ISB, BLR/BR Xn, MOV Xt,XZR, MRS CNTVCT/CNTPCT, SCVTF Dd,Wn. */
    if (w == 0xd503201fu || w == 0xd65f03c0u || w == 0xd5033fdfu || is(w, 0xfffffc1fu, 0xd63f0000u) ||
        is(w, 0xfffffc1fu, 0xd61f0000u) || is(w, 0xffffffe0u, 0xaa1f03e0u) ||
        is(w, 0xffffffe0u, 0xd53be040u) || is(w, 0xffffffe0u, 0xd53be020u) || is(w, 0xfffffc00u, 0x1e620000u))
        return Insn::kNative;
    if (is(w, 0xffff0000u, 0u)) return Insn::kUdf;
    if (is(w, 0xfffff800u, 0x00201000u)) return Insn::kApple;
    if (is(w, 0x1e000000u, 0x04000000u)) return Insn::kSve;
    if (is(w, 0x9e000000u, 0x80000000u) || is(w, 0xfffff0ffu, 0xd503407fu)) return Insn::kSme;

    /* ARMv8.3 pointer authentication */
    if (w == 0xd65f0bffu || w == 0xd65f0fffu) return Insn::kPacRet;
    if (w == 0xd69f0bffu || w == 0xd69f0fffu) return Insn::kPacEret;
    if (is(w, 0xffdff800u, 0xd71f0800u) || is(w, 0xffdff81fu, 0xd61f081fu)) return Insn::kPacBr;
    if (is(w, 0xffffc000u, 0xdac10000u)) return Insn::kPacSign;
    if (is(w, 0xfffff800u, 0xdac14000u)) return Insn::kPacStrip;
    if (is(w, 0xffe0fc00u, 0x9ac03000u)) return Insn::kPacGa;
    if (is(w, 0xff200400u, 0xf8200400u)) return Insn::kLdraa;
    /* ARMv8.3 JSCVT and complex numbers */
    if (is(w, 0xfffffc00u, 0x1e7e0000u)) return Insn::kJscvt;
    if (is(w, 0xbf20e400u, 0x2e00c400u) || is(w, 0xbf20ec00u, 0x2e00e400u) || is(w, 0xbf009400u, 0x2f001000u))
        return Insn::kFcma;
    /* ARMv8.4 */
    if (is(w, 0x3f200c00u, 0x19000000u)) return Insn::kRcpc2;
    if (w == 0xd500401fu || is(w, 0xffe07c10u, 0xba000400u) || is(w, 0xffffbc1fu, 0x3a00080du))
        return Insn::kFlagM;
    if (is(w, 0xbf60fc00u, 0x0e20ec00u) || is(w, 0xbf60fc00u, 0x2e20cc00u) ||
        is(w, 0xbfc0b400u, 0x0f800000u) || is(w, 0xbfc0b400u, 0x2f808000u))
        return Insn::kFhm;
    if (is(w, 0xfffff0ffu, 0xd503405fu) || is(w, 0xffffffe0u, 0xd51b42a0u) || is(w, 0xffffffe0u, 0xd53b42a0u))
        return Insn::kDit;
    if (is(w, 0xff000000u, 0xce000000u)) {
        if (is(w, 0xffe08000u, 0xce000000u) || is(w, 0xffe08000u, 0xce200000u) ||
            is(w, 0xffe0fc00u, 0xce608c00u) || is(w, 0xffe00000u, 0xce800000u))
            return Insn::kSha3;
        if (is(w, 0xffe0f000u, 0xce608000u) || is(w, 0xfffffc00u, 0xcec08000u)) return Insn::kSha512;
        return Insn::kSm3Sm4;
    }
    /* ARMv8.5 */
    if (w == 0xd500405fu || w == 0xd500403fu) return Insn::kFlagM2;
    if (is(w, 0xff3e7c00u, 0x1e284000u) || is(w, 0x9fbfec00u, 0x0e21e800u)) return Insn::kFrintTs;
    if (w == 0xd50330ffu) return Insn::kSb;
    if (is(w, 0xffffffe0u, 0xd51b42c0u) || is(w, 0xffffffe0u, 0xd53b42c0u) || is(w, 0xfffff0ffu, 0xd503403fu))
        return Insn::kSsbs;
    if (is(w, 0xfffff0ffu, 0xd503409fu) || is(w, 0xffffffe0u, 0xd51b42e0u) ||
        is(w, 0xffffffe0u, 0xd53b42e0u) || is(w, 0xffe0f800u, 0x9ac01000u) ||
        is(w, 0xffc0c000u, 0x91800000u) || is(w, 0xffc0c000u, 0xd1800000u) ||
        is(w, 0xffe0fc00u, 0x9ac00000u) || is(w, 0xffe0fc00u, 0xbac00000u) ||
        is(w, 0xff200000u, 0xd9200000u) || is(w, 0xfe400000u, 0x68000000u))
        return Insn::kMte;
    if (is(w, 0xffffffc0u, 0xd53b2400u)) return Insn::kRng;
    /* ARMv8.6 and later */
    if (is(w, 0xffffffe0u, 0xd53be0c0u) || is(w, 0xffffffe0u, 0xd53be0a0u)) return Insn::kEcv;
    if (is(w, 0xbf60fc00u, 0x2e40fc00u) || is(w, 0xffe0fc00u, 0x6e40ec00u) ||
        is(w, 0xbf40f400u, 0x0f40f000u) || is(w, 0xfffffc00u, 0x1e634000u) || is(w, 0xbffffc00u, 0x0ea16800u))
        return Insn::kBf16;
    if (is(w, 0xdfe0fc00u, 0x4e80a400u) || is(w, 0xffe0fc00u, 0x4e80ac00u) ||
        is(w, 0xbfe0fc00u, 0x0e809c00u) || is(w, 0xbf40f400u, 0x0f00f000u))
        return Insn::kI8mm;
    if (is(w, 0xffffffc0u, 0xd5031000u)) return Insn::kWfxt;
    if (is(w, 0xffe0ec00u, 0xf820a000u) || is(w, 0xffffbc00u, 0xf83f9000u)) return Insn::kLs64;
    if (is(w, 0x3b200c00u, 0x19000400u)) return Insn::kMops;
    if (is(w, 0x7ffff800u, 0x5ac01800u) || is(w, 0x7ffffc00u, 0x5ac02000u) ||
        is(w, 0x7fe0f000u, 0x1ac06000u) || is(w, 0x7fc00000u, 0x11c00000u))
        return Insn::kCssc;
    /* Whatever else is in the system instruction space */
    if (is(w, 0xffc00000u, 0xd5000000u)) {
        const uint32_t op0 = (w >> 19) & 3u;
        const uint32_t crn = (w >> 12) & 0xfu;
        if ((op0 == 1u || op0 == 3u) && (crn == 11u || crn == 15u)) return Insn::kSysImpdef;
        return Insn::kSys;
    }
    return Insn::kOther;
}

template <typename T> inline void bump(T &v, T by = 1) noexcept {
    __atomic_fetch_add(&v, by, __ATOMIC_RELAXED);
}
template <typename T> inline T peek(const T &v) noexcept {
    return __atomic_load_n(&v, __ATOMIC_RELAXED);
}

inline constexpr uint32_t kProcSlots = 512u;
inline constexpr uint32_t kSiteSlots = 512u;
inline constexpr uint32_t kProbe = 16u;   /* slots tried before a trap is counted as table overflow */
inline constexpr uint32_t kNameLen = 32u; /* process name with its NUL; p_name is 33 bytes */
inline constexpr uint32_t kSiteNameLen = 16u;
inline constexpr uint32_t kNoSlot = 0xffffffffu;

struct ProcSlot {
    uint32_t key; /* hash of the name, 0 = free */
    uint32_t total;
    char name[kNameLen];
    uint32_t by_insn[kInsnCount];
};

struct SiteSlot {
    uint64_t pc; /* 0 = free */
    uint32_t count;
    uint32_t insn;
    uint8_t cls;
    uint8_t disp;
    char name[kSiteNameLen]; /* first process seen there */
};

inline uint32_t name_hash(const char *s) noexcept {
    uint32_t h = 0x811c9dc5u; /* FNV-1a */
    for (uint32_t i = 0; i < kNameLen - 1u && s[i] != '\0'; ++i)
        h = (h ^ static_cast<uint8_t>(s[i])) * 0x01000193u;
    return h != 0u ? h : 1u;
}

inline uint32_t site_hash(uint64_t pc) noexcept {
    return (static_cast<uint32_t>(pc >> 2) * 0x9e3779b1u) >> 16;
}

/* Must start out zeroed. About 120 KiB, so it is allocated only when the census is on. */
struct State {
    uint64_t total;
    uint64_t by_insn[kInsnCount];
    uint64_t by_disp[kDispCount];
    uint64_t rewritten_words; /* words replaced by Tier 1 page rewrites */
    uint64_t proc_overflow;   /* traps whose process found no free slot */
    uint64_t site_overflow;   /* repeating traps whose site found no free slot */
    ProcSlot procs[kProcSlots];
    SiteSlot sites[kSiteSlots];

    uint32_t proc_slot(const char *name) noexcept {
        const uint32_t key = name_hash(name);
        for (uint32_t i = 0; i < kProbe; ++i) {
            const uint32_t idx = (key + i) % kProcSlots;
            ProcSlot &p = procs[idx];
            uint32_t cur = peek(p.key);
            if (cur == 0u &&
                __atomic_compare_exchange_n(&p.key, &cur, key, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                for (uint32_t k = 0; k < kNameLen - 1u && name[k] != '\0'; ++k)
                    p.name[k] = name[k];
                return idx;
            }
            if (cur == key) return idx;
        }
        return kNoSlot;
    }

    void record(uint64_t pc, uint32_t insn, uint32_t disp_raw, uint32_t detail, const char *name) noexcept {
        const Disp disp = disp_raw < kDispCount ? static_cast<Disp>(disp_raw) : Disp::kUnhandled;
        const bool unread = disp == Disp::kNoRead || disp == Disp::kRefetch;
        const Insn cls = unread ? Insn::kUnread : classify(insn);
        const uint32_t c = static_cast<uint32_t>(cls);
        bump(total);
        bump(by_insn[c]);
        bump(by_disp[static_cast<uint32_t>(disp)]);
        if (disp == Disp::kPageRewrite) bump(rewritten_words, static_cast<uint64_t>(detail));

        const uint32_t pi = proc_slot(name);
        if (pi != kNoSlot) {
            bump(procs[pi].total);
            bump(procs[pi].by_insn[c]);
        } else {
            bump(proc_overflow);
        }

        if (!repeats(disp) || pc == 0u) return;
        const uint32_t h = site_hash(pc);
        for (uint32_t i = 0; i < kProbe; ++i) {
            SiteSlot &s = sites[(h + i) % kSiteSlots];
            uint64_t cur = peek(s.pc);
            if (cur == 0u &&
                __atomic_compare_exchange_n(&s.pc, &cur, pc, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                s.insn = insn;
                s.cls = static_cast<uint8_t>(cls);
                s.disp = static_cast<uint8_t>(disp);
                for (uint32_t k = 0; k < kSiteNameLen - 1u && name[k] != '\0'; ++k)
                    s.name[k] = name[k];
                cur = pc;
            }
            if (cur == pc) {
                bump(s.count);
                return;
            }
        }
        bump(site_overflow);
    }
};

/* One log line, always NUL-terminated, silently truncated at the end of the buffer. */
struct Line {
    char buf[240];
    uint32_t len;

    Line() noexcept : len(0u) { buf[0] = '\0'; }
    void ch(char c) noexcept {
        if (len + 1u < sizeof(buf)) {
            buf[len++] = c;
            buf[len] = '\0';
        }
    }
    void str(const char *s) noexcept {
        for (; *s != '\0'; ++s)
            ch(*s);
    }
    void dec(uint64_t v) noexcept {
        char tmp[20];
        uint32_t n = 0u;
        do {
            tmp[n++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0u);
        while (n != 0u)
            ch(tmp[--n]);
    }
    void hex(uint64_t v) noexcept {
        str("0x");
        bool started = false;
        for (int shift = 60; shift >= 0; shift -= 4) {
            const uint32_t nib = static_cast<uint32_t>(v >> shift) & 0xfu;
            if (nib != 0u || started || shift == 0) {
                ch("0123456789abcdef"[nib]);
                started = true;
            }
        }
    }
    void kv(const char *key, uint64_t v) noexcept {
        ch(' ');
        str(key);
        ch('=');
        dec(v);
    }
};

/* Walk indices 0..n-1 in descending value(i) order, skipping zeros; equal values come in index order.
 * Start with last_v = ~0 and last_i = n; each true return leaves the next index in last_i. No scratch memory. */
template <class ValueFn>
inline bool next_top(uint32_t n, ValueFn &&value, uint64_t &last_v, uint32_t &last_i) noexcept {
    uint64_t best = 0u;
    uint32_t best_i = n;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t v = value(i);
        if (v == 0u || v > last_v || (v == last_v && last_i != n && i <= last_i)) continue;
        if (v > best) {
            best = v;
            best_i = i;
        }
    }
    if (best_i == n) return false;
    last_v = best;
    last_i = best_i;
    return true;
}

/* Counter values at the previous report. Must start out zeroed. */
struct Prev {
    uint64_t total;
    uint64_t by_insn[kInsnCount];
    uint64_t by_disp[kDispCount];
    uint64_t rewritten_words;
    uint32_t proc_total[kProcSlots];
    uint32_t site_count[kSiteSlots];
};

inline constexpr uint32_t kTopClasses = 12u;
inline constexpr uint32_t kTopProcs = 6u;
inline constexpr uint32_t kTopSites = 6u;

/* Name of the class a process trapped on most. */
inline const char *top_class(const ProcSlot &p) noexcept {
    uint32_t best = 0u, best_i = static_cast<uint32_t>(Insn::kOther);
    for (uint32_t i = 0; i < kInsnCount; ++i) {
        const uint32_t v = peek(p.by_insn[i]);
        if (v > best) {
            best = v;
            best_i = i;
        }
    }
    return kInsnNames[best_i];
}

/* Emit the "[malum:trap]" lines for the traps since the previous report, then make this the previous one.
 * Nothing is emitted, and false is returned, when no trap arrived in between.
 *   [malum:trap] up=120s dt=10s traps=<in the interval> total=<since boot> <disp>=<n>... words=<n>
 *   [malum:trap] class <CLASS>=<n>...                       classes, most frequent first
 *   [malum:trap] proc <name>=<n>(<its top class>)...        processes, most frequent first
 *   [malum:trap] site pc=<hex> insn=<hex> <CLASS> <disp> n=<n> total=<n> <process>     one per hot site
 * Sites that saw nothing in the interval are dropped once the table is three quarters full, so one-off
 * sites cannot crowd out the hot ones. */
template <class Emit>
inline bool report(State &st, Prev &prev, uint32_t up_s, uint32_t dt_s, Emit &&emit) noexcept {
    const uint64_t total = peek(st.total);
    if (total == prev.total) return false;

    Line l;
    l.str("[malum:trap]");
    l.kv("up", up_s);
    l.ch('s');
    l.kv("dt", dt_s);
    l.ch('s');
    l.kv("traps", total - prev.total);
    l.kv("total", total);
    prev.total = total;
    for (uint32_t i = 0; i < kDispCount; ++i) {
        const uint64_t v = peek(st.by_disp[i]);
        if (v != prev.by_disp[i]) l.kv(kDispNames[i], v - prev.by_disp[i]);
        prev.by_disp[i] = v;
    }
    const uint64_t words = peek(st.rewritten_words);
    if (words != prev.rewritten_words) l.kv("words", words - prev.rewritten_words);
    prev.rewritten_words = words;
    if (peek(st.proc_overflow) != 0u) l.kv("procfull", peek(st.proc_overflow));
    if (peek(st.site_overflow) != 0u) l.kv("sitefull", peek(st.site_overflow));
    emit(l.buf);

    uint64_t d_insn[kInsnCount];
    for (uint32_t i = 0; i < kInsnCount; ++i) {
        const uint64_t v = peek(st.by_insn[i]);
        d_insn[i] = v - prev.by_insn[i];
        prev.by_insn[i] = v;
    }
    Line c;
    c.str("[malum:trap] class");
    uint64_t last_v = ~0ULL;
    uint32_t last_i = kInsnCount;
    for (uint32_t k = 0; k < kTopClasses; ++k) {
        if (!next_top(kInsnCount, [&](uint32_t i) { return d_insn[i]; }, last_v, last_i)) break;
        c.kv(kInsnNames[last_i], last_v);
    }
    emit(c.buf);

    auto proc_delta = [&](uint32_t i) -> uint64_t { return peek(st.procs[i].total) - prev.proc_total[i]; };
    Line p;
    p.str("[malum:trap] proc");
    last_v = ~0ULL;
    last_i = kProcSlots;
    for (uint32_t k = 0; k < kTopProcs; ++k) {
        if (!next_top(kProcSlots, proc_delta, last_v, last_i)) break;
        const ProcSlot &slot = st.procs[last_i];
        p.kv(slot.name[0] != '\0' ? slot.name : "?", last_v);
        p.ch('(');
        p.str(top_class(slot));
        p.ch(')');
    }
    emit(p.buf);
    for (uint32_t i = 0; i < kProcSlots; ++i)
        prev.proc_total[i] = peek(st.procs[i].total);

    auto site_delta = [&](uint32_t i) -> uint64_t { return peek(st.sites[i].count) - prev.site_count[i]; };
    last_v = ~0ULL;
    last_i = kSiteSlots;
    for (uint32_t k = 0; k < kTopSites; ++k) {
        if (!next_top(kSiteSlots, site_delta, last_v, last_i)) break;
        const SiteSlot &slot = st.sites[last_i];
        Line s;
        s.str("[malum:trap] site pc=");
        s.hex(peek(slot.pc));
        s.str(" insn=");
        s.hex(slot.insn);
        s.ch(' ');
        s.str(kInsnNames[slot.cls < kInsnCount ? slot.cls : static_cast<uint32_t>(Insn::kOther)]);
        s.ch(' ');
        s.str(kDispNames[slot.disp < kDispCount ? slot.disp : static_cast<uint32_t>(Disp::kUnhandled)]);
        s.kv("n", last_v);
        s.kv("total", peek(slot.count));
        s.ch(' ');
        s.str(slot.name[0] != '\0' ? slot.name : "?");
        emit(s.buf);
    }

    uint32_t used = 0u;
    for (uint32_t i = 0; i < kSiteSlots; ++i)
        used += peek(st.sites[i].pc) != 0u ? 1u : 0u;
    const bool crowded = used >= (kSiteSlots / 4u) * 3u;
    for (uint32_t i = 0; i < kSiteSlots; ++i) {
        SiteSlot &slot = st.sites[i];
        const uint32_t count = peek(slot.count);
        if (crowded && count == prev.site_count[i] && peek(slot.pc) != 0u) {
            /* Free the slot. A trap racing with this can leave a stray count behind for the next owner. */
            __atomic_store_n(&slot.pc, 0ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&slot.count, 0u, __ATOMIC_RELAXED);
            for (uint32_t k = 0; k < kSiteNameLen; ++k)
                slot.name[k] = '\0';
            prev.site_count[i] = 0u;
        } else {
            prev.site_count[i] = count;
        }
    }
    return true;
}

/* Reporting period in seconds from malum_trapstat: 0 or absent = off, 1 = every 10 s, N >= 2 = every N s. */
constexpr uint32_t period_seconds(uint32_t arg) noexcept {
    if (arg == 0u) return 0u;
    if (arg == 1u) return 10u;
    return arg > 3600u ? 3600u : arg;
}

/* Allocate the tables and switch the shim's reporting on if malum_trapstat is set. False when off. */
bool start() noexcept;

/* Publish the shim's policy flags from boot-args (malum_pacrw, fips_mode, malum_flagm_patch) and log them.
 * Must run before userland starts; returns the flags published. */
uint64_t configure_shim() noexcept;

/* Copy what configure_shim() decided to the "TrapShim" property of MalumPi5Status (ioreg -rn MalumPi5Status
 * -w0), where it stays readable after the boot log has scrolled out of the message buffer. Call after
 * status::publish(). False if the property could not be set. */
bool publish_policy() noexcept;

/* One reporting step: log the interval and refresh the ioreg copy. Called by the census thread. */
void tick(uint32_t up_s, uint32_t dt_s) noexcept;

} // namespace malum::trap_census

extern "C" {
/* The two words the shim reads, and the function it calls once start() has filled the pointer in. */
extern malum::trap_census::Abi malum_trap_census_abi;
void malum_trap_census_record(uint64_t pc, uint32_t insn, uint32_t disp, uint32_t detail);
}
