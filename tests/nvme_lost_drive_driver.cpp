// SPDX-License-Identifier: MIT
/* When the kernel panics after the startup drive is lost, with a clock that only moves when the thread sleeps:
 * test_nvme_lost_drive.py cuts lost_drive_thread() and panic_when_lost() out of the driver. */
#include <cstdint>
#include <cstdio>
#include <initializer_list>

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL line %d: %s (lost at %u, panic at %u)\n", __LINE__, #cond, g_lost,    \
                         g_panic);                                                                           \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint32_t kNever = ~0u, kHour = 3600000u;
struct Ended {}; /* a thread that ended, and one that still ran after an hour */
struct StillRuns {};

uint32_t g_now, g_lost, g_down,
    g_moved; /* in ms: now, when the drive goes offline, a shutdown begins, root moves away */
uint32_t g_panic, g_panics, g_threads, g_messages;
bool g_no_thread;
void (*g_run)(void *);

/* What the driver has */
bool g_has_root = false, g_lost_thread_started = false;
void panic_when_lost(bool has_root) noexcept;

bool is_online() {
    return g_now < g_lost;
}
int kpi_get_system_inshutdown() {
    return g_now >= g_down;
}
void kpi_IOSleep(uint32_t ms) {
    for (uint32_t i = 0; i < ms; ++i)
        if (++g_now == g_moved) panic_when_lost(false);
    if (g_now > kHour) throw StillRuns{};
}
[[noreturn]] void kpi_panic(const char *) {
    g_panic = g_now;
    ++g_panics;
    throw Ended{};
}
void kpi_IOExitThread() {
    throw Ended{};
}
void *kpi_IOCreateThread(void (*run)(void *), void *) {
    if (g_no_thread) return nullptr;
    ++g_threads;
    g_run = run;
    return &g_threads;
}
template <typename... A> void klog(const char *, A...) {
    ++g_messages;
}

#include "nvme_lost_drive.inc"

/* A start from this drive, or from another one. True if the kernel panicked. */
bool start(bool has_root, uint32_t lost, uint32_t down = kNever, uint32_t moved = kNever) {
    g_now = g_panics = g_threads = g_messages = 0u;
    g_panic = kNever;
    g_lost = lost;
    g_down = down;
    g_moved = moved;
    g_has_root = g_lost_thread_started = false;
    g_run = nullptr;
    panic_when_lost(has_root);
    panic_when_lost(has_root); /* XNU looked for root again */
    CHECK(g_threads == (has_root && !g_no_thread ? 1u : 0u));
    bool runs = false;
    try {
        if (g_run) g_run(nullptr);
    } catch (const Ended &) {
    } catch (const StillRuns &) {
        runs = true;
    }
    CHECK(runs == (g_run && lost == kNever));
    CHECK(g_panics <= 1u);
    return g_panics != 0u;
}

void all() {
    for (uint32_t lost = 0u; lost < 3000u; ++lost) {
        CHECK(start(true, lost) && g_panic >= lost + 5000u && g_panic <= lost + 6000u);
        CHECK(!start(false, lost));
    }
    CHECK(!start(true, kNever) &&
          !start(false, kNever)); /* the drive answers again after a reset, or never stopped */
    for (uint32_t lost : {0u, 1u, 999u, 1000u, 60500u}) {
        /* A shutdown that took the drive offline itself, or one that began at any time before the panic. */
        CHECK(start(true, lost));
        const uint32_t panic = g_panic;
        for (uint32_t down = lost > 2000u ? lost - 2000u : 0u; down <= panic; ++down)
            CHECK(!start(true, lost, down));
        CHECK(start(true, lost, panic + 1u) && g_panic == panic);
        /* Root couldn't be mounted from this drive, and XNU took another disk. */
        CHECK(!start(true, lost, kNever, lost + 1u) && !start(true, lost, kNever, panic));
    }
    CHECK(!g_messages);
    g_no_thread = true;
    CHECK(!start(true, 0u) && g_messages == 1u);
}
} // namespace

int main() {
    all();
    if (!g_failures) std::puts("nvme_lost_drive: all checks passed");
    return g_failures ? 1 : 0;
}
