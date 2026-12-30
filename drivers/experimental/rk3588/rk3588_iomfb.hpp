// SPDX-License-Identifier: MIT
#pragma once
#include "rk3588_pointer.hpp"
#include "vma2_kpi.hpp"

namespace malum::rk3588_hdmi {
bool register_iomfb(IOService *prov) noexcept;
void connection_changed(bool online) noexcept;
void power_picture(bool on) noexcept;
IOReturn present(const Frame &frame, uint64_t &ticks) noexcept;
IOReturn offer(uint32_t surface, uint64_t &turn, uint64_t &ticks) noexcept;
void notify_connection(bool online) noexcept;
void note_frame(void *client, uint32_t id, uint64_t requested, uint64_t ticks) noexcept;
bool init_notifications() noexcept;
void notify_forget(void *) noexcept;
IOReturn register_port(void *, void *, uint32_t, bool) noexcept;
IOReturn frame_method(void *, task_t, uint32_t, IOExternalMethodArguments *) noexcept;
} // namespace malum::rk3588_hdmi
