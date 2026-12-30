/* SPDX-License-Identifier: MIT */
/* Runs the few command stream instructions that malum_drm_chain.c writes, for the tests that model the kernel. */
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

/* The GPU's clock runs ahead of the CPU's by this much. A test adds to it to make a stream slow. */
static _Atomic uint64_t mock_gpu_ticks;

static uint64_t mock_gpu_clock(void) {
    uint64_t now;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
    return now + mock_gpu_ticks;
}

/* `host` finds memory of the GPU or returns NULL, `call` runs one of the streams and says if it finished. */
static bool mock_run_chain(const uint64_t *insns, uint32_t count,
                           uint64_t *(*host)(uint64_t va, uint32_t size),
                           bool (*call)(uint64_t va, uint32_t size)) {
    uint32_t regs[96] = {0};
    for (uint32_t i = 0u; i < count; ++i) {
        const uint64_t insn = insns[i];
        const unsigned op = (unsigned)(insn >> 56), dst = (insn >> 48) & 0x7Fu, ar = (insn >> 40) & 0x7Fu;
        const unsigned vr = (insn >> 32) & 0x7Fu;
        const uint64_t address = ar < 95u ? regs[ar] | (uint64_t)regs[ar + 1u] << 32 : 0u;
        const bool memory = op == 20u || op == 40u || op == 52u;
        uint64_t *at = memory ? host(address, 8u) : NULL;
        if (memory && !at) return false;
        switch (op) {
        case 1u: /* MOVE48 */
            regs[dst] = (uint32_t)insn;
            regs[dst + 1u] = (uint32_t)(insn >> 32) & 0xFFFFu;
            break;
        case 2u: /* MOVE32 */
            regs[dst] = (uint32_t)insn;
            break;
        case 3u:  /* WAIT */
        case 36u: /* FLUSH_CACHE2 */
            break;
        case 16u: /* ADD_IMMEDIATE32 */
            regs[dst] = regs[ar] + (uint32_t)insn;
            break;
        case 20u: /* LOAD_MULTIPLE, of one register */
            if ((insn & 0xFFFFFFFFu) != 1u << 16) return false;
            regs[dst] = (uint32_t)*at;
            break;
        case 22u: /* BRANCH, if greater */
            if (((insn >> 28) & 15u) != 1u) return false;
            if ((int32_t)regs[ar] > 0) i += (uint32_t)(int16_t)insn;
            break;
        case 32u: /* CALL */
            if (!call(address, regs[vr])) return false;
            break;
        case 40u: /* STORE_STATE, of the time */
            if (vr) return false;
            *at = mock_gpu_clock();
            break;
        case 52u: /* SYNC_SET64 */
            *at = regs[vr] | (uint64_t)regs[vr + 1u] << 32;
            break;
        default:
            return false;
        }
    }
    return true;
}
