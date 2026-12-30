// SPDX-License-Identifier: MIT
// QEMU virt starts at EL1 with the MMU off. Only exercise helpers that use ordinary RAM.
#include "malum_el1_shim.c"

__asm__(".text\n.globl _start\n_start:\n"
        "mov x0, #0x41000000\nmov sp, x0\n"
        "mov x0, #0x300000\nmsr cpacr_el1, x0\nisb\n"
        "bl check_shim\n"
        "mov x2, #0x26\nmovk x2, #2, lsl #16\n"
        "stp x2, x0, [sp, #-16]!\nmov x1, sp\nmov x0, #0x20\nhlt #0xf000\n");

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) return __LINE__;                                                                        \
    } while (0)

int check_shim(void) {
    uint32_t word = 12;
    CHECK(!replace_code_word((uint64_t)&word, 13, 14) && word == 12);
    CHECK(replace_code_word((uint64_t)&word, 12, 14) && word == 14);

    _Alignas(16) uint64_t mem[2] = {11, 22};
    const uint64_t va = (uint64_t)mem;
    const uint64_t next[2] = {33, 44};
    uint64_t old[2] = {12, 22};
    CHECK(lse2_user_cas(va, old, next, 0) == 0 && old[0] == 11 && mem[0] == 11);
    CHECK(lse2_user_cas(va, old, next, 0) == 0 && old[0] == 11 && mem[0] == 33 && mem[1] == 22);
    CHECK(lse2_user_store(va, 11, 8) == 0);
    for (unsigned i = 0; i != 2; ++i) {
        CHECK(lse2_user_read(va, old, 1) == 0 && old[0] == 11 && old[1] == 22);
        ++old[i];
        CHECK(lse2_user_cas(va, old, next, 1) == 0);
        CHECK(old[0] == 11 && old[1] == 22 && mem[0] == 11 && mem[1] == 22);
    }
    CHECK(lse2_user_cas(va, old, next, 1) == 0);
    CHECK(old[0] == 11 && old[1] == 22 && mem[0] == 33 && mem[1] == 44);

    static _Alignas(16) uint8_t context[CTX_FPCR_OFF + 4];
    arm_saved_state64_t *ss = (arm_saved_state64_t *)context;
    *(uint32_t *)(context + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    const uint64_t one[2] = {0x3f800000, 0};
    write_qreg(ss, 1, one);
    CHECK(fcma_emulate(ss, 0x6e42e420) == SHIM_UNHANDLED); // FCADD .8H
    CHECK(fcma_emulate(ss, 0x6e42c420) == SHIM_UNHANDLED); // FCMLA .8H
    read_qreg(ss, 0, old);
    CHECK(ss->pc == 0 && !old[0] && !old[1]);
    CHECK(fcma_emulate(ss, 0x6e82e420) == SHIM_HANDLED); // FCADD .4S
    read_qreg(ss, 0, old);
    CHECK(ss->pc == 4 && old[0] == one[0] && !old[1]);
    return 0;
}
