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
    return selector == MALUM_MALI_SURFACE_WAIT || selector == MALUM_MALI_WAIT_SWAP;
}

constexpr bool plane_rights(uint32_t uid, const char *name) noexcept {
    if ((uid != 0 && uid != 88) || !name) return false;
    constexpr char server[] = "WindowServer";
    for (unsigned i = 0; i < sizeof(server); ++i)
        if (name[i] != server[i]) return false;
    return true;
}

// A stream is checked and pinned under the VM lock, not here. If it held the gate, every other thread of the program
// would have to wait for the GPU.
constexpr bool runs_beside(uint32_t selector) noexcept {
    return selector == MALUM_MALI_SUBMIT_STREAM;
}

// Calls that find another one inside sleep until it leaves. `lock` only guards the sleep.
// Lock: lock(), unlock(), sleep(event) for a limited time, wake(event).
template <class Lock> bool enter(Access &a, unsigned &waiting, void *caller, Lock lock) noexcept {
    if (a.enter(caller)) return true;
    lock.lock();
    __atomic_add_fetch(&waiting, 1u, __ATOMIC_SEQ_CST);
    bool in = false;
    while (!(in = a.enter(caller)) && a.open(caller)) // false only after close()
        lock.sleep(&waiting);
    __atomic_sub_fetch(&waiting, 1u, __ATOMIC_SEQ_CST);
    lock.unlock();
    return in;
}
template <class Lock> void wake(unsigned &waiting, Lock lock) noexcept {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&waiting, __ATOMIC_SEQ_CST)) return;
    lock.lock();
    lock.wake(&waiting);
    lock.unlock();
}

template <class Args>
bool shape(const Args &a, unsigned in, unsigned out, unsigned data_in = 0, unsigned data_out = 0) noexcept {
    return !a.asyncWakePort && !a.asyncReferenceCount && !a.structureInputDescriptor &&
           !a.structureOutputDescriptor && a.scalarInputCount == in && (!in || a.scalarInput) &&
           a.scalarOutputCount >= out && (!out || a.scalarOutput) && a.structureInputSize == data_in &&
           (!data_in || a.structureInput) && a.structureOutputSize >= data_out &&
           (!data_out || a.structureOutput);
}

template <class Args> bool scanout_shape(uint32_t selector, const Args &a) noexcept {
    if (a.structureOutputSize) return false;
    switch (selector) {
    case MALUM_MALI_WAIT_SWAP:
        return shape(a, 2, 2) && a.scalarInput[1] <= MALUM_MALI_MAX_TIMEOUT_US;
    case MALUM_MALI_ACQUIRE_SCANOUT:
        return shape(a, 1, 7);
    case MALUM_MALI_FINISH_SCANOUT:
        return shape(a, 2, 0) && a.scalarInput[0];
    default:
        return false;
    }
}

} // namespace malum::g610
