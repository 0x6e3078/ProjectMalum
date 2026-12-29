/* SPDX-License-Identifier: MIT
 *
 * The serial console before macOS: the boot loader has set it up (1,500,000 baud on UART2), and this only sends.
 *
 * RK3588: a 16550 with 32-bit registers, 4 bytes apart (THR at 0, LSR at 0x14). The tests run in
 * QEMU, whose virt machine has a PL011 (UART_PL011). UART_BASE comes from rk3588_pack.py. */
#ifndef MALUM_RK3588_UART_H
#define MALUM_RK3588_UART_H

#include <stdint.h>

static inline volatile uint32_t *uart_reg(uint32_t offset) {
    return (volatile uint32_t *)(uintptr_t)(UART_BASE + offset);
}

#ifdef UART_PL011
static inline int uart_full(void) {
    return (*uart_reg(0x18) & (1u << 5)) != 0u; /* FR.TXFF */
}
static inline int uart_busy(void) {
    return (*uart_reg(0x18) & (1u << 3)) != 0u; /* FR.BUSY */
}
#else
static inline int uart_full(void) {
    return (*uart_reg(0x14) & (1u << 5)) == 0u; /* LSR.THRE */
}
static inline int uart_busy(void) {
    return (*uart_reg(0x14) & (1u << 6)) == 0u; /* LSR.TEMT */
}
#endif

static void uart_putc(char c) {
    while (uart_full()) {
    }
    *uart_reg(0) = (uint8_t)c;
}

static void uart_puts(const char *s) {
    for (; *s; ++s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s);
    }
}

static inline void uart_hex(uint64_t v) {
    uart_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
        uart_putc("0123456789abcdef"[(v >> shift) & 15u]);
}

static inline void uart_flush(void) {
    while (uart_busy()) {
    }
}

#endif /* MALUM_RK3588_UART_H */
