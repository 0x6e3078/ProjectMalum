/* Exercise the actual BL31 hook with scripted BCM2712 register reads. */
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>

#define ULL(x) x##ULL
#define RPI_IO_BASE 0x1000000000ULL
#define RPI4_LOCAL_CONTROL_PRESCALER 0x107c280008ULL
#define ERROR(...) ((void)0)
#define NOTICE(...) ((void)0)
#define panic() longjmp(halted, 1)

static jmp_buf halted;
static uint32_t timer, step, prescaler;
static uint64_t ticks, delta;
static int pending;

static void check(int ok) {
    if (!ok) abort();
}

static void mmio_write_32(uint64_t reg, uint32_t value) {
    check(reg == 0x107c280008ULL);
    pending = 1;
    prescaler = value;
}

static void dsbsy(void) {
    pending = 0;
}

static void isb(void) {}

static uint32_t mmio_read_32(uint64_t reg) {
    check(reg == 0x107c003004ULL && !pending);
    timer += step;
    return timer;
}

static uint64_t read_cntpct_el0(void) {
    ticks += delta;
    return ticks;
}

#include "rpi5_setup.c"

static void measure(uint32_t us_step, uint64_t tick_delta, int success) {
    timer = UINT32_MAX - 100U;
    step = us_step;
    ticks = 0;
    delta = tick_delta;
    prescaler = 0;
    if (setjmp(halted) == 0) {
        plat_rpi_bl31_custom_setup();
        check(success && plat_get_syscnt_freq2() == 24000000U);
    } else {
        check(!success);
    }
    check(prescaler == 0x38e38e39U);
}

int main(void) {
    measure(1, 240000, 1);
    measure(1, 238801, 1);
    measure(1, 241199, 1);
    measure(1, 238800, 0);
    measure(1, 241200, 0);
    measure(1, 540000, 0);
    measure(1, 0, 0);
    measure(0, 0, 0);
    measure(10101, 242424, 0);
    return 0;
}
