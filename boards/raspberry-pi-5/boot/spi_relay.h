/* SPDX-License-Identifier: MIT */
/* Which GIC-400 SPIs malum_el2.c relays to EL1, and their routing to all four cores.
 *
 * Drivers on different cores set neighbouring interrupts at the same time (SDIO2 is INTID 306, the
 * Bluetooth UART 308). Nothing turns EL2's MMU on, and with it off exclusives and LSE atomics aren't
 * dependable. So nothing here reads, modifies and writes: each INTID has its own byte, and
 * GICD_ITARGETSR takes byte accesses. */
#ifndef MALUM_SPI_RELAY_H
#define MALUM_SPI_RELAY_H
#include <stdint.h>

#define SPI_RELAY_FIRST 32u
#define SPI_RELAY_LIMIT 512u
#define GICD_ITARGETSR 0x800u
#define GIC_ALL_CORES 0x0fu

/* 0, or -2 when intid isn't an SPI the table covers. Disabling leaves the routing alone. */
static inline int64_t spi_relay_set(volatile uint8_t *relay, volatile uint8_t *gicd, uint64_t intid,
                                    int enable) {
    if (intid < SPI_RELAY_FIRST || intid >= SPI_RELAY_LIMIT) return -2;
    relay[intid] = enable ? 1u : 0u;
    if (enable) gicd[GICD_ITARGETSR + intid] = GIC_ALL_CORES;
    return 0;
}

static inline int spi_relay_enabled(const volatile uint8_t *relay, uint32_t intid) {
    return intid >= SPI_RELAY_FIRST && intid < SPI_RELAY_LIMIT && relay[intid] != 0u;
}
#endif
