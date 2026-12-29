/* Host test for boards/raspberry-pi-5/boot/spi_relay.h: neighbouring interrupts set from four threads at once. */
#include "spi_relay.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

enum { kThreads = 4, kRounds = 1000000, kBase = 304 };

static volatile uint8_t relay[SPI_RELAY_LIMIT], gicd[0x1000];
static int lost[kThreads];
static atomic_int waiting; /* macOS has no pthread_barrier_t */

/* Each thread owns one INTID; all four share one ITARGETSR word. A lost update shows up in the owner's byte. */
static void *owner(void *arg) {
    const unsigned n = (unsigned)(uintptr_t)arg, intid = kBase + n;
    atomic_fetch_add(&waiting, 1);
    while (atomic_load(&waiting) < kThreads)
        sched_yield();
    for (int i = 0; i < kRounds; ++i) {
        const int on = i & 1;
        gicd[GICD_ITARGETSR + intid] = 1;
        spi_relay_set(relay, gicd, intid, on);
        if (spi_relay_enabled(relay, intid) != on) ++lost[n];
        if (gicd[GICD_ITARGETSR + intid] != (on ? GIC_ALL_CORES : 1)) ++lost[n];
    }
    return 0;
}

int main(void) {
    CHECK(spi_relay_set(relay, gicd, 31, 1) == -2);
    CHECK(spi_relay_set(relay, gicd, 512, 1) == -2);
    CHECK(spi_relay_set(relay, gicd, (1ULL << 32) + 306, 1) == -2);
    CHECK(!spi_relay_enabled(relay, 27) && !spi_relay_enabled(relay, 512) && !spi_relay_enabled(relay, 1023));

    memset((void *)gicd, 1, sizeof gicd);
    CHECK(spi_relay_set(relay, gicd, 306, 1) == 0 && spi_relay_set(relay, gicd, 308, 1) == 0);
    for (unsigned i = 0; i < SPI_RELAY_LIMIT; ++i)
        CHECK(spi_relay_enabled(relay, i) == (i == 306 || i == 308));
    for (unsigned i = 0; i < sizeof gicd; ++i)
        CHECK(gicd[i] == (i == GICD_ITARGETSR + 306 || i == GICD_ITARGETSR + 308 ? GIC_ALL_CORES : 1));
    CHECK(spi_relay_set(relay, gicd, 306, 0) == 0);
    CHECK(!spi_relay_enabled(relay, 306) && spi_relay_enabled(relay, 308));
    CHECK(gicd[GICD_ITARGETSR + 306] == GIC_ALL_CORES);

    pthread_t threads[kThreads];
    for (uintptr_t n = 0; n < kThreads; ++n)
        CHECK(pthread_create(&threads[n], 0, owner, (void *)n) == 0);
    for (int n = 0; n < kThreads; ++n)
        pthread_join(threads[n], 0);
    for (int n = 0; n < kThreads; ++n)
        CHECK(lost[n] == 0);
    puts("PASS");
    return 0;
}
