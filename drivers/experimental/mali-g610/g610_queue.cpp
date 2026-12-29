// SPDX-License-Identifier: MIT
/* Adapted from panthor_sched.c, panthor_fw.c and panthor_fw.h, Linux v6.14, used under MIT.
 * Copyright 2023 Collabora ltd.
 * Interrupt and doorbell registers from panthor_regs.h, Linux v6.14, used under MIT.
 * Copyright 2018 Marty E. Plummer <hanetzer@startmail.com>
 * Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org>
 * Copyright 2023 Collabora ltd.
 * Register definitions based on mali_kbase_gpu_regmap.h and mali_kbase_gpu_regmap_csf.h
 * (C) COPYRIGHT 2010-2022 ARM Limited. All rights reserved.
 */
#include "g610_queue.hpp"
#include "g610_as.hpp"
#include "g610_stream.hpp"
#include "g610_selftest.hpp"
#include "rk3588_mali_heap.hpp"
#include "malum_platform.hpp"
#include "platform_helpers.hpp"

namespace malum::rk3588_mali {
HeapGrowStatus vm_grow_tiler_heap(uintptr_t, uint64_t, uint32_t, uint32_t, uint32_t, uint64_t &) noexcept;
}

namespace malum::g610 {
namespace {
using namespace rk3588_mali;

struct Saved {
    uintptr_t owner;
    uint64_t cursor;
    bool suspended;
};

struct Hardware {
    static constexpr unsigned kRelaxUs = 20;
    IOLock *sched{}, *space{};
    Device *dev{};
    Words global{}, reply{};
    Channel queues[queue_count]{};
    Saved contexts[kMaxClientAs]{};
    Saved *resident[queue_count]{};
    uint32_t count{}, stride{}, capacity{};
    bool online{}, stopping{};

    void lock_sched() noexcept { kpi_IOLockLock(sched); }
    void unlock_sched() noexcept { kpi_IOLockUnlock(sched); }
    void lock_space() noexcept { kpi_IOLockLock(space); }
    void unlock_space() noexcept { kpi_IOLockUnlock(space); }
    uint64_t now_us() const noexcept { return now_usec(); }
    void relax() const noexcept { kpi_IODelay(kRelaxUs); }
    void wake_slot(unsigned) noexcept { dev->events.signal(); }
    auto spaces() noexcept { return AddressSpaces(dev->regs, dev->features, kpi_IODelay); }
    bool load_space(unsigned s, uint64_t root) noexcept {
        return !stopping && root && spaces().install(s + 1, root);
    }
    bool unload_space(unsigned s) noexcept {
        if (!spaces().install(s + 1, 0)) return false;
        dev->regs.wr32(0x2008, dev->features.spaces & ~dev->regs.rd32(0x2000));
        return true;
    }
    bool flush_space(unsigned s) noexcept { return spaces().flush(s + 1); }

    static bool wait(Words in, Words out, uint32_t bits, unsigned us = 100000) noexcept {
        for (unsigned i = 0; i < us; i += 10) {
            if (!((in[0] ^ out[0]) & bits)) return true;
            kpi_IODelay(10);
        }
        return false;
    }

    // Only the scheduler lock holder updates the shared doorbell word.
    void notify(unsigned s) noexcept {
        toggle(global, reply, 2, 1u << s);
        dev->regs.wr32(0x80000, 1);
    }

    bool configure() noexcept {
        auto *ctrl = dev->shared;
        if (!ctrl || !valid_control(ctrl) || !shared_range(ctrl[2], 132)) return false;
        global = ctrl + (ctrl[2] - shared_va) / 4;
        reply = ctrl + (ctrl[3] - shared_va) / 4;
        const auto groups = ctrl[4], step = ctrl[5];
        if (groups < queue_count || (dev->features.spaces & 255) != 255) return false;
        const uint32_t size = ctrl[1024 + 3];
        if (!size || size > suspend_bytes / queue_count) {
            klog("[MALI] unsupported suspend size %u\n", size);
            return false;
        }
        stride = (size + 4095) & ~4095u;
        const auto available = suspend_bytes / stride;
        const auto limit = available > kMaxClientAs ? kMaxClientAs : available;
        // The admission limit is immutable after publication, including through reset.
        if (limit < queue_count || (capacity && capacity != limit)) return false;
        if (!capacity) capacity = limit;
        count = queue_count;
        for (unsigned s = 0; s < count; s++) {
            auto *c = ctrl + 1024 + s * (step / 4);
            auto *io = dev->arena.raw() + queue_offset + s * queue_bytes;
            if (c[3] != size || !queues[s].layout(c, ctrl, io)) {
                klog("[MALI] invalid CSG %u suspend=%x caps=%x CS=%x/%x\n", s, c[3], c[16], c[17], c[18]);
                return false;
            }
            resident[s] = nullptr;
        }
        for (auto &saved : contexts)
            saved = {};
        // Architectural counter in units of 1024 ticks. 10 ms power-off, 800 us idle.
        const auto ticks = [](uint64_t us) {
            return uint32_t((us * platform::kTimerHz + 1023999999ULL) / 1024000000ULL);
        };
        put64(global + 6, dev->features.shaders);
        global[4] = (5u * 500u * 1024u);
        global[5] = ticks(10000);
        global[32] = ticks(800);
        constexpr uint32_t config = 14, ping = 1u << 8, idle = 1u << 10;
        // Keep idle management enabled without requesting GLB_IDLE notifications.
        global[1] = config | ping | idle;
        global[0] = global[0] | idle;
        toggle(global, reply, 0, config);
        dev->regs.wr32(0x80000, 1);
        if (!wait(global, reply, config)) {
            klog("[MALI] config timeout global=%x/%x MCU=%x\n", global[0], reply[0], dev->regs.rd32(0x704));
            return false;
        }
        toggle(global, reply, 0, ping);
        dev->regs.wr32(0x80000, 1);
        if (!wait(global, reply, ping)) {
            klog("[MALI] ping timeout global=%x/%x MCU=%x\n", global[0], reply[0], dev->regs.rd32(0x704));
            return false;
        }
        acknowledge(dev->regs, job, global_irq, global_irq | ((1u << count) - 1));
        acknowledge(dev->regs, mmu, 0, dev->features.spaces);
        return true;
    }

    bool start_group(unsigned s, const Space &client) noexcept {
        if (stopping) return false;
        Saved *ctx = nullptr;
        for (unsigned i = 0; i < capacity; i++) {
            if (contexts[i].owner == client.owner) {
                ctx = &contexts[i];
                break;
            }
            if (!ctx && !contexts[i].owner) ctx = &contexts[i];
        }
        if (!ctx) return false;
        ctx->owner = client.owner;
        resident[s] = ctx;
        auto &q = queues[s];
        if (!ctx->suspended) {
            auto *ring = reinterpret_cast<volatile uint64_t *>(client.ring_va);
            for (unsigned i = 0; i < 512; ++i)
                ring[i] = 0;
            if (client.ctrl_cached) cpu_cache_clean(client.ring_va, 4096);
        }
        q.program(s, client, dev->features.shaders, suspend_va + (ctx - contexts) * stride, ctx->suspended,
                  ctx->cursor);
        ctx->suspended = false;
        notify(s);
        if (wait(q.group, q.response, kCsgStateMask | kCsgEndpointConfig)) return true;
        report(s, JobState::Running, 100000);
        return false;
    }

    bool state(unsigned s, uint32_t request) noexcept {
        auto &q = queues[s];
        q.group[0] = (q.group[0] & ~kCsgStateMask) | request;
        notify(s);
        return wait(q.group, q.response, kCsgStateMask);
    }
    bool stop_group(unsigned s) noexcept {
        if (!state(s, kCsgStateTerminate)) return false;
        if (resident[s]) *resident[s] = {};
        resident[s] = nullptr;
        return true;
    }
    bool suspend_group(unsigned s, uintptr_t owner) noexcept {
        auto *ctx = resident[s];
        if (!ctx || ctx->owner != owner || !state(s, kCsgStateSuspend)) return false;
        ctx->cursor = queues[s].end;
        ctx->suspended = true;
        resident[s] = nullptr;
        return true;
    }
    bool has_suspended(uintptr_t owner) const noexcept {
        for (const auto &ctx : contexts)
            if (ctx.owner == owner && ctx.suspended) return true;
        return false;
    }
    void drop_suspended(uintptr_t owner) noexcept {
        for (auto &ctx : contexts)
            if (ctx.owner == owner && ctx.suspended) ctx = {};
    }
    bool ring_has_room(unsigned s, const JobPayload &j) noexcept { return !stopping && queues[s].room(j); }

    void submit(unsigned s, const Space &client, const JobPayload &j) noexcept {
        auto &q = queues[s];
        client.fence[0] = 0;
        client.fence[1] = 0;
        q.emit(client, j);
        if (client.ctrl_cached) {
            cpu_cache_clean(client.ring_va, 4096);
            cpu_cache_clean_inv(const_cast<uint64_t *>(client.fence), 64);
        }
        platform::dsb_sy();
        q.input[1] = q.output[0];
        q.input[0] = q.end;
        dev->regs.wr32(0x80000 + (s + 1) * 0x10000, 1);
    }

    JobState poll(unsigned s, const Space &client) noexcept {
        const auto raw = dev->regs.rd32(0x2000);
        if ((raw & 1) || (dev->regs.rd32(0x20) & faults) || dev->regs.rd32(0x704) >= 2)
            return JobState::GpuFault;
        if (raw & (2u << s)) return JobState::PageFault;
        if (client.ctrl_cached) cpu_cache_clean_inv(const_cast<uint64_t *>(client.fence), 64);
        return queues[s].poll(client.fence[0], uint32_t(client.fence[1]));
    }

    bool handle_tiler_oom(unsigned s, const Space &client) noexcept {
        auto &q = queues[s];
        uint64_t chunk = 0;
        auto status = vm_grow_tiler_heap(client.owner, get64(q.result + 52), q.result[48], q.result[49],
                                         q.result[51], chunk);
        if (status == HeapGrowStatus::Invalid) return false;
        lock_sched();
        put64(q.stream + 8, chunk);
        put64(q.stream + 10, chunk);
        q.stream[0] = (q.stream[0] & ~kCsTilerOom) | (q.result[0] & kCsTilerOom);
        toggle(q.group, q.response, 2, 1);
        notify(s);
        unlock_sched();
        return true;
    }

    uint32_t wait_step(unsigned, const Space &, uint32_t remaining) noexcept {
        const uint32_t us = remaining < 250 ? remaining : 250;
        // A signal between the pending check and sleep invalidates this ticket.
        const auto ticket = dev->events.ticket();
        if (!__atomic_load_n(&dev->pending, __ATOMIC_ACQUIRE)) dev->events.sleep(ticket, us);
        const uint32_t events = dev->take_events();
        if (events) {
            lock_sched();
            auto &r = dev->regs;
            if (events & (1u << job)) acknowledge(r, job, r.rd32(0x1000), global_irq | ((1u << count) - 1));
            // Faults remain latched for each owner until detach or full reset.
            if (events & (1u << mmu)) r.wr32(0x2008, dev->features.spaces & ~r.rd32(0x2000));
            if (events & (1u << gpu)) acknowledge(r, gpu, clean_done, faults & ~r.rd32(0x20));
            unlock_sched();
        }
        return us;
    }

    void report(unsigned s, JobState state, uint32_t elapsed) noexcept {
        auto &q = queues[s];
        auto &r = dev->regs;
        klog("[MALI] CSG=%x/%x CS=%x/%x insert=%llx extract=%llx fault=%x/%llx fatal=%x/%llx\n", q.group[0],
             q.response[0], q.stream[0], q.result[0], q.input[0], q.output[0], q.result[32],
             get64(q.result + 34), q.result[33], get64(q.result + 36));
        klog("[MALI] MMU=%x GPU=%x status=%x addr=%x:%x MCU=%x\n", r.rd32(0x2000), r.rd32(0x20), r.rd32(0x3c),
             r.rd32(0x44), r.rd32(0x40), r.rd32(0x704));
        Fault fault{};
        spaces().fault(s + 1, fault);
        klog("[MALI] slot=%u state=%u us=%u fault=%x va=%llx\n", s, unsigned(state), elapsed, fault.status,
             static_cast<unsigned long long>(fault.va));
    }

    bool reset_gpu() noexcept {
        lock_space();
        dev->shared = nullptr;
        if (stopping) {
            const bool stopped = dev->disconnect() && reset(dev->regs, kpi_IODelay) == Start::Ready;
            unlock_space();
            return stopped;
        }
        const bool ok = dev->disconnect() && start(dev->regs, dev->features, kpi_IODelay) == Start::Ready &&
                        dev->connect() && dev->boot() && configure();
        if (!ok) mask_all(dev->regs);
        unlock_space();
        return ok;
    }
};

MaliScheduler<Hardware> scheduler{};
} // namespace

bool start_queues(Device &device) noexcept {
    auto &h = scheduler.hw();
    if (h.dev) return false;
    h.dev = &device;
    h.sched = kpi_IOLockAlloc();
    h.space = kpi_IOLockAlloc();
    if (!h.sched || !h.space || !h.configure()) {
        if (h.sched) kpi_IOLockFree(h.sched);
        if (h.space) kpi_IOLockFree(h.space);
        h.sched = h.space = nullptr;
        if (!device.disconnect() || reset(device.regs, kpi_IODelay) != Start::Ready)
            klog("[MALI] queue shutdown failed, reservation retained\n");
        return false;
    }
    scheduler.configure_slots(h.count);
    __atomic_store_n(&h.online, true, __ATOMIC_RELEASE);
    klog("[MALI] CSF ping OK slots=%u suspend=%u contexts=%u\n", h.count, h.stride, h.capacity);
    return true;
}

bool selftest(Device &device) noexcept {
    auto *ring = device.arena.raw() + test_offset;
    const auto pa = device.arena_pa + test_offset;
    auto *fence = reinterpret_cast<volatile uint64_t *>(ring + 4096);
    Tables tables(fence + 512, pa + 8192, 4, (device.features.mmu >> 8) & 255);
    if (!test_maps(tables, pa)) {
        klog("[MALI] selftest mapping failed\n");
        return false;
    }
    for (unsigned i = 0; i < 512; ++i)
        fence[i] = 0;
    platform::dsb_sy();
    Space space{1, tables.root(), const_cast<uint8_t *>(ring), fence, false, 0};
    uint32_t elapsed{};
    auto result = run(space, {test_words, sizeof(test_words) / 8, 0, 0}, 500000, elapsed);
    platform::dsb_sy();
    const bool ok = result == JobResult::Done && test_values(fence);
    if (!ok) {
        klog("[MALI] selftest result=%u us=%u fence=%llx values=%llx/%llx errors=%llx/%llx\n",
             unsigned(result), elapsed, fence[0], fence[8], fence[16], fence[9], fence[17]);
        scheduler.hw().report(0, result == JobResult::Done ? JobState::Done : JobState::Fault, elapsed);
    }
    if (!evict(space.owner)) {
        klog("[MALI] selftest eviction failed\n");
        return false;
    }
    if (ok) klog("[MALI] selftest ok\n");
    return ok;
}

JobResult run(const Space &client, const JobPayload &job, uint32_t timeout_us, uint32_t &elapsed) noexcept {
    if (!__atomic_load_n(&scheduler.hw().online, __ATOMIC_ACQUIRE) || !client.ring_va ||
        !Channel::valid_job(job) || !timeout_us || timeout_us > MALUM_MALI_MAX_TIMEOUT_US)
        return JobResult::Refused;
    return scheduler.run(client, job, timeout_us, elapsed);
}
DeviceDone evict(uintptr_t owner) noexcept {
    return scheduler.evict(owner);
}
DeviceDone revoke(uintptr_t owner) noexcept {
    return scheduler.revoke(owner);
}
void changed(uintptr_t owner) noexcept {
    scheduler.tables_changed(owner);
}
bool quiesce() noexcept {
    auto &h = scheduler.hw();
    if (!h.sched) return true;
    __atomic_store_n(&h.online, false, __ATOMIC_RELEASE);
    return scheduler.force_reset(true);
}
unsigned client_limit() noexcept {
    return scheduler.hw().capacity;
}
bool ready() noexcept {
    return __atomic_load_n(&scheduler.hw().online, __ATOMIC_ACQUIRE) && !scheduler.lost();
}
} // namespace malum::g610

namespace malum::rk3588_mali {
bool csf_ready() noexcept {
    return g610::ready();
}
} // namespace malum::rk3588_mali
