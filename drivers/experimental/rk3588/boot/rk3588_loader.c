/* SPDX-License-Identifier: MIT
 *
 * Copies what rk3588_pack.py has put behind this code to where it belongs (EL2 stub, trust cache, device tree, boot_args, kernel,
 * RAM disk), keeps U-Boot's device tree for the drivers, and enters the EL2 stub.
 *
 * Runs with the MMU and caches off, so all memory is Device memory: no atomics and no unaligned access (-mstrict-align), and
 * copies through volatile pointers, so that the compiler makes no memcpy of them. No line of the data cache may be left over a
 * destination, or it could cover the data once the kernel turns the caches on. */
#include "rk3588_uart.h"

#define PLAN_MAGIC 0x31534B52u /* "RKS1" */
#define MAX_COPIES 8u
#define LINE_BYTES 64u
#define SCTLR_M_C 0x5u /* MMU, data cache */
#define FDT_MAGIC 0xd00dfeedu
#define FDT_HEADER 40u

struct copy {
    uint64_t src_offset; /* from the image start */
    uint64_t dst_pa;
    uint64_t len; /* multiple of LINE_BYTES */
};

/* Filled in by rk3588_pack.py at this symbol's file offset; layout mirrored there. */
struct plan {
    uint32_t magic;
    uint32_t count;
    uint64_t image_bytes; /* whole image, payloads included */
    uint64_t protect_lo;  /* [protect_lo, protect_hi): every destination; the image must lie outside */
    uint64_t protect_hi;
    uint64_t entry_pa;
    struct copy copies[MAX_COPIES];
};

struct plan loader_plan __attribute__((section(".data"), used));

void loader_main(uintptr_t image_base, uint64_t sctlr, uintptr_t fdt) __attribute__((noreturn));

static void __attribute__((noreturn)) fail(const char *why) {
    uart_puts("[RK3588-LOADER] FAIL ");
    uart_puts(why);
    uart_puts("\n[RK3588-LOADER] reset in 10 s\n");
    uart_flush();
    uint64_t freq, start, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(start));
    do {
        __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
    } while (now - start < freq * 10u);
    /* PSCI SYSTEM_RESET, so that a bad image on a board without anyone near it does not need a power cycle. */
    register uint64_t x0 __asm__("x0") = 0x84000009u;
    __asm__ volatile("smc #0"
                     : "+r"(x0)::"x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                       "x13", "x14", "x15", "x16", "x17", "memory");
    for (;;)
        __asm__ volatile("wfe");
}

static int overlaps(uint64_t a_lo, uint64_t a_hi, uint64_t b_lo, uint64_t b_hi) {
    return a_lo < b_hi && b_lo < a_hi;
}

static void invalidate_lines(uint64_t pa, uint64_t len) {
    for (uint64_t a = pa; a < pa + len; a += LINE_BYTES)
        __asm__ volatile("dc ivac, %0" ::"r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void copy_words(uint64_t src, uint64_t dst, uint64_t len) {
    const volatile uint64_t *s = (const volatile uint64_t *)src;
    volatile uint64_t *d = (volatile uint64_t *)dst;
    for (uint64_t i = 0; i < len / 8; i++)
        d[i] = s[i];
}

/* First of all copies, as U-Boot's may be where one of them goes. Without a good one no magic is left there. */
static void keep_device_tree(uint64_t from) {
    const volatile uint32_t *header = (const volatile uint32_t *)from;
    uint64_t size = 0;
    if (from && !(from & 7u) && __builtin_bswap32(header[0]) == FDT_MAGIC)
        size = __builtin_bswap32(header[1]);
    if (size < FDT_HEADER || size > FDT_MAX || overlaps(from, from + size, FDT_PA, FDT_PA + FDT_MAX)) {
        invalidate_lines(FDT_PA, LINE_BYTES);
        *(volatile uint64_t *)FDT_PA = 0;
        uart_puts("[RK3588-LOADER] no usable device tree from U-Boot\n");
        return;
    }
    const uint64_t bytes = (size + LINE_BYTES - 1u) & ~(uint64_t)(LINE_BYTES - 1u);
    uart_puts("[RK3588-LOADER] U-Boot's device tree, ");
    uart_hex(size);
    uart_puts(" bytes -> ");
    uart_hex(FDT_PA);
    uart_puts("\n");
    invalidate_lines(FDT_PA, bytes);
    copy_words(from, FDT_PA, (size + 7u) & ~7ULL);
}

void loader_main(uintptr_t image_base, uint64_t sctlr, uintptr_t fdt) {
    const struct plan *p = &loader_plan;
    uart_puts("\n[RK3588-LOADER] at ");
    uart_hex(image_base);
    uart_puts("\n");
    if (sctlr & SCTLR_M_C) fail("the MMU or the data cache is on: start it with booti, not with go");
    if (p->magic != PLAN_MAGIC || p->count > MAX_COPIES || p->protect_lo >= p->protect_hi)
        fail("bad copy plan");

    const uint64_t image_end = image_base + p->image_bytes;
    if (image_end < image_base || overlaps(image_base, image_end, p->protect_lo, p->protect_hi)) {
        uart_puts("[RK3588-LOADER] image ");
        uart_hex(image_base);
        uart_puts("..");
        uart_hex(image_end);
        uart_puts(" overlaps ");
        uart_hex(p->protect_lo);
        uart_puts("..");
        uart_hex(p->protect_hi);
        uart_puts("\n");
        fail("load the image lower, for example at ${kernel_addr_r}");
    }

    keep_device_tree(fdt);
    for (uint32_t i = 0; i < p->count; i++) {
        const struct copy *c = &p->copies[i];
        if (c->src_offset > p->image_bytes || c->len > p->image_bytes - c->src_offset ||
            c->dst_pa < p->protect_lo || c->dst_pa > p->protect_hi || c->len > p->protect_hi - c->dst_pa ||
            ((c->src_offset | c->dst_pa | c->len) & (LINE_BYTES - 1)))
            fail("copy entry out of bounds or misaligned");
        uart_puts("[RK3588-LOADER] copy ");
        uart_hex(c->len);
        uart_puts(" bytes -> ");
        uart_hex(c->dst_pa);
        uart_puts("\n");
        invalidate_lines(c->dst_pa, c->len);
        copy_words(image_base + c->src_offset, c->dst_pa, c->len);
    }
    __asm__ volatile("dsb sy\n\tic iallu\n\tdsb sy\n\tisb" ::: "memory");

    uart_puts("[RK3588-LOADER] entering the EL2 stub at ");
    uart_hex(p->entry_pa);
    uart_puts("\n");
    uart_flush();
    void (*stub)(void) = (void (*)(void))(uintptr_t)p->entry_pa;
    stub();
    fail("EL2 stub returned");
}
