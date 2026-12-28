/* SPDX-License-Identifier: MIT */
/* Interrupt delivery on the Pi, for comparing malum_native_irq=1 and =0 on one image.
 *
 *   clang -O2 -o irqbench irqbench.c -framework IOKit -framework CoreFoundation
 *   ./irqbench [idle seconds, default 25] [busy seconds, default 25]
 *
 * Two phases, idle and with every core busy. In each, one thread sleeps 5 ms at a time and records how late it
 * wakes. Needs an image booted with malum_hb=1 for the interrupt counters (MalumPi5Status, MalumInterrupts);
 * the sleep and idle figures work without it. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

enum { kCpus = 4, kMaxSamples = 200000 };

/* InterruptStats in drivers/bcm2712/freeze_probe.hpp. */
struct stats {
    uint64_t uptime_us;
    struct {
        uint64_t mode, relayed, wfi_traps, irqs;
    } cpu[kCpus];
    uint64_t usb_lost[2], noirq, late, overdue;
};

struct ticks {
    uint64_t idle, total;
};

static double samples[kMaxSamples];
static volatile int spinning;

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int read_stats(struct stats *out) {
    io_service_t svc =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MalumPi5Status"));
    if (!svc) return 0;
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR("MalumInterrupts"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    int ok = v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength(v) == sizeof(*out);
    if (ok) memcpy(out, CFDataGetBytePtr(v), sizeof(*out));
    if (v) CFRelease(v);
    return ok;
}

/* The kext refreshes the property once a second: wait for the next one, so both ends of a phase are fresh. */
static int fresh_stats(struct stats *out) {
    struct stats first;
    if (!read_stats(&first)) return 0;
    for (int i = 0; i < 300; ++i) {
        usleep(20000);
        if (read_stats(out) && out->uptime_us != first.uptime_us) return 1;
    }
    return 0;
}

static struct ticks read_ticks(void) {
    struct ticks t = {0, 0};
    natural_t n = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t count = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &count) != KERN_SUCCESS)
        return t;
    const processor_cpu_load_info_t load = (processor_cpu_load_info_t)info;
    for (natural_t i = 0; i < n; ++i)
        for (int s = 0; s < CPU_STATE_MAX; ++s) {
            t.total += load[i].cpu_ticks[s];
            if (s == CPU_STATE_IDLE) t.idle += load[i].cpu_ticks[s];
        }
    vm_deallocate(mach_task_self(), (vm_address_t)info, count * sizeof(*info));
    return t;
}

static void *spin(void *arg) {
    volatile uint64_t x = 1;
    while (spinning)
        x = x * 6364136223846793005ull + 1;
    return arg;
}

static int by_value(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void phase(const char *name, int seconds) {
    struct stats a, b;
    const int have = fresh_stats(&a);
    const struct ticks ta = read_ticks();
    const uint64_t end = now_ns() + (uint64_t)seconds * 1000000000ull;
    int n = 0;
    while (now_ns() < end && n < kMaxSamples) {
        const struct timespec five = {0, 5000000};
        const uint64_t start = now_ns();
        nanosleep(&five, NULL);
        samples[n++] = (double)(now_ns() - start) / 1e6 - 5.0;
    }
    const struct ticks tb = read_ticks();
    const int have2 = have && fresh_stats(&b);
    qsort(samples, (size_t)n, sizeof(samples[0]), by_value);
    printf("%s: 5 ms sleep late by  median %.3f ms  p99 %.3f ms  max %.3f ms  (n=%d)\n", name, samples[n / 2],
           samples[(int)((n - 1) * 0.99)], samples[n - 1], n);
    if (tb.total > ta.total)
        printf("%s: CPU use %.1f%% of all cores\n", name,
               100.0 - 100.0 * (double)(tb.idle - ta.idle) / (double)(tb.total - ta.total));
    if (!have2) {
        printf("%s: no MalumInterrupts property (boot with malum_hb=1)\n", name);
        return;
    }
    const double s = (double)(b.uptime_us - a.uptime_us) / 1e6;
    uint64_t irqs = 0, relayed = 0, traps = 0;
    printf("%s: interrupts/s per core ", name);
    for (int i = 0; i < kCpus; ++i) {
        irqs += b.cpu[i].irqs - a.cpu[i].irqs;
        relayed += b.cpu[i].relayed - a.cpu[i].relayed;
        traps += b.cpu[i].wfi_traps - a.cpu[i].wfi_traps;
        printf(" %.0f", (double)(b.cpu[i].irqs - a.cpu[i].irqs) / s);
    }
    printf("  total %.0f/s\n", (double)irqs / s);
    printf("%s: relayed by EL2 %llu  WFI traps %.0f/s  pending but not seen %llu  timer overdue %llu\n", name,
           (unsigned long long)relayed, (double)traps / s, (unsigned long long)(b.noirq - a.noirq),
           (unsigned long long)(b.overdue - a.overdue));
    for (int c = 0; c < 2; ++c) {
        if (b.usb_lost[c] == ~0ull)
            printf("%s: xHCI%d has no interrupt on this image (polled driver)\n", name, c);
        else
            printf("%s: xHCI%d interrupts lost %llu (%llu since boot)\n", name, c,
                   (unsigned long long)(b.usb_lost[c] - a.usb_lost[c]), (unsigned long long)b.usb_lost[c]);
    }
}

int main(int argc, char **argv) {
    const int idle_s = argc > 1 ? atoi(argv[1]) : 25, busy_s = argc > 2 ? atoi(argv[2]) : 25;
    if (idle_s < 1 || busy_s < 1) {
        fprintf(stderr, "usage: irqbench [idle seconds] [busy seconds]\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct stats st;
    if (read_stats(&st)) {
        int native = 0;
        printf("mode:");
        for (int i = 0; i < kCpus; ++i) {
            const uint64_t m = st.cpu[i].mode;
            native += (m & 1u) != 0;
            printf(" cpu%d=%s(%#llx)", i,
                   (m & 1u)   ? "native"
                   : (m & 2u) ? "relay-forced"
                              : "relay-FALLBACK",
                   (unsigned long long)m);
        }
        printf("  -> %s\n", native == kCpus ? "NATIVE" : native ? "MIXED" : "RELAY");
    }
    phase("idle", idle_s);

    int cpus = kCpus;
    size_t len = sizeof(cpus);
    sysctlbyname("hw.ncpu", &cpus, &len, NULL, 0);
    pthread_t threads[64];
    if (cpus > 64) cpus = 64;
    int started = 0;
    spinning = 1;
    for (int i = 0; i < cpus; ++i)
        started += pthread_create(&threads[started], NULL, spin, NULL) == 0;
    sleep(1);
    phase("busy", busy_s);
    spinning = 0;
    for (int i = 0; i < started; ++i)
        pthread_join(threads[i], NULL);
    return 0;
}
