// SPDX-License-Identifier: MIT
/* The driver's waits for CSTS with a clock that only moves when the driver waits, so the limits are exact:
 * test_nvme_gone_drive.py cuts wait_us_until(), wait_csts_ready() and shutdown_notify() out of the sources. */
#include "quiesce_policy.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <utility>

namespace quiesce = malum::quiesce;

namespace {
int g_failures = 0;
#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL line %d: %s (%llu us)\n", __LINE__, #cond,                            \
                         static_cast<unsigned long long>(g_now));                                            \
            ++g_failures;                                                                                    \
        }                                                                                                    \
    } while (0)

constexpr uint32_t kRegCc = 0x14u, kRegCsts = 0x1Cu, kOnes = 0xFFFFFFFFu;
constexpr uint64_t kSecond = 1000000u;

uint64_t g_now = 0u;
std::function<uint32_t(uint64_t)> g_csts; /* what the drive's CSTS reads at a time */
uint32_t g_cc = 0u, g_stopped = 0u, g_failed = 0u;

uint64_t now_usec() {
    return g_now;
}
void kpi_IODelay(unsigned us) {
    g_now += us;
}
template <typename... A> void klog(const char *, A...) {}

struct Lock {};
struct Bar {
    uint32_t rd32(uint32_t at) const { return at == kRegCsts ? g_csts(g_now) : at == kRegCc ? g_cc : 0u; }
    void wr32(uint32_t at, uint32_t v) const {
        if (at == kRegCc) g_cc = v;
    }
};
struct NvmeDriver {
    Lock *lock;
    Bar bar0;
    uint32_t timeout_ms;
    bool online, dma_stop_pending;
    struct {
        bool online;
    } info;
    struct {
        void fail_issued() { ++g_failed; }
    } io;
    uint8_t controller_id[4096];
};
NvmeDriver *g_nvme = nullptr;

namespace platform {
struct ScopedIoLock {
    explicit ScopedIoLock(Lock *) {}
    ~ScopedIoLock() {}
};
void dsb_sy() {}
#include "wait_us_until.inc"
} // namespace platform

bool driver_online(const NvmeDriver &d) {
    return d.online;
}
uint32_t read_le32(const uint8_t *p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
bool stop_dma_and_end_io_locked(NvmeDriver &) {
    ++g_stopped;
    return true;
}
void reset_tail_pace_locked(NvmeDriver &) {}
void wake_offline_waiters_locked(NvmeDriver &) {}
void wake_done_locked(NvmeDriver &) {}
void reap_io_locked(NvmeDriver &) {}
void drain_io(NvmeDriver &, uint64_t) {}

#include "nvme_gone_drive.inc"

/* One wait from time 0 on. The end is right to one step: 100 us for a reset, 1 ms for the shutdown. */
struct Outcome {
    bool reached;
    uint64_t us;
};
Outcome reset(bool ready, uint32_t timeout_ms, std::function<uint32_t(uint64_t)> csts) {
    static NvmeDriver d;
    d.timeout_ms = timeout_ms;
    g_now = 0u;
    g_csts = std::move(csts);
    const bool reached = wait_csts_ready(d, ready);
    return {reached, g_now};
}
Outcome shutdown(uint32_t rtd3e_us, std::function<uint32_t(uint64_t)> csts) {
    static NvmeDriver d;
    d.online = true;
    std::memcpy(d.controller_id + quiesce::kNvmeIdRtd3eOffset, &rtd3e_us, sizeof(rtd3e_us));
    g_nvme = &d;
    g_now = 0u;
    g_cc = 1u;
    g_stopped = g_failed = 0u;
    g_csts = std::move(csts);
    const bool reached = shutdown_notify();
    CHECK(((g_cc >> 14) & 3u) == 1u && !d.online);
    CHECK(g_stopped == (reached ? 0u : 1u) && g_failed == (reached ? 1u : 0u));
    return {reached, g_now};
}
bool about(uint64_t us, uint64_t want, uint64_t step) {
    return us >= want && us <= want + step;
}

void resets() {
    for (const bool ready : {false, true}) {
        const uint32_t before = ready ? 0u : 1u, after = ready ? 1u : 0u;
        /* Gone from the start, or after a while. */
        Outcome o = reset(ready, 60000u, [](uint64_t) { return kOnes; });
        CHECK(!o.reached && about(o.us, kSecond, 100u));
        o = reset(ready, 60000u, [=](uint64_t t) { return t < 7u * kSecond ? before : kOnes; });
        CHECK(!o.reached && about(o.us, 8u * kSecond, 100u));
        /* All ones for just under a second, then it's there and done, or there and still busy. */
        o = reset(ready, 60000u, [=](uint64_t t) { return t < kSecond - 100u ? kOnes : after; });
        CHECK(o.reached && about(o.us, kSecond - 100u, 100u));
        o = reset(ready, 60000u, [=](uint64_t t) {
            return t < kSecond - 100u ? kOnes : t < 59u * kSecond ? before : after;
        });
        CHECK(o.reached && about(o.us, 59u * kSecond, 100u));
        /* All ones for 900 ms of every second: more than half a minute, but never without a break. */
        o = reset(ready, 60000u, [=](uint64_t t) {
            return t >= 40u * kSecond ? after : t % kSecond < 900000u ? kOnes : before;
        });
        CHECK(o.reached && about(o.us, 40u * kSecond, 100u));
        /* Slow, but healthy: it gets all of CAP.TO and not more. */
        for (const uint32_t ms : {500u, 7500u, 60000u, 127500u}) {
            const uint64_t limit = ms * 1000ull;
            o = reset(ready, ms, [=](uint64_t t) { return t < limit - 100u ? before : after; });
            CHECK(o.reached && about(o.us, limit - 100u, 100u));
            o = reset(ready, ms, [=](uint64_t) { return before; });
            CHECK(!o.reached && about(o.us, limit, 100u));
        }
        /* Less time than a second stays less. */
        o = reset(ready, 500u, [](uint64_t) { return kOnes; });
        CHECK(!o.reached && about(o.us, 500000u, 100u));
    }
    /* A fatal error is still a drive that's there: as before, it has until CAP.TO. */
    Outcome o = reset(true, 7500u, [](uint64_t) { return 3u; });
    CHECK(!o.reached && about(o.us, 7500000u, 100u));
}

void shutdowns() {
    constexpr uint32_t kRunning = 1u, kBusy = 5u, kDone = 9u;
    Outcome o = shutdown(0u, [](uint64_t t) { return t ? kOnes : kRunning; });
    CHECK(!o.reached &&
          about(o.us, kSecond + 1000u, 1000u)); /* the first look that reads all ones is at 1 ms */
    o = shutdown(0u, [](uint64_t t) {
        return !t ? kRunning : t < 900000u ? kOnes : t < 4900000u ? kBusy : kDone;
    });
    CHECK(o.reached && about(o.us, 4900000u, 1000u));
    o = shutdown(0u, [](uint64_t) { return kBusy; });
    CHECK(!o.reached && about(o.us, 5u * kSecond, 1000u));
    o = shutdown(10000000u, [](uint64_t t) { return t < 9900000u ? kBusy : kDone; });
    CHECK(o.reached && about(o.us, 9900000u, 1000u));
}
} // namespace

int main() {
    resets();
    shutdowns();
    if (!g_failures) std::puts("nvme_gone_drive: all checks passed");
    return g_failures ? 1 : 0;
}
