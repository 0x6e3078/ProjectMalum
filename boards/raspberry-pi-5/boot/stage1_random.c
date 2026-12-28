/* Stage-1 mixes the board's hardware random numbers into /chosen/random-seed. The packer
 * draws that property once (os.urandom(256) in malum_pack.py), so every boot of one image
 * would otherwise hand the kernel the same seed, and XNU's first random numbers (stack
 * canaries, zone keys, the seed of its generator) come from it.
 *
 * The BCM2712 has Broadcom's RNG200 at 0x107d208000 (firmware device tree: rng@7d208000,
 * "brcm,bcm2711-rng200"). Registers: Linux drivers/char/hw_random/iproc-rng200.c, facts
 * only. The reset sequence, the discarded first block and the block checks follow the
 * darwin-pi5 loader's entropy.c (MIT; ran on a Pi 5, 4 GB, D0 stepping, on 2026-12-22).
 * Unlike that loader, each good block is XORed into the seed at once, so a failure part
 * way keeps the bytes already mixed, no large buffer sits on the stack, and the packed
 * seed stays the floor: XORing cannot make it worse, and a generator that gives nothing
 * good leaves it whole.
 *
 * Stage-1 runs at EL2 with the MMU off, where every data access is Device memory and an
 * unaligned access faults. The seed is touched one byte at a time and the RNG200 registers
 * are aligned 32-bit accesses. The wait is bounded by one second of CNTPCT_EL0 at the rate
 * CNTFRQ_EL0 gives. No libc, no globals: only the stack the caller sets up.
 */
#include <stdint.h>

#define RNG_CTRL 0x00u
#define RNG_CTRL_ENABLE_MASK 0x1fffu
#define RNG_CTRL_ENABLE 0x1u
#define RNG_SOFT_RESET 0x04u
#define RBG_SOFT_RESET 0x08u
#define RNG_INT_STATUS 0x18u
#define RNG_INT_FAILED 0x80000020u /* master fail lockout, NIST test failed */
#define RNG_FIFO_DATA 0x20u
#define RNG_FIFO_COUNT 0x24u
#define RNG_FIFO_COUNT_MASK 0xffu

#define BLOCK_WORDS 4u
#define BLOCK_BYTES (BLOCK_WORDS * 4u)

/* The generator and the counter sit behind four functions so a host test can replace
 * them: tests/stage1_random_host.c builds this file with MALUM_STAGE1_RANDOM_HOST and
 * provides its own four. */
#ifdef MALUM_STAGE1_RANDOM_HOST
uint32_t malum_stage1_rng_read(uint32_t offset);
void malum_stage1_rng_write(uint32_t offset, uint32_t value);
uint64_t malum_stage1_rng_count(void);
uint64_t malum_stage1_rng_rate(void);
#else
#define RNG200_PA 0x107d208000ul

static uint32_t malum_stage1_rng_read(uint32_t offset) {
    return *(volatile uint32_t *)(uintptr_t)(RNG200_PA + offset);
}

static void malum_stage1_rng_write(uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)(RNG200_PA + offset) = value;
    __asm__ volatile("dsb sy");
}

static uint64_t malum_stage1_rng_count(void) {
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return ticks;
}

static uint64_t malum_stage1_rng_rate(void) {
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz;
}
#endif

/* Reset and enable the RNG200 as the loader does: the control register's enable bits are
 * cleared while both soft resets pulse, the interrupt status is cleared, and the control
 * register keeps its other bits. */
static void rng_restart(void) {
    uint32_t ctrl = malum_stage1_rng_read(RNG_CTRL) & ~RNG_CTRL_ENABLE_MASK;

    malum_stage1_rng_write(RNG_CTRL, ctrl);
    malum_stage1_rng_write(RNG_INT_STATUS, 0xffffffffu);
    malum_stage1_rng_write(RBG_SOFT_RESET, 1u);
    malum_stage1_rng_write(RNG_SOFT_RESET, 1u);
    malum_stage1_rng_write(RNG_SOFT_RESET, 0u);
    malum_stage1_rng_write(RBG_SOFT_RESET, 0u);
    malum_stage1_rng_write(RNG_CTRL, ctrl | RNG_CTRL_ENABLE);
}

static int block_same(const uint32_t *a, const uint32_t *b) {
    uint32_t i;

    for (i = 0; i < BLOCK_WORDS; ++i) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static int block_is(const uint32_t *block, uint32_t value) {
    uint32_t i;

    for (i = 0; i < BLOCK_WORDS; ++i) {
        if (block[i] != value) return 0;
    }
    return 1;
}

/* XOR the generator's numbers into seed[0..size), which must be writable, and return the
 * number of bytes mixed. The first block of four words after the reset is thrown away,
 * kept only so the next block can be compared with it. Every later block is checked — the
 * status's failure bits, read before each word as in the loader, all zero, all one, the
 * same as the block before — and, when good, XORed in at once, so only two blocks live on
 * the stack. The first bad block, or one second of CNTPCT_EL0, stops the mix: the bytes
 * already mixed stay mixed and the rest of the seed is untouched. */
int malum_stage1_random(uint8_t *seed, uint64_t size) {
    uint32_t block[BLOCK_WORDS], prev[BLOCK_WORDS];
    uint64_t start, budget, mixed = 0;
    uint32_t i = 0, k, n;
    int first = 1;

    if (!seed || !size) return 0;

    rng_restart();
    start = malum_stage1_rng_count();
    budget = malum_stage1_rng_rate(); /* counter ticks in one second; 0 stops at once */

    while (mixed < size) {
        if (malum_stage1_rng_count() - start >= budget) break;
        if ((malum_stage1_rng_read(RNG_INT_STATUS) & RNG_INT_FAILED) != 0) break;
        if ((malum_stage1_rng_read(RNG_FIFO_COUNT) & RNG_FIFO_COUNT_MASK) == 0) continue;
        block[i++] = malum_stage1_rng_read(RNG_FIFO_DATA);
        if (i < BLOCK_WORDS) continue;
        i = 0;
        if (first) {
            first = 0;
        } else {
            if (block_is(block, 0u) || block_is(block, 0xffffffffu) || block_same(block, prev)) break;
            n = size - mixed < BLOCK_BYTES ? (uint32_t)(size - mixed) : BLOCK_BYTES;
            for (k = 0; k < n; ++k)
                seed[mixed + k] ^= (uint8_t)(block[k / 4u] >> (8u * (k % 4u)));
            mixed += n;
        }
        for (k = 0; k < BLOCK_WORDS; ++k)
            prev[k] = block[k];
    }
    return (int)mixed;
}
