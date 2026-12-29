/* SPDX-License-Identifier: MIT */
/* The countdown of the BCM2712's watchdog, for the wait after a kernel panic (panic_restart.h). The kext starts it
 * and explains it: drivers/bcm2712/watchdog_bcm2712.hpp, with the sources of the numbers. If it never started,
 * the countdown resets nothing. */
#ifndef PI5_WATCHDOG_H
#define PI5_WATCHDOG_H

#define PI5_WDOG_PA 0x107d200024ULL
#define PI5_WDOG_FULL 0x5a0f0000u /* the password, and 15 seconds of 65536 ticks */
#endif
