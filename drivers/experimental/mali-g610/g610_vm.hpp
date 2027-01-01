// SPDX-License-Identifier: MIT
#pragma once

#include "g610_bind.hpp"
#include "g610_queue.hpp"
#include "rk3588_mali_heap.hpp"
#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_mali {
bool csf_ready() noexcept;
IOLock *vm_lock() noexcept;
// Sleeps until `event` is woken, 20 ms at most, without the VM lock meanwhile.
void vm_sleep_locked(void *event) noexcept;
void vm_wake_locked(void *event) noexcept;
bool init_vm(unsigned pa_bits) noexcept;
uintptr_t open_vm(task_t task) noexcept;
void close_vm(uintptr_t owner) noexcept;
bool holds_back(uintptr_t owner) noexcept;
IOReturn acquire_scanout(uintptr_t owner, uint64_t swap, uint64_t *out) noexcept;
IOReturn finish_scanout(uintptr_t owner, uint64_t ticket, uint64_t seq) noexcept;
IOReturn create_buffer(uintptr_t owner, task_t task, bool imported, uint64_t size_or_id, uint32_t flags,
                       uint64_t *out) noexcept;
IOReturn free_buffer(uintptr_t owner, uint32_t handle) noexcept;
IOReturn map_buffer(uintptr_t owner, uint32_t handle, IOOptionBits *options,
                    IOMemoryDescriptor **memory) noexcept;
IOReturn sync_buffer(uintptr_t owner, uint32_t handle, uint64_t offset, uint64_t size, unsigned op) noexcept;
IOReturn bind_buffer(uintptr_t owner, const MalumMaliVmBind &op) noexcept;
IOReturn create_tiler_heap(uintptr_t, uint32_t, uint32_t, uint32_t, uint32_t, HeapCreateOut &) noexcept;
IOReturn destroy_tiler_heap(uintptr_t, uint32_t) noexcept;
void vm_destroy_owner_heaps_locked(uintptr_t, DeviceDone) noexcept;
IOSurface *lookup_surface(uint32_t, task_t) noexcept;
IOReturn surface_writing(uintptr_t, task_t, uint32_t, uint32_t) noexcept;
IOReturn surface_wait(const uint32_t *, uint32_t, uint32_t) noexcept;
void surface_writer_gone(uintptr_t) noexcept;
IOReturn submit_stream(uintptr_t, const MalumMaliStreamSubmit &, uint32_t, uint64_t &, uint32_t &) noexcept;
uint64_t submit_count() noexcept;
uint64_t fault_count() noexcept;
uint64_t memory_limit() noexcept; // for all programs together
} // namespace malum::rk3588_mali
