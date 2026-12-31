// SPDX-License-Identifier: MIT
// ARMv8.0 EL0 traps for the single-core RAM disk. Arm DDI 0487, A64 atomic memory operations.
#include "el0_translate.h"
#include "pi3_layout.h"
#include "lse_common.h"
#define MALUM_PI3_CRYPTO_EL0
#include "crypto_common.h"

extern int malum_arm64e_el1_shim(arm_saved_state64_t *, uint32_t);

static uint64_t probe(uint64_t va, int write) {
    uint64_t par;
    if (write)
        __asm__ volatile("at s1e0w, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    else
        __asm__ volatile("at s1e0r, %1\nisb\nmrs %0, par_el1" : "=r"(par) : "r"(va) : "memory");
    return par;
}

static int normal_ram(uint64_t par) {
    uint64_t page = par & 0x0000fffffffff000ULL;
    return !(par & 1) && par >> 56 == 0xff && page >= PI3_PHYS_BASE && page < PI3_PANIC_PA;
}

static uint64_t acquire(uint64_t va, unsigned size) {
    switch (size) {
    case 1:
        return __atomic_load_n((uint8_t *)va, __ATOMIC_ACQUIRE);
    case 2:
        return __atomic_load_n((uint16_t *)va, __ATOMIC_ACQUIRE);
    case 4:
        return __atomic_load_n((uint32_t *)va, __ATOMIC_ACQUIRE);
    default:
        return __atomic_load_n((uint64_t *)va, __ATOMIC_ACQUIRE);
    }
}

// Interrupts stay masked from the EL0 permission check through the last access.
// One runnable CPU, naturally aligned operands and normal RAM only. SMP would
// require fault recovery for concurrent mapping changes.
static int emulate(arm_saved_state64_t *ss) {
    if (!normal_ram(probe(ss->pc, 0))) return SHIM_UNHANDLED;
    uint32_t w = *(const volatile uint32_t *)ss->pc;
    if (pi3_crypto_match(w)) return pi3_crypto_emulate(ss, w);
    unsigned rs = (w >> 16) & 31, rn = (w >> 5) & 31, rt = w & 31;
    int load = (w & 0x3ffffc00u) == 0x38bfc000u;
    int pair = (w & 0xbfa07c00u) == 0x08207c00u;
    int cas = (w & 0x3fa07c00u) == 0x08a07c00u;
    int rmw = (w & 0x3f208c00u) == 0x38200000u || (w & 0x3f20fc00u) == 0x38208000u;
    if (!(load || pair || cas || rmw) || (pair && ((rs | rt) & 1))) return SHIM_UNHANDLED;

    unsigned size = (pair ? 8u : 1u) << (w >> 30);
    uint64_t tagged = get_reg_sp(ss, rn);
    uint64_t va = tagged & 0x00ffffffffffffffULL;
    if (va >= (1ULL << 47) || (va & (size - 1)) || (rn == 31 && (va & 15))) return SHIM_UNHANDLED;
    uint64_t par = probe(va, !load);
    if (par & 1) {
        // Retry demand paging and copy-on-write through XNU's normal abort path.
        ss->far = tagged;
        ss->esr = (0x24u << 26) | (1u << 25) | ((!load) << 6) | ((par >> 1) & 63);
        return SHIM_DATA_ABORT;
    }
    if (!normal_ram(par)) return SHIM_UNHANDLED;
    uint64_t old, high;
    void *addr = (void *)va;
    // A lost reservation retries at the same PC without changing saved registers.
    if (load) {
        old = acquire(va, size); // LDAPR with stronger LDAR ordering
    } else if (pair) {
        if (!pi3_lse_casp_aligned_try(addr, size / 2, get_reg(ss, rs), get_reg(ss, rs + 1), get_reg(ss, rt),
                                      get_reg(ss, rt + 1), &old, &high, 1))
            return SHIM_HANDLED;
        set_reg(ss, rs + 1, high);
    } else if (cas) {
        if (!pi3_lse_cas_aligned_try(addr, size, get_reg(ss, rs), get_reg(ss, rt), &old, 1))
            return SHIM_HANDLED;
    } else if (!pi3_lse_rmw_aligned_try(addr, size, (w >> 12) & 15, get_reg(ss, rs), &old, 1)) {
        return SHIM_HANDLED;
    }
    set_reg(ss, pair || cas ? rs : rt, old);
    ss->pc += 4;
    return SHIM_HANDLED;
}

int pi3_user_trap(arm_saved_state64_t *ss, uint32_t esr) {
    if (ss->flavor == 0x15 && !(ss->cpsr & 15) && !(ss->pc & 3) && ss->pc < (1ULL << 47)) {
        uint64_t daif;
        __asm__ volatile("mrs %0, daif\nmsr daifset, #0xf" : "=r"(daif)::"memory");
        int rc = emulate(ss);
        __asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
        if (rc != SHIM_UNHANDLED) return rc;
    }
    return malum_arm64e_el1_shim(ss, esr);
}
