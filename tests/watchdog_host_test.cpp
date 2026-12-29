// SPDX-License-Identifier: MIT
/* The hardware watchdog's rules (drivers/bcm2712/watchdog_bcm2712.hpp) against a model of the two register blocks, and
 * the start and stop from watchdog_bcm2712.cpp, which test_watchdog.py cuts out into watchdog_start.inc. */
#include "watchdog_bcm2712.hpp"

#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

using namespace malum::watchdog;

namespace {

uint64_t g_us; /* the time of the whole model */
bool g_map_works = true;

struct Block {
    uint32_t control = 0x112u, countdown = 0u; /* control: another action is selected */
    uint64_t counting_since = 0u;
    uint32_t compare = 0u;
    uint64_t compare_at = ~0ull; /* when the counter reaches it */
    unsigned refills = 0u, writes = 0u;

    bool map(uint64_t, size_t) { return g_map_works; }
    uint32_t rd32(uint32_t offset) const {
        if (offset == kCounter) return static_cast<uint32_t>(g_us);
        return offset == kControl ? control : 0u;
    }
    void wr32(uint32_t offset, uint32_t value) {
        ++writes;
        if (offset == kCompare) {
            compare = value;
            compare_at = g_us + static_cast<uint32_t>(value - static_cast<uint32_t>(g_us));
        } else if (offset == kControl || offset == kCountdown) {
            assert((value & 0xff000000u) == kPassword); /* ignored without it */
            if (offset == kControl) {
                assert((value & 0x00ffffffu & ~kActionMask) == (control & ~kActionMask));
                control = value & 0x00ffffffu;
            } else {
                assert((value & 0x00f00000u) == 0u); /* 20 bits */
                countdown = value & 0xfffffu;
                counting_since = g_us;
                ++refills;
            }
        } else {
            assert(offset == kStatus && value == kMatch);
        }
    }
    bool resets() const {
        return (control & kActionMask) == kFullReset && (g_us - counting_since) * 65536u >= countdown * 1000000ull;
    }
};

using Dog = Watchdog<Block>;

/* Runs `seconds` in steps of 10 ms. Each callback says whether interrupts and the thread get through at that time.
 * Returns the time of the reset, or 0. */
template <class Interrupts, class Threads>
double run(Dog &dog, double seconds, Interrupts interrupts, Threads threads) {
    const uint64_t begin = g_us;
    uint64_t thread_due = g_us;
    while (g_us - begin < static_cast<uint64_t>(seconds * 1e6)) {
        g_us += 10000u;
        const double t = static_cast<double>(g_us - begin) / 1e6;
        if (dog.power.resets()) return t;
        if (g_us >= dog.timer.compare_at && interrupts(t)) dog.interrupt();
        if (g_us >= thread_due && threads(t)) {
            dog.thread();
            thread_due = g_us + kThreadPeriodMs * 1000u;
        }
    }
    return 0.0;
}

const auto always = [](double) { return true; };
const auto never = [](double) { return false; };

void begin(Dog &dog) {
    dog.schedule(1000u);
    g_us += 1000u;
    dog.interrupt(); /* start_all() waits for the first one */
    dog.arm();
}

void test_normal_work() {
    g_us = 0xffffffffull - 5000000u; /* the counter overflows on the way, and again after 71 minutes */
    Dog dog;
    begin(dog);
    assert(run(dog, 4 * 3600, always, always) == 0.0);
    assert(dog.interrupts() > 14000u && dog.interrupt_gap_ms() < 1100u && dog.thread_gap_ms() < 5100u);
}

/* Very busy: threads get through for a moment every 100 s, interrupts are off for 10 s of every 20 s. */
void test_busy() {
    Dog dog;
    begin(dog);
    assert(run(dog, 3600, [](double t) { return static_cast<int>(t) % 20 >= 10; },
               [](double t) { return static_cast<int>(t) % 100 == 99; }) == 0.0);
    assert(dog.interrupt_gap_ms() > 9000u && dog.thread_gap_ms() > 90000u); /* what the log line would tell */
}

void test_one_of_them_is_enough() {
    Dog interrupts_only, thread_only;
    begin(interrupts_only);
    assert(run(interrupts_only, 119, always, never) == 0.0);
    begin(thread_only);
    assert(run(thread_only, 3600, never, always) == 0.0);
}

void test_frozen() {
    for (double at : {0.5, 60.0, 61.9, 4400.0}) {
        Dog dog;
        begin(dog);
        const auto until = [at](double t) { return t < at; };
        const double reset = run(dog, at + 60, until, until);
        assert(reset > at + 13.9 && reset < at + 15.1);
    }
}

void test_interrupts_without_threads() {
    Dog dog;
    begin(dog);
    const double reset = run(dog, 1000, always, [](double t) { return t < 300; });
    assert(reset > 300 + 114 + 14 && reset < 300 + 120 + 15.1);
}

void test_not_started() {
    Dog dog;
    dog.schedule(1000u);
    assert(run(dog, 600, always, always) == 0.0 && dog.power.writes == 0u);
    /* The full countdown before the action: the old value could reset at once. */
    g_us += 1000000u;
    dog.power.countdown = 1u;
    dog.arm();
    assert(!dog.power.resets() && dog.power.countdown == 15u * 65536u && dog.power.control == 0x122u);
}

void test_stop() {
    Dog dog;
    begin(dog);
    run(dog, 100, always, always);
    dog.stop();
    const unsigned before = dog.power.writes;
    const double reset = run(dog, 60, always, always); /* nothing got to the firmware */
    assert(reset > 13.9 && reset < 15.1 && dog.power.writes == before);
}

void test_words() {
    const char *off = "malum_watchdog=0";
    for (const char *yes : {"malum_watchdog=0", "a malum_watchdog=0 b", "root=PARTUUID=x malum_watchdog=0\n",
                            "malum_watchdog=1 malum_watchdog=0", "\tmalum_watchdog=0\r\n"})
        assert(has_word(yes, off));
    for (const char *no : {"", " ", "malum_watchdog=1", "malum_watchdog=00", "malum_watchdog", "xmalum_watchdog=0",
                           "x=malum_watchdog=0", "malum_watchdog=0x"})
        assert(!has_word(no, off));
    assert(!has_word(nullptr, off));
}

} // namespace

/* What watchdog_bcm2712.cpp uses of the kernel. */
namespace malum {
using MmioRegion = Block;
struct OSObject;
struct IOService {
} g_nub;
std::string g_log;
std::vector<std::string> g_steps;
const char *g_args = "", *g_cmdline = "";
bool g_node = true, g_routed = true, g_arrives = true, g_thread = true;
void (*g_handler)(OSObject *, void *, IOService *, int);
__attribute__((format(printf, 1, 2))) void klog(const char *format, ...) {
    char line[300];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    g_log += line;
}
IOService *take_interrupt(const char *path, int index, void (*handler)(OSObject *, void *, IOService *, int), void *) {
    assert(!strcmp(path, "/arm-io/watchdog") && index == 0);
    g_steps.push_back("take");
    g_handler = handler;
    return g_node ? &g_nub : nullptr;
}
void give_back_interrupt(IOService *nub, int index) {
    assert(nub == &g_nub && index == 0);
    g_steps.push_back("give back");
}
bool relay_spi(uint32_t intid, bool enable) {
    assert(intid == 99u && enable);
    return g_routed;
}
void udelay(uint32_t us) { g_us += us; }
namespace bootdev {
const char *firmware_cmdline() { return g_cmdline; }
} // namespace bootdev
} // namespace malum
const char *kpi_PE_boot_args() { return malum::g_args; }
void kpi_IOSleep(unsigned ms) {
    g_us += ms * 1000u;
    if (malum::g_arrives) malum::g_handler(nullptr, nullptr, &malum::g_nub, 0);
}
void *kpi_IOCreateThread(void (*)(void *), void *) { return malum::g_thread ? &malum::g_nub : nullptr; }

#include "watchdog_start.inc"

namespace {

void again() {
    g_dog = Watchdog<Block>{};
    g_started = false;
    malum::g_log.clear();
    malum::g_steps.clear();
}

void test_start_and_stop() {
    using namespace malum;
    again();
    start();
    assert(g_log.find("] on:") != std::string::npos && (g_dog.power.control & kActionMask) == kFullReset);
    const unsigned refills = g_dog.power.refills;
    start(); /* XNU looked for the disk again */
    assert(g_dog.power.refills == refills && g_steps.size() == 1u);
    stop();
    g_handler(nullptr, nullptr, &g_nub, 0);
    assert(g_dog.power.refills == refills);

    struct {
        const char *reason;
        void (*with)(bool broken);
        bool gives_back;
    } const cases[] = {
        {"malum_watchdog=0", [](bool b) { g_args = b ? "-v malum_watchdog=0" : ""; }, false},
        {"malum_watchdog=0", [](bool b) { g_cmdline = b ? "root=x malum_watchdog=0\n" : ""; }, false},
        {"no registers", [](bool b) { g_map_works = !b; }, false},
        {"no interrupt in the device tree", [](bool b) { g_node = !b; }, false},
        {"its interrupt doesn't arrive", [](bool b) { g_routed = !b; }, true},
        {"its interrupt doesn't arrive", [](bool b) { g_arrives = !b; }, true},
        {"no thread", [](bool b) { g_thread = !b; }, true},
    };
    for (const auto &c : cases) {
        again();
        c.with(true);
        start();
        c.with(false);
        assert(g_log.find(std::string("off (") + c.reason) != std::string::npos);
        assert(g_dog.power.writes == 0u); /* the countdown never starts */
        assert((!g_steps.empty() && g_steps.back() == "give back") == c.gives_back);
        stop(); /* harmless */
        assert(g_dog.power.writes == 0u);
    }
}

} // namespace

int main() {
    test_normal_work();
    test_busy();
    test_one_of_them_is_enough();
    test_frozen();
    test_interrupts_without_threads();
    test_not_started();
    test_stop();
    test_words();
    test_start_and_stop();
    puts("watchdog: PASS");
}
