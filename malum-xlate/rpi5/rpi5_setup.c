/*
 * Copyright (c) 2024, Mario Bălănică <mariobalanica02@gmail.com>
 * Copyright (c) 2026 pectin contributors
 * SPDX-License-Identifier: BSD-3-Clause AND MIT
 *
 * BCM2712 counter calibration adapted from Pectin 0e524ef, third_party/tf-a.
 */
#include <stdint.h>

#include <arch_helpers.h>
#include <common/debug.h>
#include <lib/mmio.h>
#include <plat/common/platform.h>
#include <platform_def.h>
#include <rpi_hw.h>
#include <rpi_shared.h>

#define SYSTIMER_CLO (RPI_IO_BASE + ULL(0x7c003004))
#define MEASURE_US 10000U
#define APPLE_HZ 24000000U
#define PRESCALER_24MHZ 0x38e38e39U /* round(2^31 * 24 / 54) */

static unsigned int counter_hz;

/*
 * BL31 runs this once on the primary core before PSCI initialises CNTFRQ.
 * The 1 MHz system timer is independent of the ARM local prescaler. Subtract
 * CLO modulo 2^32 and bound polls even if both counters stop.
 */
static int counter_matches(unsigned int hz) {
    uint32_t start_us = mmio_read_32(SYSTIMER_CLO);
    isb();
    uint64_t start_ticks = read_cntpct_el0();

    for (unsigned int poll = 0; poll < 1000000U; ++poll) {
        uint32_t elapsed = mmio_read_32(SYSTIMER_CLO) - start_us;
        if (elapsed < MEASURE_US) continue;
        isb();
        uint64_t ticks = read_cntpct_el0() - start_ticks;
        if (elapsed > MEASURE_US + 100U) return 0;
        uint64_t expected = (uint64_t)elapsed * hz / 1000000U;
        return ticks > expected - expected / 200U && ticks < expected + expected / 200U;
    }
    return 0;
}

void plat_rpi_bl31_custom_setup(void) {
    /* TF-A maps the BCM2712 peripheral window as secure Device memory. */
    mmio_write_32(RPI4_LOCAL_CONTROL_PRESCALER, PRESCALER_24MHZ);
    dsbsy();
    if (!counter_matches(APPLE_HZ)) {
        ERROR("Malum: 24 MHz counter verification failed\n");
        panic();
    }
    counter_hz = APPLE_HZ;
    NOTICE("Malum: verified counter %u Hz\n", counter_hz);
}

unsigned int plat_get_syscnt_freq2(void) {
    return counter_hz;
}
