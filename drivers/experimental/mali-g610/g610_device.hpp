// SPDX-License-Identifier: MIT
#pragma once
#include "g610_gpu.hpp"
#include "irq_kernel.hpp"

namespace malum::g610 {

// Boot-lifetime instance. Slot waiters share the interrupt ticket and
// atomically claim pending sources. Reset disconnects before reprogramming.
struct Device {
    MmioRegion regs;
    MmioRegion arena;
    uint64_t arena_pa{};
    volatile uint32_t *shared{};
    bool reserve() noexcept;
    bool boot() noexcept;
    Features features{};
    IOService *nub{};
    unsigned registered{}, enabled{};
    DeviceInterrupt events{};
    uint32_t pending{};

    bool connect() noexcept;
    bool disconnect() noexcept;
    uint32_t take_events() noexcept { return __atomic_exchange_n(&pending, 0, __ATOMIC_ACQUIRE); }
};

} // namespace malum::g610
