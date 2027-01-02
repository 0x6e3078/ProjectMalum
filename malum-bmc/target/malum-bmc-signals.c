/* Optional userspace GPIO producer for the MalumRP1GPIO service.
 * No kernel hooks, launch daemon, or automatic power actions.
 */
#include "../../malum-kext/RP1IO.h"
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { Heartbeat = 17, Request = 27, PanicMarker = 22, TraceA = 23, TraceB = 24 };
static volatile sig_atomic_t stopping;
static void stop(int sig) {
    (void)sig;
    stopping = 1;
}

static int rpc_raw(io_connect_t c, unsigned op, RP1Request req, RP1Reply *reply, IOReturn *rc_out) {
    RP1Reply out = {0};
    req.version = RP1Version;
    size_t size = sizeof(out);
    IOReturn rc = IOConnectCallStructMethod(c, op, &req, sizeof(req), &out, &size);
    if (rc_out) *rc_out = rc;
    if (rc || size != sizeof(out) || out.version != RP1Version) return -1;
    if (reply) *reply = out;
    return 0;
}

static int rpc(io_connect_t c, unsigned op, RP1Request req, RP1Reply *reply) {
    IOReturn rc = kIOReturnSuccess;
    if (rpc_raw(c, op, req, reply, &rc)) {
        fprintf(stderr, "RP1 op %u GPIO %u failed: 0x%x\n", op, req.target, rc);
        return -1;
    }
    return 0;
}

static int claim(io_connect_t c, unsigned pin, bool output) {
    return rpc(c, RP1Claim,
               (RP1Request){.target = pin,
                            .direction = output ? RP1Output : RP1Input,
                            .bias = output ? RP1NoPull : RP1PullUp},
               NULL);
}

static int set(io_connect_t c, unsigned pin, bool level) {
    return rpc(c, RP1Write, (RP1Request){.target = pin, .level = level}, NULL);
}

static uint64_t now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000 + (unsigned)t.tv_nsec / 1000000;
}

static void sleep_ms(unsigned ms) {
    struct timespec rem = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000};
    while (!stopping && nanosleep(&rem, &rem) && errno == EINTR) {
    }
}

static int monitor(io_connect_t c) {
    // GPIO27 is claimed input first. A request held at startup is not accepted.
    if (claim(c, Request, false) || claim(c, Heartbeat, true)) return -1;
    RP1Reply r;
    if (rpc(c, RP1Read, (RP1Request){.target = Request}, &r)) return -1;
    bool armed = r.level != 0, level = false;
    IOReturn watch_rc = kIOReturnSuccess;
    bool use_irq = rpc_raw(c, RP1Watch, (RP1Request){.target = Request, .level = 1}, NULL, &watch_rc) == 0;
    if (use_irq) {
        // Drain any stale edges captured before the monitor loop starts.
        (void)rpc_raw(c, RP1Edges, (RP1Request){.target = Request, .timeoutMs = 0}, &r, NULL);
    }
    uint64_t next = now_ms(), count = 0;
    printf("{\"event\":\"monitor_ready\",\"schema\":1,\"watch_mode\":\"%s\"}\n", use_irq ? "irq" : "poll");
    fflush(stdout);
    while (!stopping) {
        uint64_t now = now_ms();
        if (now >= next) {
            level = !level;
            if (set(c, Heartbeat, level)) return -1;
            next = now + 500;
        }
        if (use_irq) {
            uint64_t rem = next > now ? (next - now) : 1;
            if (rem > 500) rem = 500;
            IOReturn erc = kIOReturnSuccess;
            if (rpc_raw(c, RP1Edges, (RP1Request){.target = Request, .timeoutMs = (uint32_t)rem}, &r, &erc)) {
                if (stopping || erc == kIOReturnAborted) break;
                fprintf(stderr, "RP1Edges GPIO %u failed: 0x%x\n", Request, erc);
                return -1;
            }
            if ((r.edges & RP1Falling) && armed) {
                armed = false;
                printf("{\"event\":\"diagnostic_request\",\"sequence\":%llu,\"monotonic_ms\":%llu,\"mode\":"
                       "\"irq\"}\n",
                       (unsigned long long)++count, (unsigned long long)now_ms());
                fflush(stdout);
            }
            if (r.edges & RP1Rising) armed = true;
            if (!armed) {
                if (rpc(c, RP1Read, (RP1Request){.target = Request}, &r)) return -1;
                if (r.level) armed = true;
            }
        } else {
            if (rpc(c, RP1Read, (RP1Request){.target = Request}, &r)) return -1;
            if (r.level)
                armed = true;
            else if (armed) {
                armed = false;
                printf("{\"event\":\"diagnostic_request\",\"sequence\":%llu,\"monotonic_ms\":%llu,\"mode\":"
                       "\"poll\"}\n",
                       (unsigned long long)++count, (unsigned long long)now);
                fflush(stdout);
            }
            sleep_ms(50);
        }
    }
    if (use_irq) (void)rpc_raw(c, RP1Watch, (RP1Request){.target = Request, .level = 0}, NULL, NULL);
    return set(c, Heartbeat, false);
}

// Deliberate fixture only. The marker is NOT evidence of an actual kernel panic.
static int marker_test(io_connect_t c) {
    if (claim(c, PanicMarker, true) || claim(c, TraceA, true) || claim(c, TraceB, true)) return -1;
    puts("{\"event\":\"marker_test\",\"panic_is_synthetic\":true}");
    fflush(stdout);
    sleep_ms(1000);
    if (stopping) return 0;
    if (set(c, PanicMarker, true)) return -1;
    bool level = false;
    for (int i = 0; !stopping && i < 8; ++i) {
        level = !level;
        if (set(c, TraceA, level)) return -1;
        sleep_ms(2);
        if (set(c, TraceB, level)) return -1;
        sleep_ms(2);
    }
    sleep_ms(1000);
    return set(c, PanicMarker, false) || set(c, TraceA, false) || set(c, TraceB, false) ? -1 : 0;
}

int main(int argc, char **argv) {
    if (argc != 2 ||
        (strcmp(argv[1], "--check") && strcmp(argv[1], "--monitor") && strcmp(argv[1], "--marker-test"))) {
        fprintf(stderr, "usage: %s --check | --monitor | --marker-test\n", argv[0]);
        return 2;
    }
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL)) return 1;
    io_service_t service =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(RP1_GPIO_SERVICE));
    if (!service) {
        fputs("MalumRP1GPIO unavailable\n", stderr);
        return 1;
    }
    io_connect_t c = 0;
    IOReturn rc = IOServiceOpen(service, mach_task_self(), 0, &c);
    IOObjectRelease(service);
    if (rc || !c) {
        fprintf(stderr, "IOServiceOpen: 0x%x\n", rc);
        return 1;
    }
    int result;
    if (!strcmp(argv[1], "--check")) {
        RP1Reply out;
        const uint32_t mask =
            (1u << Heartbeat) | (1u << Request) | (1u << PanicMarker) | (1u << TraceA) | (1u << TraceB);
        result = rpc(c, RP1Inventory, (RP1Request){0}, &out);
        if (!result) {
            uint32_t conflicts = mask & (out.reserved | out.claimed);
            printf("{\"ok\":%s,\"pin_mask\":%u,\"conflicts\":%u,\"interrupts\":%s}\n",
                   conflicts ? "false" : "true", mask, conflicts, out.interrupts ? "true" : "false");
            if (conflicts) result = -1;
        }
    } else if (!strcmp(argv[1], "--monitor"))
        result = monitor(c);
    else
        result = marker_test(c);
    if (IOServiceClose(c)) result = -1;
    return result ? 1 : 0;
}
