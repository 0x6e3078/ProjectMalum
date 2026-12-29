// SPDX-License-Identifier: MIT
#pragma once
#include "rk3588_mali_uapi.h"

namespace malum::g610 {

// A connection belongs to its opening task. Serialize access to its BO
// table without holding a lock through IOKit calls or across a GPU wait.
// IOKit retains the client through dispatch, so destruction follows leave().
struct Access {
    enum State : unsigned { Idle, Busy, Closed };
    void *task;
    unsigned state;

    bool enter(void *caller) noexcept {
        unsigned expected = Idle;
        return caller && task == caller &&
               __atomic_compare_exchange_n(&state, &expected, Busy, false, __ATOMIC_ACQUIRE,
                                           __ATOMIC_RELAXED);
    }
    void leave() noexcept {
        unsigned expected = Busy;
        __atomic_compare_exchange_n(&state, &expected, Idle, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    // For a call that only waits and doesn't use the BO table. It runs beside the others.
    bool open(void *caller) const noexcept {
        return caller && task == caller && __atomic_load_n(&state, __ATOMIC_ACQUIRE) != Closed;
    }
    void close() noexcept { __atomic_store_n(&state, Closed, __ATOMIC_RELEASE); }
};

// It sleeps for another client, under a lock of its own.
constexpr bool only_waits(uint32_t selector) noexcept {
    return selector == MALUM_MALI_SURFACE_WAIT;
}

template <class Args>
bool shape(const Args &a, unsigned in, unsigned out, unsigned data_in = 0, unsigned data_out = 0) noexcept {
    return !a.asyncWakePort && !a.asyncReferenceCount && !a.structureInputDescriptor &&
           !a.structureOutputDescriptor && a.scalarInputCount == in && (!in || a.scalarInput) &&
           a.scalarOutputCount >= out && (!out || a.scalarOutput) && a.structureInputSize == data_in &&
           (!data_in || a.structureInput) && a.structureOutputSize >= data_out &&
           (!data_out || a.structureOutput);
}

} // namespace malum::g610
