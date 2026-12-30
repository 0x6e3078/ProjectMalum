/* SPDX-License-Identifier: MIT */
/* FEAT_LSE2 for the EL1 shim: atomics, LDAR, STLR, LDAPR, LDAPUR and STLUR that are unaligned but stay inside 16
 * aligned bytes. Every Apple chip does them; the Cortex-A76 raises an alignment fault.
 *
 * The access becomes a compare-and-swap of the 8 or 16 aligned bytes around it (lse2_ops.S), so it is atomic against
 * every other core, whatever instruction that core uses. It goes through the user's address and not through the
 * kernel's alias of the page: XNU's own emulation for Rosetta keeps other cores away by unmapping the page, and
 * pageout does the same; only an access through the user's mapping is stopped by that.
 *
 * Left to XNU, which sends SIGBUS: accesses across 16 bytes (an Apple chip faults too), LDXR and STXR (the
 * reservation is gone after an exception), and memory that is not normal write-back.
 *
 * Aligned LDAPUR and STLUR come here too when the page is not normal write-back (malum_el1_shim.c sends them): the
 * kernel's alias of the page is cached, so only the user's address will do. LDAR and STLR work on such memory.
 *
 * What a core without FEAT_LSE2 does wrong without a trap can't be repaired here: LDP and STP of 16 bytes and
 * unaligned LDR and STR are not guaranteed to be atomic. */
#pragma once
#include "el0_translate.h"

uint32_t malum_user_read(const void *va, uint64_t v[2], uint32_t pair);
uint32_t malum_user_cas(void *va, uint64_t old[2], const uint64_t new_value[2], uint32_t pair);
uint32_t malum_user_store(void *va, uint64_t value, uint32_t bytes);

enum lse2_kind { /* LSE2_ADD on: opc of LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN, in this order */
                 LSE2_ADD,
                 LSE2_CLR,
                 LSE2_EOR,
                 LSE2_SET,
                 LSE2_SMAX,
                 LSE2_SMIN,
                 LSE2_UMAX,
                 LSE2_UMIN,
                 LSE2_SWP,
                 LSE2_CAS,
                 LSE2_STORE,
                 LSE2_LOAD,
};

struct lse2_access {
    uint32_t kind, bytes;
    uint32_t in;     /* register with the operand (CAS: the value to compare with, which gets the result) */
    uint32_t out;    /* register for the result (CAS: the new value) */
    uint32_t extend; /* LDAPURS: 2 sign-extends to 64 bits, 3 to 32 */
    uint64_t va;
    uint64_t used; /* the same with the tag, for the signal */
};

static inline int lse2_decode(const arm_saved_state64_t *ss, uint32_t w, struct lse2_access *a) {
    a->bytes = 1u << (w >> 30);
    a->in = (w >> 16) & 31u;
    a->out = w & 31u;
    a->extend = 0u;
    int64_t offset = 0;
    if ((w & 0x3f208c00u) == 0x38200000u) {
        a->kind = (w >> 12) & 7u;
    } else if ((w & 0x3f20fc00u) == 0x38208000u) {
        a->kind = LSE2_SWP;
    } else if ((w & 0x3fa07c00u) == 0x08a07c00u) {
        a->kind = LSE2_CAS;
    } else if ((w & 0x3ffffc00u) == 0x089ffc00u) { /* STLR */
        a->kind = LSE2_STORE;
        a->in = a->out;
    } else if ((w & 0x3ffffc00u) == 0x08dffc00u || (w & 0x3ffffc00u) == 0x38bfc000u) { /* LDAR, LDAPR */
        a->kind = LSE2_LOAD;
    } else if ((w & 0x3f200c00u) == 0x19000000u) { /* STLUR, LDAPUR, LDAPURS */
        const uint32_t opc = (w >> 22) & 3u;
        if (opc >= 2u && (w >> 30) + opc >= 5u) return 0; /* unallocated */
        a->kind = opc == 0u ? LSE2_STORE : LSE2_LOAD;
        a->in = a->out;
        a->extend = opc >= 2u ? opc : 0u;
        offset = (int64_t)((uint64_t)((w >> 12) & 0x1ffu) << 55) >> 55;
    } else {
        return 0;
    }
    a->va = a->used = get_reg_sp(ss, (w >> 5) & 31u) + (uint64_t)offset;
    if ((a->va >> 55 & 1u) == 0ULL) a->va &= ~(0xffULL << 56); /* the tag */
    return 1;
}

/* Unaligned, inside 16 aligned bytes, and a user address: a kernel address must not get to EL1's loads and stores. */
static inline int lse2_inside(uint64_t va, uint32_t bytes) {
    return (va & (bytes - 1u)) != 0ULL && (va & 15u) + bytes <= 16u && va < (1ULL << 47);
}

/* Over the end of 16 aligned bytes. An Apple chip then raises the alignment fault before it looks at the page tables: it
 * is the same for missing, protected and kernel memory (tried on an M1). */
static inline int lse2_across(uint64_t va, uint32_t bytes) {
    return (va & 15u) + bytes > 16u;
}

static inline uint64_t lse2_result(const struct lse2_access *a, uint64_t was, uint64_t operand,
                                   uint64_t swap) {
    const uint32_t up = 64u - 8u * a->bytes; /* compare at the top of the register, where the sign is */
    const uint64_t x = was << up, y = operand << up;
    switch (a->kind) {
    case LSE2_ADD:
        return was + operand;
    case LSE2_CLR:
        return was & ~operand;
    case LSE2_EOR:
        return was ^ operand;
    case LSE2_SET:
        return was | operand;
    case LSE2_SMAX:
        return (int64_t)x > (int64_t)y ? was : operand;
    case LSE2_SMIN:
        return (int64_t)x < (int64_t)y ? was : operand;
    case LSE2_UMAX:
        return x > y ? was : operand;
    case LSE2_UMIN:
        return x < y ? was : operand;
    case LSE2_CAS:
        return x == y ? swap : was;
    case LSE2_LOAD:
        return was;
    default:
        return operand; /* SWP, STLR */
    }
}

/* PAR_EL1 for an EL0 access. The interrupts are off because their handlers use AT too. */
static inline uint64_t lse2_probe(uint64_t va, int write) {
    uint64_t par, daif;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #0xf" : "=r"(daif));
    if (write)
        __asm__ volatile("at s1e0w, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    else
        __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    __asm__ volatile("msr daif, %0" ::"r"(daif));
    return par;
}
/* Mapped for that access, and normal write-back memory: an atomic on anything else may end in an external abort. */
static inline int lse2_usable(uint64_t par) {
    return (par & 1ULL) == 0ULL && par >> 56 == 0xffULL;
}

/* Only targets without FEAT_PAN may omit the switch. Page permissions still apply. */
#ifdef MALUM_NO_PAN
#define lse2_pan(enable) __asm__ volatile("" ::: "memory")
#else
#define lse2_pan(enable) __asm__ volatile("msr pan, #" #enable::: "memory")
#endif

static inline uint32_t lse2_user_read(uint64_t va, uint64_t v[2], uint32_t pair) {
    lse2_pan(0);
    const uint32_t fault = malum_user_read((const void *)va, v, pair);
    lse2_pan(1);
    return fault;
}
static inline uint32_t lse2_user_cas(uint64_t va, uint64_t old[2], const uint64_t new_value[2],
                                     uint32_t pair) {
    lse2_pan(0);
    const uint32_t fault = malum_user_cas((void *)va, old, new_value, pair);
    lse2_pan(1);
    return fault;
}

static inline uint32_t lse2_user_store(uint64_t va, uint64_t value, uint32_t bytes) {
    lse2_pan(0);
    const uint32_t fault = malum_user_store((void *)va, value, bytes);
    lse2_pan(1);
    return fault;
}

#undef lse2_pan

#ifndef LSE2_BEFORE_STORE /* tests/lse2_qemu.c changes the page here */
#define LSE2_BEFORE_STORE(va) ((void)0)
#endif

/* Under contention go back to EL0 after this many tries: the instruction traps again, and the thread can be stopped. */
#define LSE2_TRIES 64u

/* Does the access. 1: done, *was is the old value. 0: run the instruction again. */
static int lse2_access(const struct lse2_access *a, uint64_t operand, uint64_t swap, uint64_t *was) {
    const uint32_t pair = (a->va & 7u) + a->bytes > 8u;
    const uint64_t base = a->va & (pair ? ~15ULL : ~7ULL);
    const uint32_t shift = 8u * (uint32_t)(a->va - base);
    const unsigned __int128 mask = (unsigned __int128)(~0ULL >> (64u - 8u * a->bytes)) << shift;
    uint64_t old[2], again[2];

    if (lse2_user_read(base, old, pair) != 0u) return 0;
    const int read_only = a->kind == LSE2_LOAD && pair && !lse2_usable(lse2_probe(a->va, 1));
    for (uint32_t i = 0; i < LSE2_TRIES; ++i) {
        const unsigned __int128 all = (unsigned __int128)old[1] << 64 | old[0];
        *was = (uint64_t)((all & mask) >> shift);
        if (a->kind == LSE2_LOAD && !pair) return 1; /* one LDAR */
        if (read_only) {
            /* Without a store the A76 has no atomic read of 16 bytes. Two equal reads are not strictly one: the
             * memory can have changed and changed back in between. */
            if (lse2_user_read(base, again, 1u) != 0u) return 0;
        } else {
            const unsigned __int128 neu =
                (all & ~mask) | ((unsigned __int128)lse2_result(a, *was, operand, swap) << shift & mask);
            const uint64_t new_value[2] = {(uint64_t)neu, (uint64_t)(neu >> 64)};
            again[0] = old[0];
            again[1] = old[1];
            /* Another thread may have changed the page since. If it does so after this, the CASP faults. */
            if (!lse2_usable(lse2_probe(a->va, 1))) return 0;
            LSE2_BEFORE_STORE(a->va);
            if (lse2_user_cas(base, again, new_value, pair) != 0u) return 0;
        }
        if (again[0] == old[0] && again[1] == old[1]) return 1;
        old[0] = again[0];
        old[1] = again[1];
    }
    return 0;
}

/* XNU 26B131. handle_user_abort(state, esr, far, fault code, 1 read or 3 write) resolves the fault and returns, or
 * sends the signal and does not. The alignment-fault helper emulates atomics for Rosetta only. */
#ifndef VMA2_COPYIN_VA /* tests/lse2_qemu.c has its own */
#define VMA2_COPYIN_VA 0xfffffe000a09909cULL
#define VMA2_USER_ABORT_VA 0xfffffe000a0a52b8ULL
#define VMA2_ALIGN_FAULT_VA 0xfffffe000a0a70b8ULL
/* For malum_lse2_kernel_fault: the assembler can't branch to a constant, so the linker resolves these. */
__asm__(".globl xnu_fault_code_low, xnu_fault_recover, xnu_fault_panic\n"
        ".set xnu_fault_code_low, 0xfffffe000a0a6010\n"
        ".set xnu_fault_recover, 0xfffffe000a0a6020\n"
        ".set xnu_fault_panic, 0xfffffe000a0a64e4\n");
#endif
typedef int (*lse2_copyin_t)(uint64_t user, void *kernel, uint64_t bytes);
typedef void (*lse2_user_abort_t)(arm_saved_state64_t *ss, uint64_t esr, uint64_t far, uint32_t code,
                                  uint32_t type);
typedef int (*lse2_align_fault_t)(arm_saved_state64_t *ss, int *kr);

/* Called by handle_user_abort in place of XNU's helper, with interrupts on. 0: return to EL0. */
int malum_lse2_align_fault(arm_saved_state64_t *ss, int *kr);
int malum_lse2_align_fault(arm_saved_state64_t *ss, int *kr) {
    struct lse2_access a;
    uint32_t w = 0;
    int plain = 0; /* an aligned LDAPUR or STLUR */
    if (ss->flavor == 0x15u && (ss->cpsr & 0x1fu) == 0u &&
        ((lse2_copyin_t)VMA2_COPYIN_VA)(ss->pc, &w, 4u) == 0 && lse2_decode(ss, w, &a))
        plain = (w & 0x3f200c00u) == 0x19000000u && (a.va & (a.bytes - 1u)) == 0ULL && a.va < (1ULL << 47);
    else
        a.bytes = 0u;
    if (!plain && (a.bytes == 0u || current_thread_translated() || !lse2_inside(a.va, a.bytes)))
        return ((lse2_align_fault_t)VMA2_ALIGN_FAULT_VA)(ss, kr);

    const uint32_t store = a.kind != LSE2_LOAD;
    const uint64_t par = lse2_probe(a.va, (int)store);
    if ((par & 1ULL) != 0ULL) {
        /* Not mapped, read-only or copy-on-write: what the instruction would have met on an Apple chip. XNU takes the
         * tag off to look the page up, and reports the address with it. */
        (void)raise_el0_dabt(ss, a.used, par, store);
        ((lse2_user_abort_t)VMA2_USER_ABORT_VA)(ss, ss->esr, a.used, ss->esr & 0x3fu, store ? 3u : 1u);
        return 0;
    }
    uint64_t was = 0;
    if (plain) {
        /* If the page has become write-back since, or goes away now, the instruction runs again. */
        if (lse2_usable(par)) return 0;
        uint64_t v[2];
        if (store ? lse2_user_store(a.va, get_reg(ss, a.in), a.bytes) : lse2_user_read(a.va & ~7ULL, v, 0u))
            return 0;
        if (!store) was = v[0] << (64u - 8u * a.bytes - 8u * (uint32_t)(a.va & 7u)) >> (64u - 8u * a.bytes);
    } else {
        if (!lse2_usable(par)) return ((lse2_align_fault_t)VMA2_ALIGN_FAULT_VA)(ss, kr);
        if (!lse2_access(&a, get_reg(ss, a.in), get_reg(ss, a.out), &was)) return 0;
    }
    if (a.extend != 0u) {
        const uint32_t up = 64u - 8u * a.bytes;
        was = (uint64_t)((int64_t)(was << up) >> up);
        if (a.extend == 3u) was = (uint32_t)was;
    }
    if (a.kind != LSE2_STORE) set_reg(ss, a.kind == LSE2_CAS ? a.in : a.out, was);
    ss->pc += 4ULL;
    return 0;
}
