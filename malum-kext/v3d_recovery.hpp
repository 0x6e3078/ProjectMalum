#pragma once
#include <stdint.h>

#include "device_memory.hpp"

namespace malum::v3d {

// The system management block remains accessible during reset. Do not query
// the core or hub until the transition has completed.
enum class Transition : uint32_t { Power = 0x400, Reset = 0 };

template <class Registers, class Delay>
bool transition(Registers &sms, Transition action, Delay delay) noexcept {
    const auto offset = static_cast<uint32_t>(action);
    const bool power = action == Transition::Power;
    sms.wr32(offset, power ? (1u << 29) : 4u);
    for (unsigned left = 100000; left; --left) {
        const unsigned phase = sms.rd32(offset) & 15;
        if (power ? phase == 0 : (phase != 0xa && phase != 0xb)) return true;
        delay(1u);
    }
    return false;
}

// Mapping writers publish under the buffer lock. Only the hardware queue
// consumes the notification, immediately before submitting a job. Claim
// before flushing so new mappings published during the wait remain pending.
//
// Changes are counted: memory whose mapping was removed by change n may be freed
// once a flush that began after it has completed (done(n)).
struct MappingChanges {
    bool pending;
    uint64_t published, flushed;

    void publish() noexcept {
        __atomic_add_fetch(&published, 1ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&pending, true, __ATOMIC_RELEASE);
    }
    uint64_t latest() const noexcept { return __atomic_load_n(&published, __ATOMIC_ACQUIRE); }
    DeviceDone done(uint64_t change) const noexcept {
        return DeviceDone::when(__atomic_load_n(&flushed, __ATOMIC_ACQUIRE) >= change);
    }
    bool idle() const noexcept { return !__atomic_load_n(&pending, __ATOMIC_ACQUIRE); }
    template <class Flush> bool synchronize(Flush flush, bool force = false) noexcept {
        if (!__atomic_exchange_n(&pending, false, __ATOMIC_ACQ_REL) && !force) return true;
        const uint64_t covered = latest();
        if (flush()) {
            __atomic_store_n(&flushed, covered, __ATOMIC_RELEASE);
            return true;
        }
        publish();
        return false;
    }
};

// Both controller commands must complete before consumers may use the result.
template <class IssueAndWait> bool finish_writes(IssueAndWait command) noexcept {
    return command(1u << 8, 1u << 8) && command(1u | (2u << 1), 1u);
}

// Reset and retry decisions are serialized by hw_lock. Buffer teardown
// checks blocked() independently under the BO table lock.
struct Recovery {
    bool unavailable;
    uint64_t lastAttempt;
    uint64_t completed, failed;

    bool blocked() const noexcept { return __atomic_load_n(&unavailable, __ATOMIC_ACQUIRE); }

    template <class Reset, class Restore, class Clock>
    bool attempt(Reset reset, Restore restore, Clock clock) noexcept {
        const bool ready = reset() && restore();
        lastAttempt = clock();
        __atomic_store_n(&unavailable, !ready, __ATOMIC_RELEASE);
        __atomic_add_fetch(ready ? &completed : &failed, 1ULL, __ATOMIC_RELAXED);
        return ready;
    }

    template <class Clock, class Retry> bool ready(Clock clock, Retry retry) const noexcept {
        return !blocked() || (clock() - lastAttempt >= 1000000 && retry());
    }
};

// The binner can consume one preallocated region and up to sixteen temporary
// allocations (34 MiB total overflow, covering high-draw 1080p/4K frames).
// A job owns these through rendering, even across a queue handoff.
struct TileReserve {
    enum class State : uint8_t { Free, InUse, Quarantined };
    State state;
    uint32_t address, bytes;
};

struct TileOverflow {
    static constexpr unsigned limit = 16;
    static constexpr unsigned chunk = 2 * 1024 * 1024;
    uint32_t handles[limit];
    unsigned count;
    bool borrowed;

    unsigned regions() const noexcept { return count + unsigned(borrowed); }

    bool borrow(TileReserve &pool) noexcept {
        if (pool.state != TileReserve::State::Free || !pool.address || !pool.bytes || borrowed) return false;
        pool.state = TileReserve::State::InUse;
        borrowed = true;
        return true;
    }

    template <class Release> unsigned retire(TileReserve &pool, bool idle, Release release) noexcept {
        if (borrowed) {
            pool.state = idle ? TileReserve::State::Free : TileReserve::State::Quarantined;
            borrowed = false;
        }
        // Never return pages to the allocator after an unconfirmed reset.
        // Consume the ticket even then, so repeated cleanup cannot free them.
        const unsigned n = count;
        count = 0;
        if (!idle) return n;
        if (n) release(handles, n);
        return 0;
    }
};

} // namespace malum::v3d
