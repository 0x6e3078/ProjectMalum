/*
 * malum_arm64e_el1_shim.c — Pure-EL1 arm64e (PAC/ARMv8.3+) Compatibility Shim for macOS 27.2.1 vma2
 *
 * Runs purely inside XNU at EL1 (HCR_EL2.VM = 0 — ZERO Stage-2 microKVM overhead!).
 * Hooked at sleh_synchronous ESR_EC == 0 (0xfffffe000a0a450c) so syscalls, page faults,
 * interrupts, and all normal ARMv8.2-A instructions incur literally ZERO extra instructions.
 *
 * Tier 1: Rewrite compatible instructions on ordinary writable code pages.
 *   Emulate one instruction per trap on protected or read-only pages.
 * Tier 3 (Fallback): Emulates non-1:1 instructions (LDRAA/LDRAB, LDAPUR/STLUR, etc.) in place
 *   and advances PC += 4.
 */
#include "el0_translate.h"
#include "fcma_emulate.h"

/* thread->translated bit 0 (vma2 26B131): set for Rosetta 2 (x86_64) threads; the EL0 vectors test it too. */
#define VMA2_THREAD_TRANSLATED_OFF 0x120u
static inline int current_thread_translated(void) {
    uint64_t th;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(th));
    return (*(const volatile uint64_t *)(th + VMA2_THREAD_TRANSLATED_OFF) & 1ULL) != 0ULL;
}

/* XNU vma2 (26B131) phystokv @ 0xfffffe000a09e740 */
typedef uint64_t (*phystokv_fn_t)(uint64_t pa);
#ifndef VMA2_PHYSTOKV_VA /* tests/lse2_qemu.c has its own */
#define VMA2_PHYSTOKV_VA 0xfffffe000a09e740ULL
/* gPhysBase and real_phys_size, as phystokv reads them */
#define VMA2_GPHYS_BASE_VA 0xfffffe000796d210ULL
#define VMA2_REAL_PHYS_SIZE_VA 0xfffffe00078a51d0ULL
#endif

/* Raw PAR_EL1 after an EL0 read lookup of va (bit 0 set: the lookup faulted, FST in bits 6:1). */
static inline uint64_t el0_read_par(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile("at s1e0r, %1\n"
                     "isb\n"
                     "mrs %0, par_el1\n"
                     : "=r"(par)
                     : "r"(va)
                     : "memory");
    return par;
}

/* "[EL1-(e) UNHANDLED EL0] pc= insn= pa=" on the UART; EL2 prints the first 24. */
static inline void shim_log_unhandled(uint64_t pc, uint64_t insn, uint64_t pa) {
    register uint64_t r0 __asm__("x0") = 0x77770001ULL;
    register uint64_t r1 __asm__("x1") = pc;
    register uint64_t r2 __asm__("x2") = insn;
    register uint64_t r3 __asm__("x3") = pa;
    __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
}

static inline uint64_t translate_el0_write(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile("at s1e0w, %1\n"
                     "isb\n"
                     "mrs %0, par_el1\n"
                     : "=r"(par)
                     : "r"(va)
                     : "memory");
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

/* The kernel's alias of pa, or 0. phystokv panics for anything that is not RAM, and programs can map such memory: a
 * graphics card's registers or VRAM, for example. */
static __attribute__((noinline)) uint64_t call_phystokv(uint64_t pa) {
    const uint64_t base = *(const volatile uint64_t *)VMA2_GPHYS_BASE_VA;
    if (pa - base >= *(const volatile uint64_t *)VMA2_REAL_PHYS_SIZE_VA) return 0ULL;
    phystokv_fn_t fn = (phystokv_fn_t)VMA2_PHYSTOKV_VA;
    return fn(pa);
}

/* AT S1E0R / S1E0W probe. Returns raw PAR_EL1 (bit 0 set = translation failed). */
static inline uint64_t at_el0(uint64_t va, int write) {
    uint64_t par = 1;
    if (write) {
        __asm__ volatile("at s1e0w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    } else {
        __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    }
    return par;
}

/* Turn a failed EL0 access into the data abort the hardware would have raised, so XNU's
 * normal user-abort path runs vm_fault (demand paging, COW) or delivers SIGSEGV/SIGBUS.
 * After a successful fault the instruction re-executes, traps again and is emulated. */
static int raise_el0_dabt(arm_saved_state64_t *ss, uint64_t va, uint64_t par, uint32_t wnr) {
    uint32_t fsc = (uint32_t)((par >> 1) & 0x3fu); /* PAR_EL1.FST == ESR DFSC encoding */
    ss->far = va;
    ss->esr = (0x24u << 26) | (1u << 25) | ((wnr & 1u) << 6) | fsc; /* EC=DABT_EL0, IL=1 */
    return SHIM_DATA_ABORT;
}

#include "lse2_emulate.h"

/* Resolve n bytes at EL0 va (may span two pages) to kernel direct-map aliases.
 * kva[0] covers the first chunk (len0 bytes), kva[1] the rest. Returns 0 on success,
 * SHIM_DATA_ABORT after filling ss->esr/far, or SHIM_UNHANDLED (SIGILL) if it is not RAM. */
static int el0_resolve(arm_saved_state64_t *ss, uint64_t va, uint32_t n, int write, uint64_t kva[2],
                       uint32_t *len0) {
    uint32_t first = 0x1000u - (uint32_t)(va & 0xfffULL);
    if (first > n) first = n;
    *len0 = first;
    kva[1] = 0ULL;
    for (uint32_t part = 0; part < 2u; ++part) {
        if (part == 1u && first == n) break;
        uint64_t a = (part == 0u) ? va : (va + first);
        uint64_t par = at_el0(a, write);
        if (par & 1ULL) return raise_el0_dabt(ss, a, par, write ? 1u : 0u);
        uint64_t k = call_phystokv((par & 0x0000fffffffff000ULL) | (a & 0xfffULL));
        if (k == 0ULL) return SHIM_UNHANDLED;
        kva[part] = k;
    }
    return 0;
}

/* Load n (1/2/4/8) bytes little-endian from EL0. Naturally aligned accesses use a single
 * load (single-copy atomic); unaligned ones go byte by byte and may cross a page. */
static int el0_load(arm_saved_state64_t *ss, uint64_t va, uint32_t n, uint64_t *out) {
    uint64_t kva[2];
    uint32_t len0 = 0;
    int rc = el0_resolve(ss, va, n, 0, kva, &len0);
    if (rc != 0) return rc;
    if ((va & (uint64_t)(n - 1u)) == 0ULL) {
        if (n == 1u)
            *out = *(const volatile uint8_t *)kva[0];
        else if (n == 2u)
            *out = *(const volatile uint16_t *)kva[0];
        else if (n == 4u)
            *out = *(const volatile uint32_t *)kva[0];
        else
            *out = *(const volatile uint64_t *)kva[0];
        return 0;
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const volatile uint8_t *p = (i < len0) ? (const volatile uint8_t *)(kva[0] + i)
                                               : (const volatile uint8_t *)(kva[1] + (i - len0));
        v |= (uint64_t)*p << (8u * i);
    }
    *out = v;
    return 0;
}

/* Store n (1/2/4/8) bytes to EL0. Both pages are translated before anything is written. */
static int el0_store(arm_saved_state64_t *ss, uint64_t va, uint32_t n, uint64_t v) {
    uint64_t kva[2];
    uint32_t len0 = 0;
    int rc = el0_resolve(ss, va, n, 1, kva, &len0);
    if (rc != 0) return rc;
    if ((va & (uint64_t)(n - 1u)) == 0ULL) {
        if (n == 1u)
            *(volatile uint8_t *)kva[0] = (uint8_t)v;
        else if (n == 2u)
            *(volatile uint16_t *)kva[0] = (uint16_t)v;
        else if (n == 4u)
            *(volatile uint32_t *)kva[0] = (uint32_t)v;
        else
            *(volatile uint64_t *)kva[0] = v;
        return 0;
    }
    for (uint32_t i = 0; i < n; ++i) {
        volatile uint8_t *p =
            (i < len0) ? (volatile uint8_t *)(kva[0] + i) : (volatile uint8_t *)(kva[1] + (i - len0));
        *p = (uint8_t)(v >> (8u * i));
    }
    return 0;
}

/* Trap census (boot-arg malum_trapstat=1, drivers/bcm2712/trap_census.cpp).
 *
 * The shim has no data of its own, so the switch lives in the kext: the first two words of the kext's RW
 * region are {magic, record function}. The magic is only there when the kext is injected (otherwise the
 * address still holds FairPlayIOKit's data) and the pointer stays null until the kext enables the census.
 * When it is off this costs two loads and a compare per trap, next to the thousand or so cycles the trap
 * itself takes. The values below are mirrored in core/kext/build_malum_kext.py (KEXT_RW_VA, KEXT_RX_VA,
 * KEXT_RX_MAX) and core/kext/trap_census.hpp (kAbiMagic, kFlagCorecryptoRw, Disp);
 * tests/test_trap_census.py compares them.
 *
 * The third word holds policy flags the kext sets from boot-args before userland starts.
 * TRAP_ABI_FLAG_CORECRYPTO_RW: rewrite libcorecrypto's pages too. Set only when fips_mode makes
 * cc_fips_test skip the HMAC over corecrypto's __text (or malum_pacrw=2 says the check is gone); without
 * it those 36 pages stay pristine and every PAC instruction in them is emulated.
 * TRAP_ABI_FLAG_FLAGM_FAST and TRAP_ABI_FLAG_FLAGM_NOP: malum_flagm_patch bits 1 and 2. FAST is read only by
 * flagm_fast.S in the EL0 vector; NOP makes flagm_site_rewrite() below replace dead FlagM instructions. The
 * fourth word is then the kept-site table, TRAP_ABI_FLAGM_KEPT_SLOTS words that both of them read. Bit 4 has no flag: with it
 * the sixth word (TRAP_ABI_FRINT) points to jit_code::replace_frint(), which frint_replaced() below calls for a FRINT32Z, and
 * which has its kept sites in the same table.
 * Bits 15:8 (TRAP_ABI_ROSETTA_CPU_MASK): malum_rosetta_cpu + 1, the CPU bind_translated_thread() uses; 0 leaves
 * TRANSLATED_CPU.
 *
 * Byte 64 is the interrupt relay switch: malum_el2.c writes 1 when no CPU uses the relay, so sleh_irq can skip
 * the acknowledge call. Bytes 128 up are one interrupt counter per CPU, written by the shim. */
#ifndef TRAP_ABI_VA /* tests/early_irq_qemu.c has its own */
#define TRAP_ABI_VA 0xfffffe000ad1e000ULL
#endif
#define TRAP_ABI_T1_LOGS 4u /* word index: EL1 gate for MALUM_HVC_EL0_TIER1 (cap 12) */
#define TRAP_ABI_FRINT 5u   /* word index: jit_code::replace_frint(), or null */
#define TRAP_ABI_NO_RELAY 8u /* word index */
#define TRAP_ABI_IRQS 16u
#define TRAP_ABI_IRQ_CPUS 4u
#define TRAP_ABI_IRQ_STRIDE 8u               /* 64-byte cache line per CPU */
#define TRAP_ABI_MAGIC 0x32534e4350415254ULL /* "TRAPCNS2" */
#define TRAP_ABI_FLAG_CORECRYPTO_RW 1ULL
#define TRAP_ABI_FLAG_FLAGM_FAST 2ULL
#define TRAP_ABI_FLAG_FLAGM_NOP 4ULL
#define TRAP_ABI_FLAGM_KEPT_SLOTS 16384u
#define TRAP_ABI_ROSETTA_CPU_SHIFT 8u
#define TRAP_ABI_ROSETTA_CPU_MASK 0xff00ULL
#ifndef TRAP_KEXT_RX_VA /* tests/lse2_qemu.c has its own */
#define TRAP_KEXT_RX_VA 0xfffffe0008d88000ULL
#define TRAP_KEXT_RX_MAX 0x6f000ULL
#endif

#define CENSUS_PAGE_REWRITE 0u /* Tier 1: whole page rewritten */
#define CENSUS_WORD_REWRITE 1u /* one word rewritten: Tier 1 on an execute-only page, or a dead FlagM */
#define CENSUS_EMUL_TIER1 2u   /* Tier 1 instruction emulated: the page may not be written */
#define CENSUS_EMUL_TIER3 3u   /* emulated on every execution */
#define CENSUS_RETRY 4u        /* already rewritten by another core */
#define CENSUS_REFETCH 5u      /* page gone at lookup; re-executed */
#define CENSUS_DATA_ABORT 6u   /* emulated access faulted */
#define CENSUS_UNHANDLED 7u    /* SIGILL */
#define CENSUS_NO_READ 8u      /* instruction unreadable; SIGILL */

/* What happened to one trap. insn is only meaningful once disp has left CENSUS_NO_READ / CENSUS_REFETCH. */
struct shim_note {
    uint32_t insn;
    uint32_t disp;
    uint32_t detail; /* CENSUS_PAGE_REWRITE: words replaced */
};

typedef void (*trap_census_fn_t)(uint64_t pc, uint32_t insn, uint32_t disp, uint32_t detail);
typedef _Bool (*frint_fn_t)(uint64_t pc, uint64_t pa, uint64_t kva);

/* The kext's function that word `index` of the ABI points to, or 0. */
static __attribute__((noinline)) uint64_t kext_function(uint32_t index) {
    const volatile uint64_t *abi = (const volatile uint64_t *)TRAP_ABI_VA;
    if (abi[0] != TRAP_ABI_MAGIC) return 0;
    const uint64_t fn = abi[index];
    return fn - TRAP_KEXT_RX_VA < TRAP_KEXT_RX_MAX ? fn : 0ULL; /* null, or not kext code */
}

static inline void census_record(uint64_t pc, const struct shim_note *note, int rc) {
    const uint64_t fn = kext_function(1u);
    if (fn == 0ULL) return;
    uint32_t disp = note->disp;
    if (rc == SHIM_DATA_ABORT)
        disp = CENSUS_DATA_ABORT;
    else if (rc != SHIM_HANDLED && disp != CENSUS_NO_READ)
        disp = CENSUS_UNHANDLED;
    ((trap_census_fn_t)fn)(pc, note->insn, disp, note->detail);
}

/* Policy flags from the kext, or 0 when no kext with this ABI is injected. */
static inline uint64_t abi_flags(void) {
    const volatile uint64_t *abi = (const volatile uint64_t *)TRAP_ABI_VA;
    return abi[0] == TRAP_ABI_MAGIC ? abi[2] : 0ULL;
}

/* Has the kext put another instruction in the place of the FRINT32Z at pc? Not for x86 programs: their code is never replaced. */
static __attribute__((noinline, cold)) int frint_replaced(uint64_t pc, uint64_t pa, uint64_t kva) {
    const uint64_t fn = current_thread_translated() ? 0ULL : kext_function(TRAP_ABI_FRINT);
    return fn != 0ULL && ((frint_fn_t)fn)(pc, pa, kva);
}

/* FEAT_FlagM sites (malum_flagm_patch=2, TRAP_ABI_FLAG_FLAGM_NOP).
 *
 * Rosetta 2 follows most flag-setting x86 instructions with a CFINV (or RMIF / SETF8 / SETF16 / AXFLAG /
 * XAFLAG) whose result is usually overwritten before anything reads it. flagm_sites.h decides that from the
 * code page; such a site is replaced by a NOP through the direct map, like a Tier 1 word rewrite, and never
 * traps again. The rewrite is a property of the code, not of the process, so it is also right for the other
 * processes that map the same page (the x86 shared cache's AOT pages are shared by every x86 process). The
 * direct-map write leaves the page clean: if it is evicted, the original comes back from the file and the
 * site is rewritten again on its next trap.
 *
 * Sites the analysis keeps are recorded by physical address in the kext's kept table, so they are analysed
 * once; flagm_fast.S emulates them in the EL0 vector after a hit there. A stale entry (the page was reused)
 * only means a site is emulated instead of rewritten. Pages EL0 can write (a JIT's RWX region) are never
 * rewritten: their code can change after the analysis. FS_OPT_CALLS assumes no flag is passed across a call
 * or return (x86-64 psABI and AAPCS64); see flagm_sites.h. */
#include "flagm_sites.h"

/* Every core fetches the word at kva anew. By the kernel's address, not the program's: another thread can unmap that at
 * any time, and IC IVAU of an unmapped address is a fault, at EL1 the end of the kernel. It reaches every mapping of the
 * page all the same, as the A76's instruction cache is physically tagged and indexed (CTR_EL0.L1Ip). */
static __attribute__((noinline)) void flush_code_word(uint64_t kva) {
    __asm__ volatile("dc cvau, %0\ndsb ish\nic ivau, %0\ndsb ish\nisb" ::"r"(kva) : "memory");
}

static inline uint32_t flagm_kept_slot(uint64_t pa) {
    return (uint32_t)((pa >> 2) ^ (pa >> 16)) & (TRAP_ABI_FLAGM_KEPT_SLOTS - 1u);
}

/* After the FlagM instruction w at user pc (physical pa, direct-map kva) was emulated: replace it by a NOP
 * if its flags are dead, else remember it as kept. Returns 1 if the word was rewritten. */
static int flagm_site_rewrite(uint64_t pc, uint64_t pa, uint64_t kva, uint32_t w) {
    const volatile uint64_t *abi = (const volatile uint64_t *)TRAP_ABI_VA;
    volatile uint64_t *kept = (volatile uint64_t *)abi[3];
    if (kept == 0) return 0;
    volatile uint64_t *slot = &kept[flagm_kept_slot(pa)];
    if (*slot == (pa | 1ULL)) return 0;
    /* Translated code only (a native app's page is signed), and not writable by EL0. */
    int ok = current_thread_translated() && (at_el0(pc, 1) & 1ULL) != 0ULL;
    if (ok)
        ok = flagm_site_nop((const volatile uint32_t *)(kva & ~0x3fffULL), 0x1000u,
                            (uint32_t)(kva & 0x3fffULL) >> 2, FS_OPT_CALLS, 0);
    if (ok) {
        uint64_t par_w = 1;
        __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva) : "memory");
        ok = (par_w & 1ULL) == 0ULL;
    }
    if (!ok) {
        *slot = pa | 1ULL;
        return 0;
    }
    /* Only if the word is still the one that was analysed: another core or the page's owner may have
     * changed it since. */
    uint32_t old = w;
    __asm__ volatile("cas %w0, %w2, [%1]" : "+r"(old) : "r"(kva), "r"(FS_INSN_NOP) : "memory");
    if (old != w) return 0;
    flush_code_word(kva);
    return 1;
}

/* Replace the LDRAA/LDRAB w that trapped at user pc (direct-map kva) by its plain load, if it has one and is known to be an
 * instruction (ldraa_in_library()). libc++abi's dynamic_cast has one for every class it looks at, and a trap costs a
 * thousand times the load. As for Tier 1, no page that EL0 can write is touched, and corecrypto only without its self-test.
 * Returns 1 when the instruction can be executed again. */
static int ldraa_site_rewrite(uint64_t pc, uint64_t kva, uint32_t w, struct shim_note *note) {
    uint32_t plain, old = w;
    uint64_t par_w = 1;
    if ((kva & 0x3fffULL) == 0ULL || !ldraa_in_library(pc, *(const volatile uint32_t *)(kva - 4ULL), w) ||
        !ldraa_plain(w, &plain) || (at_el0(pc, 1) & 1ULL) == 0ULL)
        return 0;
    __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva) : "memory");
    if (par_w & 1ULL) return 0;
    if ((abi_flags() & TRAP_ABI_FLAG_CORECRYPTO_RW) == 0ULL &&
        corecrypto_page((const volatile uint32_t *)(kva & ~0x3fffULL)))
        return 0;
    /* Another core may have been faster: then execute what is there now. */
    __asm__ volatile("cas %w0, %w2, [%1]" : "+r"(old) : "r"(kva), "r"(plain) : "memory");
    flush_code_word(kva);
    note->disp = old == w ? CENSUS_WORD_REWRITE : CENSUS_RETRY;
    return 1;
}

static void flush_code_page(uint64_t kva_page, uint64_t uva_page) {
    /* Clean D-cache by VA to PoU for the kernel alias, invalidate I-cache for the user VA */
    for (uint64_t off = 0; off < 0x4000ULL; off += 64ULL) {
        uint64_t ka = kva_page + off;
        __asm__ volatile("dc cvau, %0" ::"r"(ka) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    /* Invalidate I-cache globally (PoU, inner shareable) so every core & alias sees new insns */
    __asm__ volatile("ic ialluis\ndsb ish\nisb" ::: "memory");
    (void)uva_page;
}

/* Rewrite or emulate the instruction at pc. Returns a SHIM_* code and notes what was done for the census. */
static int shim_translate(arm_saved_state64_t *ss, uint64_t pc, struct shim_note *note) {
    /* Look the word up as EL1. EL1 can read every page EL0 can execute (AT S1E1R ignores PAN), including
     * execute-only ones: JavaScriptCore maps its JIT region --x, and its code is full of RETAB/PACIBSP and
     * FRINT32Z. Whether EL0 can read the page only matters for Tier 1 rewrites and is checked there, so the
     * steady-state JIT traps cost one lookup instead of a failed EL0 lookup plus this one. */
    uint64_t par = 1;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(pc) : "memory");
    if (par & 1ULL) {
        /* The fetch that trapped succeeded, so the page was mapped then. Another core can unmap it
         * or clear its access flag (page aging under memory pressure) before this lookup. Re-execute:
         * the fetch faults the page back in and traps here again. PAR_EL1.FST[6:1]: 0b0001xx
         * translation, 0b0010xx access flag, 0b0011xx permission. Logged as insn=0xdead00<FST>. */
        uint32_t fst = (uint32_t)(par >> 1) & 0x3fu;
        shim_log_unhandled(pc, 0xdead0000u | fst, par);
        if ((fst >> 2) == 1u || (fst >> 2) == 2u) {
            note->disp = CENSUS_REFETCH;
            return 0;
        }
        return 1;
    }
    uint64_t pa = (par & 0x0000fffffffff000ULL) | (pc & 0xfffULL);

    uint64_t kva = call_phystokv(pa);
    if (kva == 0ULL) {
        shim_log_unhandled(pc, 0xdead0100u, pa);
        return 1;
    }

    uint32_t w = *(volatile uint32_t *)kva;
    uint32_t repl = 0;
    note->insn = w;

    /* FEAT_FRINTTS / FEAT_JSCVT first (el0_translate.h): emulated on every execution, the largest
     * steady-state trap source, and disjoint from every encoding below. */
    note->disp = CENSUS_EMUL_TIER3;
    if (fp_fast_emulate(ss, w) == SHIM_HANDLED) {
        /* FRINT32Z Dd, Dn: the kext may put a SCVTF there that does as well (core/kext/frint_site.h). */
        if ((w & 0xfffffc00u) == 0x1e684000u && frint_replaced(pc, pa, kva)) note->disp = CENSUS_WORD_REWRITE;
        return SHIM_HANDLED;
    }
    const uint32_t cpsr_before = ss->cpsr;
    if (flagm_emulate(ss, w)) { /* CFINV RMIF SETF8/16 AXFLAG XAFLAG (Rosetta 2) */
        /* x86 PF after ucomisd: V keeps "unordered" for the patched translator (nep_emulate.h). */
        if (w == NEP_AXFLAG && current_thread_translated()) nep_axflag_keep_unordered(ss, cpsr_before);
        if ((abi_flags() & TRAP_ABI_FLAG_FLAGM_NOP) != 0ULL && flagm_site_rewrite(pc, pa, kva, w))
            note->disp = CENSUS_WORD_REWRITE;
        return SHIM_HANDLED;
    }
    /* Apple's AFPCR_EL0, which translated x86_64 code reads and writes to follow MXCSR (nep_emulate.h). */
    const uint32_t next = (pc & 0xfffULL) != 0xffcULL ? *(volatile uint32_t *)(kva + 4ULL) : 0u;
    if (nep_afpcr(ss, w, next) == SHIM_HANDLED) return SHIM_HANDLED;
    /* Scalar FP instructions a patched Rosetta translator marked (nep_emulate.h). The markers are
     * UNALLOCATED encodings; native code that executes one still gets SIGILL. */
    if (current_thread_translated() && nep_emulate(ss, w) == SHIM_HANDLED) return SHIM_HANDLED;
    note->disp = CENSUS_UNHANDLED;

    /* === TIER 1: 1-to-1 in-place rewrite of the entire 16 KiB code page === */
    if (tier1_rewrite_word(w, &repl)) {
        /* A permission fault on the EL0 lookup means code the thread can execute but not read: an
         * execute-only page. Any other failure means the page went away after the EL1 lookup:
         * re-execute, as above. */
        int xo = 0;
        uint64_t par0 = el0_read_par(pc);
        if (par0 & 1ULL) {
            if (((uint32_t)(par0 >> 3) & 0xfu) != 3u) {
                note->disp = CENSUS_REFETCH;
                return 0;
            }
            xo = 1;
        }
        if (xo) {
            /* Execute-only (JIT) page: rewrite only the word that trapped. It was just executed, so it
             * is an instruction; the rest of the page can hold literal pools that merely look like one. */
            uint64_t par_w = 1;
            __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva) : "memory");
            if (par_w & 1ULL) {
                if (repl == 0xd5033fdfu) __asm__ volatile("isb" ::: "memory");
                note->disp = CENSUS_EMUL_TIER1;
                return tier1_emulate(ss, repl);
            }
            *(volatile uint32_t *)kva = repl;
            flush_code_word(kva);
            note->disp = CENSUS_WORD_REWRITE;
            return 0;
        }
        /* Verify kernel direct map is writable before modifying */
        uint64_t kva_page = kva & ~0x3fffULL;
        uint64_t par_w = 1;
        __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva_page) : "memory");
        int cnt = ((par_w & 1ULL) || tier1_keep_page((volatile uint32_t *)kva_page, repl))
                      ? -1
                      : tier1_rewrite_page((volatile uint32_t *)kva_page,
                                           (abi_flags() & TRAP_ABI_FLAG_CORECRYPTO_RW) != 0ULL);
        if (cnt < 0) {
            if (repl == 0xd5033fdfu) __asm__ volatile("isb" ::: "memory");
            note->disp = CENSUS_EMUL_TIER1;
            return tier1_emulate(ss, repl);
        }
        flush_code_page(kva_page, pc & ~0x3fffULL);
        note->disp = CENSUS_PAGE_REWRITE;
        note->detail = (uint32_t)cnt;
        /* Optional boot trace of first 12 translated EL0 pages (gated in EL1 to avoid uncached EL2 exits) */
        volatile uint64_t *abi = (volatile uint64_t *)TRAP_ABI_VA;
        const int have_abi = abi[0] == TRAP_ABI_MAGIC;
        if (!have_abi || __atomic_load_n(&abi[TRAP_ABI_T1_LOGS], __ATOMIC_RELAXED) < 12ULL) {
            if (have_abi) __atomic_fetch_add(&abi[TRAP_ABI_T1_LOGS], 1ULL, __ATOMIC_RELAXED);
            register uint64_t r0 __asm__("x0") = 0x77770002ULL;
            register uint64_t r1 __asm__("x1") = pc;
            register uint64_t r2 __asm__("x2") = (uint64_t)w;
            register uint64_t r3 __asm__("x3") = (uint64_t)cnt;
            __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
        }
        /* Re-execute PC directly as native ARMv8.2-A! */
        return 0;
    }

    /* === TIER 3: Non-1:1 ARMv8.3/8.4 instructions === */
    note->disp = CENSUS_EMUL_TIER3;

    /* 1. LDRAA / LDRAB: 1111_1000_0M1S_iiii_iiii_iW10_nnnn_tttt
     *    mask = 0xff200400, match = 0xf8200400. Pointer authentication is not checked
     *    (Cortex-A76 has no FEAT_PAuth); the PAC field is stripped and the load is done. */
    if ((w & 0xff200400u) == 0xf8200400u) {
        if (ldraa_site_rewrite(pc, kva, w, note)) return 0;
        uint32_t rt = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t wb = (w >> 11) & 1u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        uint32_t sbit = (w >> 22) & 1u;
        int64_t simm = (int64_t)((sbit << 9) | imm9);
        if (sbit) simm |= ~0x3ffLL;
        uint64_t base = get_reg_sp(ss, rn);
        /* Strip PAC signature bits from user pointer (bit 55 == 0 -> 48-bit VA) */
        if ((base & (1ULL << 55)) == 0ULL) base &= 0x0000ffffffffffffULL;
        uint64_t addr = base + (uint64_t)(simm * 8LL);
        uint64_t val = 0;
        int rc = el0_load(ss, addr, 8u, &val);
        if (rc != 0) return rc;
        set_reg(ss, rt, val);
        if (wb) set_reg_sp(ss, rn, addr);
        ss->pc = pc + 4ULL;
        return SHIM_HANDLED;
    }

    /* (FEAT_JSCVT FJCVTZS and FEAT_FRINTTS are handled before Tier 1, by fp_fast_emulate.) */

    /* 2. FEAT_LRCPC2: LDAPUR* / STLUR* (8/16/32/64-bit, unscaled signed imm9)
     *    Encoding: ss_011001_oo_0_iiiiiiiii_00_nnnnn_ttttt, mask 0x3f200c00, match 0x19000000.
     *    Release/acquire ordering is provided by DMB ISH before the store / after the load. */
    if ((w & 0x3f200c00u) == 0x19000000u) {
        uint32_t sz = (w >> 30) & 3u;
        uint32_t opc = (w >> 22) & 3u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        int64_t simm = (imm9 & 0x100u) ? (int64_t)(imm9 | ~0x1ffULL) : (int64_t)imm9;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t rt = w & 31u;
        uint64_t addr = get_reg_sp(ss, rn) + (uint64_t)simm;
        uint32_t nbytes = 1u << sz;
        /* Unallocated: LDAPURSW-style opc=3 at 32 bits, sign-extending opc>=2 at 64 bits. */
        if ((sz == 2u && opc == 3u) || (sz == 3u && opc >= 2u)) return SHIM_UNHANDLED;
        /* Unaligned: lse2_emulate.h needs interrupts on, so pass it on as the alignment fault that LDAR or STLR would
         * raise. Inside 16 bytes it is atomic on an Apple chip, across them XNU sends SIGBUS. Threads of Rosetta go on
         * byte by byte: XNU's helper for them doesn't know these instructions, and would end the program. */
        int pass_on = !current_thread_translated() &&
                      (lse2_inside(addr & ~(0xffULL << 56), nbytes) || lse2_across(addr, nbytes));
        if (!pass_on && (addr & (nbytes - 1u)) == 0ULL) {
            /* RAM that the program has mapped uncached or write-combined, a graphics buffer for example. The kernel's
             * alias of it is cached: a store would stay in the cache, and later go over what the device wrote. So it
             * goes the same way, to be done at the program's own address. */
            const uint64_t par = at_el0(addr, opc == 0u);
            pass_on = (par & 1ULL) == 0ULL && !lse2_usable(par) &&
                      call_phystokv(par & 0x0000fffffffff000ULL) != 0ULL;
        }
        if (pass_on) {
            ss->far = addr;
            ss->esr = (0x24u << 26) | (1u << 25) | ((opc == 0u ? 1u : 0u) << 6) | 0x21u;
            return SHIM_DATA_ABORT;
        }
        if (opc == 0u) {
            /* STLUR */
            __asm__ volatile("dmb ish" ::: "memory");
            int rc = el0_store(ss, addr, nbytes, get_reg(ss, rt));
            if (rc != 0) return rc;
            __asm__ volatile("dmb ish" ::: "memory");
            ss->pc = pc + 4ULL;
            return SHIM_HANDLED;
        }
        /* LDAPUR / LDAPURS*: opc=1 zero-extend, opc=2 sign-extend to 64, opc=3 sign-extend to 32 */
        uint64_t raw = 0;
        int rc = el0_load(ss, addr, nbytes, &raw);
        if (rc != 0) return rc;
        uint64_t v = raw;
        if (opc != 1u && sz < 3u) {
            uint32_t bitsz = 8u * nbytes;
            int64_t sx = (int64_t)(raw << (64u - bitsz)) >> (64u - bitsz);
            v = (opc == 2u) ? (uint64_t)sx : (uint64_t)(uint32_t)sx;
        }
        __asm__ volatile("dmb ish" ::: "memory");
        set_reg(ss, rt, v);
        ss->pc = pc + 4ULL;
        return SHIM_HANDLED;
    }

    /* 3. FEAT_SHA3 and FEAT_SHA512 on the saved NEON context (el0_translate.h). SHA-512 goes on up to the end
     *    of the 4 KiB that kva is known to map. */
    if ((w & 0xff000000u) == 0xce000000u) {
        if (sha3_emulate(ss, w) == SHIM_HANDLED) return SHIM_HANDLED;
        const uint32_t words = (uint32_t)(0x1000ULL - (pc & 0xfffULL)) / 4u;
        if (sha512_run_emulate(ss, (const volatile uint32_t *)kva, words) == SHIM_HANDLED)
            return SHIM_HANDLED;
    }

    /* 4. FEAT_FCMA and FEAT_FHM (fcma_emulate.h), with the ones that follow in the same 4 KiB. All of them have
     *    bits 28:25 = 0111. */
    if ((w & 0x9e000000u) == 0x0e000000u) {
        const uint32_t words = (uint32_t)(0x1000ULL - (pc & 0xfffULL)) / 4u;
        if (fcma_run_emulate(ss, (const volatile uint32_t *)kva, words) == SHIM_HANDLED) return SHIM_HANDLED;
    }

    /* SMP race guard: another core may have just finished Tier-1 page rewriting
     * between this core's instruction fetch (which trapped on PAC/BTI/ECV) and
     * our load of *kva here. If *kva is now a rewritten ARMv8.2 instruction,
     * invalidate I-cache and cleanly retry ss->pc instead of raising SIGILL!
     * SCVTF Dd, Wn is there from frint_fn_t; no processor traps on it otherwise.
     * The last two are LDR and LDUR of an X register, which ldraa_plain() makes. */
    if ((w & 0xfffffc00u) == 0x1e620000u || w == 0xd503201fu || w == 0xd65f03c0u || w == 0xd5033fdfu ||
        (w & 0xfffffc1fu) == 0xd63f0000u || (w & 0xfffffc1fu) == 0xd61f0000u ||
        (w & 0xffffffe0u) == 0xaa1f03e0u || (w & 0xffffffe0u) == 0xd53be040u ||
        (w & 0xffffffe0u) == 0xd53be020u || (w & 0xffc00000u) == 0xf9400000u ||
        (w & 0xffe00000u) == 0xf8400000u) {
        flush_code_word(kva);
        note->disp = CENSUS_RETRY;
        return 0;
    }

    /* Unhandled EL0 EC=0 opcode: log first 16 via HVC before normal SIGILL */
    {
        register uint64_t r0 __asm__("x0") = 0x77770001ULL;
        register uint64_t r1 __asm__("x1") = pc;
        register uint64_t r2 __asm__("x2") = (uint64_t)w;
        register uint64_t r3 __asm__("x3") = pa;
        __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
    }
    return 1;
}

/*
 * x86_64 (Rosetta 2) threads all run on one CPU.
 *
 * Rosetta's translated code assumes the x86 memory model (TSO), which Apple cores provide in hardware and the
 * A76 does not: on four cores a translated message-passing litmus test sees forbidden orderings. Threads that
 * never run at the same time cannot observe each other's reordering, so every translated thread is bound to
 * the same CPU. Translated code traps here within microseconds of starting (CFINV/RMIF follow nearly every
 * flag-setting x86 instruction), so the first trap binds the thread; native threads only pay one load.
 *
 * thread_bind() binds the current thread; AST_URGENT|AST_PREEMPT makes ast_taken_user block it on the way
 * back to EL0, and thread_select/thread_setrun then put it on the bound CPU before it runs another x86
 * instruction. (AST_PREEMPT alone goes through csw_check, which would keep it here.)
 * Offsets and addresses are vma2 26B131: thread_bind, thread->bound_processor, the translated flag tested by
 * the EL0 vectors, machine.CpuDatap, cpu_data.cpu_pending_ast and the packed CPU number.
 *
 * The CPU is TRANSLATED_CPU unless the boot-arg malum_rosetta_cpu names another (the kext passes it in the
 * ABI flags). Machines that route a device's interrupt to CPU 3 can move x86 work off it. The kext caps it
 * at the last CPU that exists: cpu_to_processor() does not check its index, and past the real CPUs
 * CpuDataEntries can hold junk, so walking down from 63 on the Pi bound threads to a bad processor.
 */
#define VMA2_THREAD_BIND_VA 0xfffffe0009f5fa5cULL
#define VMA2_CPU_TO_PROCESSOR_VA 0xfffffe000a09b8d8ULL
#define VMA2_THREAD_BOUND_PROCESSOR_OFF 0x270u
#define VMA2_THREAD_CPU_NUMBER_OFF 0x190u
#define VMA2_THREAD_CPUDATAP_OFF 0x198u
#define VMA2_CPU_PENDING_AST_OFF 0x4cu
#define VMA2_AST_PREEMPT_URGENT 0x5u
#define TRANSLATED_CPU 3 /* default; highest CPU present at or below this one; CPU 0 takes most interrupts */

typedef uint64_t (*thread_bind_fn_t)(uint64_t processor);
typedef uint64_t (*cpu_to_processor_fn_t)(int cpu);

static void bind_translated_thread(void) {
    uint64_t th;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(th));
    if ((*(const volatile uint64_t *)(th + VMA2_THREAD_TRANSLATED_OFF) & 1ULL) == 0ULL) return;
    if (*(const volatile uint64_t *)(th + VMA2_THREAD_BOUND_PROCESSOR_OFF) != 0ULL) return;

    uint64_t proc = 0;
    const uint64_t pick = (abi_flags() & TRAP_ABI_ROSETTA_CPU_MASK) >> TRAP_ABI_ROSETTA_CPU_SHIFT;
    int cpu = pick != 0ULL ? (int)pick - 1 : TRANSLATED_CPU;
    for (; cpu >= 0; cpu--) {
        proc = ((cpu_to_processor_fn_t)VMA2_CPU_TO_PROCESSOR_VA)(cpu);
        if (proc != 0ULL) break;
    }
    if (proc == 0ULL) return;
    (void)((thread_bind_fn_t)VMA2_THREAD_BIND_VA)(proc);

    uint64_t daif;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #2" : "=r"(daif)::"memory");
    if ((int)*(const volatile uint16_t *)(th + VMA2_THREAD_CPU_NUMBER_OFF) != cpu) {
        uint64_t cdp = *(const volatile uint64_t *)(th + VMA2_THREAD_CPUDATAP_OFF);
        *(volatile uint32_t *)(cdp + VMA2_CPU_PENDING_AST_OFF) |= VMA2_AST_PREEMPT_URGENT;
    }
    __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
}

/*
 * Entry point placed at 0xfffffe000a864100 in __TEXT_EXEC trailing space.
 * Returns 0 if handled (sleh_synchronous returns immediately to EL0),
 * returns 1 if not handled (fall through to normal XNU SIGILL).
 */
__attribute__((section(".text.entry"))) int malum_arm64e_el1_shim(arm_saved_state64_t *ss, uint32_t esr) {
    (void)esr;
    /* Only handle 64-bit EL0 (flavor == 0x15 / ARM_SAVED_STATE64 and CPSR.M[3:0] == 0) */
    if (ss->flavor != 0x15u) return 1;
    if ((ss->cpsr & 0xfu) != 0u) return 1;

    uint64_t pc = ss->pc;
    if ((pc & 3ULL) != 0ULL) return 1;

    bind_translated_thread();

    struct shim_note note = {0u, CENSUS_NO_READ, 0u};
    int rc = shim_translate(ss, pc, &note);
    census_record(pc, &note, rc);
    return rc;
}

/* flagm_fast.S calls this from the EL0 vector for FJCVTZS, FRINT<32|64><Z|X> and Rosetta's estimate markers, with
 * v holding the live Vn (see fp_vector_regs). Integer-only like the rest of the shim, so it leaves the live V registers alone. */
uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr);
uint32_t flagm_fp_regs(uint32_t w, uint64_t v[2], uint32_t fpcr) {
    return fp_vector_regs(w, v, fpcr);
}

/*
 * Universal GICv2 / GICv3 helpers for pe_fiq.c and sleh_fiq (Raspberry Pi 5 GIC-400 + Orange Pi GICv3!)
 * XNU globals populated by pe_fiq_init:
 *   g_gicd_va @ 0xfffffe000ac7d8f8 (reg[0])
 *   g_gicc_va @ 0xfffffe000ac7d900 (reg[1] = GICC on GICv2, GICR on GICv3)
 */
#ifndef VMA2_GICD_VA_PTR /* tests/early_irq_qemu.c has its own */
#define VMA2_GICD_VA_PTR 0xfffffe000ac7d8f8ULL
#define VMA2_GICC_VA_PTR 0xfffffe000ac7d900ULL
#define VMA2_RTCLOCK_INTR 0xfffffe000a0b17e4ULL
#define VMA2_G_INT_CTRL 0xfffffe000ac7d8d0ULL
#endif
/* Both groups on, FIQEn off, firmware's bypass-disable bits 5 and 6 kept. */
#define GICC_CTLR_ON(gicc) (((gicc)[0] & 0x60u) | 7u)

static inline void hvc_crumb(uint64_t id, uint64_t a0, uint64_t a1) {
    register uint64_t x0 __asm__("x0") = 0x77770003ULL;
    register uint64_t x1 __asm__("x1") = id;
    register uint64_t x2 __asm__("x2") = a0;
    register uint64_t x3 __asm__("x3") = a1;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
}

static inline int has_gicv3_sysregs(void) {
    uint64_t pfr0 = 0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    return (((pfr0 >> 24) & 0xfULL) != 0ULL);
}

#ifndef MALUM_GICV3_NS
/* Called at 0xfffffe000a7f7b24 in pe_fiq_init.
 * Returns 1 if GICv2 handled (caller jumps straight to epilogue 0xfffffe000a7f7c88),
 * returns 0 if GICv3 (caller continues stock GICR/ICC setup). */
__attribute__((section(".text.gicv2"))) int malum_gicv2_pe_fiq_init(void) {
    if (has_gicv3_sysregs()) return 0;
    volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicd || !gicc) return 1;
    /* Route all SGIs/PPIs as Group 1 IRQs (matches Pi 5 ATF Non-Secure GIC-400!)
     * FIQEn=0 ensures SGI #1 IPIs, SPIs, and PPI 27 all arrive on IRQ -> sleh_irq. */
    gicd[0x000 / 4] = 3u;          /* GICD_CTLR = EnableGrp0 | EnableGrp1 */
    gicd[0x080 / 4] = 0xffffffffu; /* GICD_IGROUPR0 = Group 1 (RAZ/WI in NS) */
    for (uint32_t i = 0; i < 8; ++i) {
        gicd[(0x400 / 4) + i] = 0u; /* GICD_IPRIORITYR0..7 */
    }
    gicd[0x100 / 4] = 0x0800ffffu;        /* GICD_ISENABLER0: SGIs 0..15 + PPI 27 (vtimer) */
    gicc[0x008 / 4] = 3u;                 /* GICC_BPR */
    gicc[0x004 / 4] = 0xffu;              /* GICC_PMR = 0xff */
    gicc[0x000 / 4] = GICC_CTLR_ON(gicc); /* GICC_CTLR = EnableGrp0 | EnableGrp1 (FIQEn=0!) */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
    hvc_crumb(0x6100ULL, ((uint64_t)gicd[0] << 32) | gicd[0x100 / 4], ((uint64_t)gicc[0] << 32) | gicc[1]);
    return 1;
}
#endif /* !MALUM_GICV3_NS */

__attribute__((section(".text.gicv2"))) uint64_t malum_gic_read_iar0(void) {
    if (has_gicv3_sysregs()) {
        uint64_t v = 0;
        __asm__ volatile("mrs %0, S3_0_C12_C8_0" : "=r"(v));
        return v;
    }
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicc) return 0x3ffULL;
    return (uint64_t)gicc[0x00c / 4]; /* GICC_IAR */
}

__attribute__((section(".text.gicv2"))) void malum_gic_write_eoir0(uint64_t iar) {
    if (has_gicv3_sysregs()) {
        __asm__ volatile("msr S3_0_C12_C8_1, %0\nisb" ::"r"(iar));
        return;
    }
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (gicc) {
        gicc[0x010 / 4] = (uint32_t)iar; /* GICC_EOIR */
        __asm__ volatile("dsb sy\nisb" ::: "memory");
    }
}

/* Replaces AppleARMGICv2::initSharedInterface (0xfffffe0007fb06c8): its loops call
 * writeReg32() without the base, so they store to literal 0x408/0x808. */
__attribute__((section(".text.gicv2"))) void malum_gicv2_init_dist(uint8_t *self) {
    uint32_t num_irqs = *(volatile uint32_t *)(self + 168);
    volatile uint32_t *gicd = *(volatile uint32_t *volatile *)(self + 208);
    if (!gicd) return;
    uint32_t grp_regs = (num_irqs + 31u) >> 5;
    for (uint32_t i = 1; i < grp_regs; ++i) {
        gicd[(0x080 / 4) + i] = 0xffffffffu; /* GICD_IGROUPR -> Group 1 */
    }
    uint32_t regs = (num_irqs + 3u) >> 2;
    for (uint32_t i = 8; i < regs; ++i) {
        gicd[(0x400 / 4) + i] = 0u;          /* GICD_IPRIORITYR */
        gicd[(0x800 / 4) + i] = 0x01010101u; /* GICD_ITARGETSR -> CPU0 */
    }
    gicd[0x000 / 4] = 3u; /* GICD_CTLR = EnableGrp0 | EnableGrp1 */
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

/* Replaces AppleARMGICv2::initBankedInterface (0xfffffe0007fb072c): same missing-base
 * writeReg32() calls, storing to literal 0x400/0x800. */
__attribute__((section(".text.gicv2"))) void malum_gicv2_init_cpu(uint8_t *self) {
    volatile uint32_t *gicd = *(volatile uint32_t *volatile *)(self + 208);
    volatile uint32_t *gicc = *(volatile uint32_t *volatile *)(self + 216);
    if (gicd) {
        gicd[0x080 / 4] = 0xffffffffu; /* GICD_IGROUPR0 -> Group 1 */
        for (uint32_t i = 0; i < 8; ++i) {
            gicd[(0x400 / 4) + i] = 0u; /* SGI/PPI priorities */
        }
        gicd[0x100 / 4] = 0x0800ffffu; /* Enable SGIs 0..15 + PPI 27 (vtimer) */
    }
    if (gicc) {
        gicc[0x008 / 4] = 3u;                 /* GICC_BPR */
        gicc[0x004 / 4] = 0xffu;              /* GICC_PMR */
        gicc[0x000 / 4] = GICC_CTLR_ON(gicc); /* GICC_CTLR = EnableGrp0 | EnableGrp1 (FIQEn=0!) */
    }
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

/* Non-Secure GICv2 delivers ARM Virtual Timer PPI 27 as an IRQ (not FIQ),
 * BOTH during early boot (before AppleARMGICv2 attaches) AND after IOKit starts.
 * Hooked at sleh_irq (0xfffffe000a0a7e38):
 *   Returns 0 if handled here (trampoline jumps to 0xfffffe000a0a7e64),
 *   Returns gInterruptController (in x0) to dispatch via handleInterrupt (0xfffffe000a0a7e40).
 *
 * gInterruptController is a PassthruInterruptController. IOKit creates it before any driver matches, but it has
 * no handler until AppleARMGIC::start registers one, and its externalInterrupt jumps through that pointer without
 * a check. Stock vma2 cannot be interrupted in between because AppleARMGIC::start is what enables the GIC; here
 * the GIC is on from the start, for the timer. An interrupt other than PPI 27 in that window (a spurious one is
 * enough) made the kernel jump to 0. Until the handler exists, treat it like the time before the controller. */
#define PASSTHRU_HANDLER_OFF 160u /* PassthruInterruptController: the child's handler */

#ifndef MALUM_GICV3_NS
__attribute__((section(".text.gicv2"))) uint64_t malum_gicv2_sleh_irq_hook(void) {
    uint64_t ic = *(volatile uint64_t *)VMA2_G_INT_CTRL;
    /* GICv3 systems never populate VMA2_GICC_VA_PTR, avoiding a per-IRQ MRS ID_AA64PFR0_EL1. */
    volatile uint32_t *gicc = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICC_VA_PTR);
    if (!gicc) return ic;
    const uint64_t published = ic != 0ULL;
    if (published && *(volatile uint64_t *)(ic + PASSTHRU_HANDLER_OFF) == 0ULL) ic = 0ULL;
    volatile uint64_t *abi = (volatile uint64_t *)TRAP_ABI_VA;
    const int have_abi = abi[0] == TRAP_ABI_MAGIC;
    if (have_abi) {
        uint64_t mp = 0;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
        abi[TRAP_ABI_IRQS + (mp & (TRAP_ABI_IRQ_CPUS - 1u)) * TRAP_ABI_IRQ_STRIDE]++; /* own 64B line */
    }
    /* Clear any EL2 WFX virtual-IRQ relay pulse (HCR_EL2.IMO|VI) on entry to sleh_irq, unless EL2 said that
     * every CPU takes its interrupts natively. */
    if (!have_abi || abi[TRAP_ABI_NO_RELAY] != 1ULL) {
        register uint64_t r0 __asm__("x0") = 0x77770007ULL;
        __asm__ volatile("hvc #0" : "+r"(r0)::"memory");
    }
    uint32_t hppir = gicc[0x018 / 4] & 0x3ffu; /* Non-destructive peek (GICC_HPPIR) */
    if (ic == 0ULL && hppir != 27u) {
        /* a1: GICC_CTLR, CNTV_CTL (4 = the timer condition still holds) << 32, controller exists << 40 */
        uint64_t cntv = 0;
        __asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(cntv));
        hvc_crumb(0x6200ULL, hppir, gicc[0x000 / 4] | (cntv << 32) | (published << 40));
    }
    if (hppir == 27u || ic == 0ULL) {
        uint32_t iar = gicc[0x00c / 4]; /* GICC_IAR */
        uint32_t intid = iar & 0x3ffu;
        if (intid == 27u) {
            uint64_t tpidr = 0;
            __asm__ volatile("mrs %0, tpidr_el1" : "=r"(tpidr));
            uint64_t cpu_data = *(volatile uint64_t *)(tpidr + 408);
            if (cpu_data) {
                *(volatile uint32_t *)(cpu_data + 112) = 0xffffffffu;
            }
            if (cpu_data && *(volatile uint64_t *)(cpu_data + 560) == 0ULL) {
                uint64_t mp = 0;
                __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
                hvc_crumb(0x6300ULL, mp, iar);
            }
            ((void (*)(void))VMA2_RTCLOCK_INTR)();
        }
        if (intid < 1020u) {       /* 1020..1023 are special/spurious IDs: never EOI them */
            gicc[0x010 / 4] = iar; /* GICC_EOIR */
            __asm__ volatile("dsb sy\nisb" ::: "memory");
        }
        /* Nobody can service a device interrupt yet. If the firmware left one enabled and its line is high, it
         * would come straight back: turn it off. AppleARMGIC enables a vector when a driver registers it. */
        if (ic == 0ULL && intid >= 16u && intid != 27u && intid < 1020u) {
            volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
            if (gicd) gicd[(0x180u / 4u) + (intid / 32u)] = 1u << (intid % 32u); /* GICD_ICENABLER */
        }
        /* HPPIR is only a peek: an interrupt that became pending between the HPPIR read and
         * the IAR read can be the one IAR acknowledged. Once the controller exists, hand it
         * back instead of dropping it: re-pend it in the distributor (SGIs keep their source
         * CPU) and let the normal handleInterrupt path acknowledge it again. */
        if (intid != 27u && intid < 1020u && ic != 0ULL) {
            volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
            if (gicd) {
                if (intid < 16u) {
                    volatile uint8_t *spendsgir = (volatile uint8_t *)gicd + 0xf20u + intid;
                    *spendsgir = (uint8_t)(1u << ((iar >> 10) & 7u));
                } else {
                    gicd[(0x200u / 4u) + (intid / 32u)] = 1u << (intid % 32u); /* GICD_ISPENDR */
                }
                __asm__ volatile("dsb sy\nisb" ::: "memory");
            } else {
                hvc_crumb(0x6400ULL, iar, 0ULL);
            }
            return ic;
        }
        return 0ULL;
    }
    return ic;
}
#else /* MALUM_GICV3_NS */
#include "gicv3_ns_dispatch.h"

/* Opt-in Non-Secure GICv3 (GICD_CTLR.DS == 0) hooks, compiled only with -DMALUM_GICV3_NS
 * (inject_el1_shim.py --gicv3-ns). Kept out of the default build so the Pi shim is byte-identical. */
static inline int is_gicv3_ns(void) {
    if (!has_gicv3_sysregs()) return 0;
    volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
    return gicd ? gicv3_is_ns_gicd(gicd[0]) : 0;
}

/* Locate this CPU's GICR SGI_base (+0x10000) by matching GICR_TYPER.Affinity[15:0] against MPIDR_EL1. */
__attribute__((noinline, section(".text.gicv3"))) static volatile uint32_t *gicv3_find_gicr_sgi(void) {
    uint64_t gicr_base = *(volatile uint64_t *)VMA2_GICC_VA_PTR;
    if (!gicr_base) return (volatile uint32_t *)0;
    uint64_t mpidr = 0;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    const uint32_t my_aff = (uint32_t)(mpidr & 0xffffULL);
    for (uint32_t i = 0; i < 16u; ++i) {
        const uint64_t rd = gicr_base + ((uint64_t)i << 17);
        const uint64_t typer = *(const volatile uint64_t *)(rd + 0x08ULL);
        if ((uint32_t)((typer >> 32) & 0xffffULL) == my_aff) return (volatile uint32_t *)(rd + 0x10000ULL);
        if ((typer & (1ULL << 4)) != 0ULL) break; /* GICR_TYPER.Last */
    }
    return (volatile uint32_t *)0;
}

__attribute__((section(".text.gicv3"))) int malum_gicv3_ns_pe_fiq_init(void) {
    if (is_gicv3_ns()) {
        /* GICD_CTLR.DS == 0: PPI 27 stays Group 1 NS (GICR_IGROUPR0 / ICC_IGRPEN0_EL1 are RAZ/WI in NS).
         * Enable Group 1 NS delivery with EOImode = 0 before stock pe_fiq_init wakes GICR_WAKER. */
        uint64_t sre = 0, ctlr = 0, igrpen1 = 0;
        __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(sre));
        sre |= 1ULL;
        __asm__ volatile("msr S3_0_C12_C12_5, %0\nisb" ::"r"(sre));
        __asm__ volatile("mrs %0, S3_0_C12_C12_4" : "=r"(ctlr));
        ctlr &= ~0x3ULL; /* CBPR=0, EOImode=0 (priority drop + deactivate on EOIR1 write) */
        __asm__ volatile("msr S3_0_C12_C12_4, %0" ::"r"(ctlr));
        __asm__ volatile("msr S3_0_C12_C12_3, %0" ::"r"(0ULL));      /* ICC_BPR1_EL1 */
        __asm__ volatile("msr S3_0_C4_C6_0, %0" ::"r"(0xffULL));     /* ICC_PMR_EL1 */
        __asm__ volatile("msr S3_0_C12_C12_7, %0\nisb" ::"r"(1ULL)); /* ICC_IGRPEN1_EL1 */
        volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
        volatile uint32_t *sgi = gicv3_find_gicr_sgi();
        __asm__ volatile("mrs %0, S3_0_C12_C12_7" : "=r"(igrpen1));
        hvc_crumb(0x6110ULL, (igrpen1 << 32) | (gicd ? gicd[0] : 0u),
                  (ctlr << 32) | (sgi ? sgi[0x100 / 4] : 0u));
    }
    return 0;
}

__attribute__((section(".text.gicv3"))) static uint32_t gicv3_ns_hw_read_hppir1(void *ctx) {
    (void)ctx;
    uint64_t v = 0;
    __asm__ volatile("mrs %0, S3_0_C12_C12_2" : "=r"(v)); /* ICC_HPPIR1_EL1 */
    return (uint32_t)v;
}
__attribute__((section(".text.gicv3"))) static uint32_t gicv3_ns_hw_read_iar1(void *ctx) {
    (void)ctx;
    uint64_t v = 0;
    __asm__ volatile("mrs %0, S3_0_C12_C12_0" : "=r"(v)); /* ICC_IAR1_EL1 */
    return (uint32_t)v;
}
__attribute__((section(".text.gicv3"))) static void gicv3_ns_hw_write_eoir1(void *ctx, uint32_t iar) {
    (void)ctx;
    __asm__ volatile("msr S3_0_C12_C12_1, %0\nisb" ::"r"((uint64_t)iar)); /* ICC_EOIR1_EL1 */
}
__attribute__((section(".text.gicv3"))) static void gicv3_ns_hw_handle_vtimer(void *ctx, uint32_t iar) {
    (void)ctx;
    uint64_t tpidr = 0;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(tpidr));
    uint64_t cpu_data = *(volatile uint64_t *)(tpidr + 408);
    if (cpu_data) {
        *(volatile uint32_t *)(cpu_data + 112) = 0xffffffffu;
        if (*(volatile uint64_t *)(cpu_data + 560) == 0ULL) {
            uint64_t mp = 0, ctlr = 0, igrp1 = 0;
            __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
            __asm__ volatile("mrs %0, S3_0_C12_C12_4" : "=r"(ctlr));
            __asm__ volatile("mrs %0, S3_0_C12_C12_7" : "=r"(igrp1));
            volatile uint32_t *sgi = gicv3_find_gicr_sgi();
            hvc_crumb(0x6310ULL, (mp << 32) | iar,
                      ((ctlr & 0xffffULL) << 48) | ((igrp1 & 0xffffULL) << 32) | (sgi ? sgi[0x100 / 4] : 0u));
        }
    }
    ((void (*)(void))VMA2_RTCLOCK_INTR)();
}
__attribute__((section(".text.gicv3"))) static void gicv3_ns_hw_disable(void *ctx, uint32_t intid) {
    (void)ctx;
    if (intid >= GICV3_INTID_PPI_MIN && intid < 32u) {
        volatile uint32_t *sgi = gicv3_find_gicr_sgi();
        if (sgi) sgi[0x180 / 4] = 1u << intid; /* GICR_ICENABLER0 */
    } else if (intid >= 32u && intid < GICV3_INTID_SPURIOUS_MIN) {
        volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
        if (gicd) gicd[(0x180u / 4u) + (intid / 32u)] = 1u << (intid % 32u); /* GICD_ICENABLER */
    }
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}
__attribute__((section(".text.gicv3"))) static void gicv3_ns_hw_repend(void *ctx, uint32_t intid) {
    (void)ctx;
    if (intid < 16u) {
        uint64_t mp = 0;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mp));
        const uint64_t sgi1r = (((mp >> 32) & 0xffULL) << 48) | (((mp >> 16) & 0xffULL) << 32) |
                               ((uint64_t)intid << 24) | (((mp >> 8) & 0xffULL) << 16) |
                               (1ULL << (mp & 0xfULL));
        __asm__ volatile("msr S3_0_C12_C11_5, %0\nisb" ::"r"(sgi1r)); /* ICC_SGI1R_EL1 */
    } else if (intid < 32u) {
        volatile uint32_t *sgi = gicv3_find_gicr_sgi();
        if (sgi) sgi[0x200 / 4] = 1u << intid; /* GICR_ISPENDR0 */
    } else if (intid < GICV3_INTID_SPURIOUS_MIN) {
        volatile uint32_t *gicd = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_GICD_VA_PTR);
        if (gicd) gicd[(0x200u / 4u) + (intid / 32u)] = 1u << (intid % 32u); /* GICD_ISPENDR */
    }
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}
__attribute__((section(".text.gicv3"))) static void gicv3_ns_hw_crumb(void *ctx, uint64_t id, uint64_t a0,
                                                                      uint64_t a1) {
    (void)ctx;
    hvc_crumb(id, a0, a1);
}

__attribute__((section(".text.gicv3"))) uint64_t malum_gicv3_ns_sleh_irq_hook(void) {
    uint64_t ic = *(volatile uint64_t *)VMA2_G_INT_CTRL;
    if (!is_gicv3_ns()) return ic;
    if (ic != 0ULL && *(volatile uint64_t *)(ic + PASSTHRU_HANDLER_OFF) == 0ULL) ic = 0ULL;
    const gicv3_ns_ops_t ops = {
        gicv3_ns_hw_read_hppir1, gicv3_ns_hw_read_iar1, gicv3_ns_hw_write_eoir1, gicv3_ns_hw_handle_vtimer,
        gicv3_ns_hw_disable,     gicv3_ns_hw_repend,    gicv3_ns_hw_crumb,
    };
    return gicv3_ns_sleh_irq_dispatch(ic, &ops, (void *)0);
}
#endif /* MALUM_GICV3_NS */

#ifdef MALUM_DW8250_UART
/* DesignWare 8250 (DW-APB-UART, 32-bit MMIO, reg-shift = 2) hooks for XNU pe_serial_functions.
 * Compiled only with -DMALUM_DW8250_UART (inject_el1_shim.py --uart dw8250). */
#ifndef VMA2_PL011_BASE_PTR
#define VMA2_PL011_BASE_PTR 0xfffffe000ac7d9c0ULL
#endif

__attribute__((section(".text.uart"))) void malum_dw8250_init(void) {}
__attribute__((section(".text.uart"))) int malum_dw8250_tr0(void) {
    volatile uint32_t *base = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_PL011_BASE_PTR);
    return (base && (base[0x14 / 4] & 0x20u) != 0u) ? 1 : 0; /* LSR.THRE */
}
__attribute__((section(".text.uart"))) void malum_dw8250_td0(int c) {
    volatile uint32_t *base = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_PL011_BASE_PTR);
    if (base) base[0x00 / 4] = (uint32_t)(c & 0xff); /* THR */
}
__attribute__((section(".text.uart"))) int malum_dw8250_rr0(void) {
    volatile uint32_t *base = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_PL011_BASE_PTR);
    return (base && (base[0x14 / 4] & 0x01u) != 0u) ? 1 : 0; /* LSR.DR */
}
__attribute__((section(".text.uart"))) int malum_dw8250_rd0(void) {
    volatile uint32_t *base = (volatile uint32_t *)(*(volatile uint64_t *)VMA2_PL011_BASE_PTR);
    return base ? (int)(base[0x00 / 4] & 0xffu) : -1; /* RBR */
}
#endif /* MALUM_DW8250_UART */
