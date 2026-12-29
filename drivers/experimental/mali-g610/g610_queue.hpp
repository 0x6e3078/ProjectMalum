// SPDX-License-Identifier: MIT
#pragma once
#include "g610_device.hpp"
#include "rk3588_mali_queue.hpp"

namespace malum::g610 {

bool publish(Device &device) noexcept;
bool selftest(Device &device) noexcept;
bool start_queues(Device &device) noexcept;
rk3588_mali::JobResult run(const rk3588_mali::Space &, const rk3588_mali::JobPayload &, uint32_t timeout_us,
                           uint32_t &elapsed_us) noexcept;
DeviceDone evict(uintptr_t owner) noexcept;
DeviceDone revoke(uintptr_t owner) noexcept;
void changed(uintptr_t owner) noexcept;
unsigned client_limit() noexcept;
bool quiesce() noexcept;

} // namespace malum::g610
