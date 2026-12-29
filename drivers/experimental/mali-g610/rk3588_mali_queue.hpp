// SPDX-License-Identifier: MIT
#pragma once
/* Multi-slot Mali-G610 CSF scheduler: isolates clients across hardware AS1..AS7 & CSG0..CSG6.
 *
 * Invariants:
 *   1. Each hardware slot s in [0, num_slots) binds one client's page tables to AS(s+1) and runs
 *      one group on CSG(s). Reuse requires a stopped group or a successful reset.
 *   2. Multiple clients occupy distinct hardware slots concurrently.
 *   3. A submitted job that faults or times out is contained on its own slot before run() returns (Level-1);
 *      other active slots continue unaffected.
 *   4. Unresponsive CSG/AS hardware or a GPU_IRQ_FAULT escalates to Level-2 full GPU reset and
 *      firmware reload. If reset succeeds, all slots are cleared and service resumes; if reset
 *      fails, lost() latches permanently and unconfirmed address spaces keep their memory quarantined.
 *   5. A stream that would find another state than the client's last one left doesn't run, see Space::has_state.
 *   6. Client memory returns to the system only with DeviceDone from revoke() or evict().
 *
 * Lock hierarchy (strict DAG, no cycles):
 *   - Scheduler path: sched_lock -> space_lock (neither lock is held while waiting for GPU jobs or OOM)
 *   - VM path:        g_vm_lock  -> space_lock (revoke() / tables_changed() never take sched_lock)
 *
 * Follows panthor_sched.c and panthor_mmu.c from Panthor v6.14 (MIT option). README.md in this
 * directory lists what comes from where, panthor.txt has the copyright lines.
 */

#include "device_memory.hpp"

#include <stdint.h>

namespace malum::rk3588_mali {

struct Space {
    uintptr_t owner; /* nonzero */
    uint64_t root_pa;
    uint8_t *ring_va;         /* client's 4 KiB kernel ring buffer (mapped GPU-RO) */
    volatile uint64_t *fence; /* client's 4 KiB sync fence page (mapped GPU-RW) */
    bool ctrl_cached;         /* true for High-DRAM copyback pages requiring dc cvac/civac */
    uint32_t priority;        /* 0 = normal app, 1 = privileged high priority (WindowServer) */
    /* The client's, or null: its last stream left registers that the next one may count on. Only the call that runs
     * the client's stream uses it. */
    bool *has_state = nullptr;
};

struct JobPayload {
    const uint64_t *cmds; /* the self-test's instructions, or null */
    uint32_t cmd_count;
    uint64_t call_va; /* a client's stream, or 0 */
    uint32_t call_size;
    uint32_t latest_flush = 0u; /* 0 = unconditional L2+LSC+Other cache flush before CALL */
};

enum class JobState : uint8_t { Running, Done, Fault, PageFault, TilerOom, GpuFault };

enum class JobResult : uint8_t {
    Done,
    Faulted,
    TimedOut,
    Reset,     /* aborted by a concurrent Level-2 GPU reset triggered by another slot */
    Refused,   /* never reached the GPU, which is out of service or failed to bind a slot */
    StateLost, /* didn't run: a reset or a failed suspend took the client's registers. Reported once */
};

template <typename Hw, uint32_t kMaxSlots = 7u> class MaliScheduler {
  public:
    static_assert(kMaxSlots >= 1u && kMaxSlots <= 7u);

    constexpr MaliScheduler() noexcept = default;

    Hw &hw() noexcept { return hw_; }

    void configure_slots(uint32_t count) noexcept {
        if (count == 0u) count = 1u;
        if (count > kMaxSlots) count = kMaxSlots;
        num_slots_ = count;
    }

    bool lost() const noexcept { return __atomic_load_n(&lost_, __ATOMIC_ACQUIRE); }
    uint64_t reset_count() const noexcept { return __atomic_load_n(&reset_count_, __ATOMIC_RELAXED); }

    JobResult run(const Space &space, const JobPayload &job, uint32_t timeout_us,
                  uint32_t &elapsed_us) noexcept {
        elapsed_us = 0u;
        const JobResult result = run_job(space, job, timeout_us, elapsed_us);
        // Any other error already tells the client to start over. A refused stream changed nothing.
        if (space.has_state && result != JobResult::Refused) *space.has_state = result == JobResult::Done;
        return result;
    }

  private:
    JobResult run_job(const Space &space, const JobPayload &job, uint32_t timeout_us,
                      uint32_t &elapsed_us) noexcept {
        if (!space.owner || !space.root_pa || !space.fence) return JobResult::Refused;

        uint64_t previous = hw_.now_us();
        uint32_t slot = kNoSlot;
        bool state_lost = false;
        if (!acquire_and_submit(space, job, previous, timeout_us, slot, elapsed_us, state_lost)) {
            if (state_lost) return JobResult::StateLost;
            return (elapsed_us >= timeout_us && !lost()) ? JobResult::TimedOut : JobResult::Refused;
        }

        uint32_t fallback = 0;

        for (;;) {
            if (__atomic_load_n(&slots_[slot].aborted, __ATOMIC_ACQUIRE)) {
                hw_.lock_sched();
                slots_[slot].busy = false;
                slots_[slot].aborted = false;
                hw_.unlock_sched();
                return JobResult::Reset;
            }

            const JobState state = hw_.poll(slot, space);
            const bool expired = timed_out(previous, fallback, timeout_us, elapsed_us);
            if (state == JobState::Done) {
                hw_.lock_sched();
                slots_[slot].busy = false;
                const bool was_aborted = slots_[slot].aborted;
                slots_[slot].aborted = false;
                hw_.unlock_sched();
                return was_aborted ? JobResult::Reset : JobResult::Done;
            }

            if (state == JobState::TilerOom) {
                if (expired) return finish_fault_or_timeout(slot, JobState::Running, elapsed_us);
                fallback = Hw::kRelaxUs;
                if (hw_.handle_tiler_oom(slot, space)) continue;
                /* Invalid tiler OOM state from client -> contain slot as Fault. */
                return finish_fault_or_timeout(slot, JobState::Fault, elapsed_us);
            }

            if (state == JobState::GpuFault) {
                hw_.report(slot, state, elapsed_us);
                hw_.lock_sched();
                /* Every waiting client sees the same fault. The first one resets the GPU, the others only let go. */
                const bool resetting = slots_[slot].aborted;
                slots_[slot].busy = false;
                slots_[slot].aborted = false;
                if (!resetting) (void)recover_gpu_locked();
                hw_.unlock_sched();
                return resetting ? JobResult::Reset : JobResult::Faulted;
            }

            if (state != JobState::Running) {
                return finish_fault_or_timeout(slot, state, elapsed_us);
            }

            if (expired) return finish_fault_or_timeout(slot, state, elapsed_us);

            const uint32_t slept = hw_.wait_step(slot, space, timeout_us - elapsed_us);
            fallback = slept ? slept : Hw::kRelaxUs;
        }
    }

  public:
    /* Client is closing: wait for any in-flight job, stop its CSG, unload its AS. */
    DeviceDone evict(uintptr_t owner) noexcept {
        if (!owner) return DeviceDone::when(true);
        constexpr uint64_t kEvictWaitLimitUs = 2 * kDrainLimitUs; /* it may have to sit out a reset */
        for (uint64_t waited = 0u; waited <= kEvictWaitLimitUs; waited += Hw::kRelaxUs) {
            hw_.lock_sched();
            if (__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE)) {
                hw_.unlock_sched();
                hw_.relax();
                continue;
            }
            const uint32_t slot = find_owner_locked(owner);
            if (slot == kNoSlot) {
                hw_.drop_suspended(owner);
                hw_.unlock_sched();
                return DeviceDone::when(true);
            }
            if (slots_[slot].busy) {
                hw_.unlock_sched();
                hw_.relax();
                continue;
            }
            if (!lost()) {
                if (!contain_slot_locked(slot, false)) {
                    (void)recover_gpu_locked();
                }
            }
            hw_.drop_suspended(owner);
            const bool still_loaded = is_owner_loaded(owner);
            hw_.unlock_sched();
            return DeviceDone::when(!still_loaded);
        }
        return DeviceDone::when(!is_owner_loaded(owner));
    }

    /* Pages were removed from `owner`'s page tables. Safe to call under g_vm_lock (never takes sched_lock). */
    DeviceDone revoke(uintptr_t owner) noexcept {
        if (!owner) return DeviceDone::when(true);
        hw_.lock_space();
        bool ok = true;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                if (!hw_.flush_space(s)) {
                    ok = false;
                    __atomic_store_n(&slots_[s].flush_failed, true, __ATOMIC_RELEASE);
                }
            }
        }
        hw_.unlock_space();
        return DeviceDone::when(ok);
    }

    /* Pages were added to `owner`'s page tables. Safe to call under g_vm_lock (never takes sched_lock). */
    void tables_changed(uintptr_t owner) noexcept {
        if (!owner) return;
        hw_.lock_space();
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                __atomic_store_n(&slots_[s].tables_changed, true, __ATOMIC_RELEASE);
            }
        }
        hw_.unlock_space();
    }

    /* Trigger an explicit Level-2 GPU reset & FW reload (e.g. from watchdog or recovery path). */
    bool force_reset(bool shutdown = false) noexcept {
        hw_.lock_sched();
        // Only shutdown may join a drain. A caller inside a job must
        // return immediately so that recovery can retire its busy slot.
        if (shutdown) {
            const bool joining = hw_.stopping || __atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE);
            hw_.stopping = true;
            if (joining) {
                // A pending reset drops sched_lock only before reset_gpu(),
                // so it will observe stopping and skip firmware restart.
                for (uint32_t us = 0; us < 600000 && __atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE);
                     us += Hw::kRelaxUs) {
                    hw_.unlock_sched();
                    hw_.relax();
                    hw_.lock_sched();
                }
                const bool stopped = !__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE) && !lost();
                hw_.unlock_sched();
                return stopped;
            }
        }
        const bool ok = (shutdown || !hw_.stopping) && !lost() &&
                        !__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE) && recover_gpu_locked();
        hw_.unlock_sched();
        return ok;
    }

  private:
    static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;
    /* How long a reset waits for the other jobs to let go. One of them may be getting memory for its heap, and that
     * takes a while when memory is short. Too early means no GPU until the next start. A shutdown can't wait that long. */
    static constexpr uint64_t kDrainLimitUs = 5000000ULL, kShutdownDrainUs = 500000ULL;

    struct Slot {
        uintptr_t owner = 0u; /* written under sched_lock + space_lock; read under space_lock */
        uint64_t root_pa = 0ULL;
        uint32_t priority = 0u;
        bool started = false;
        bool busy = false;
        bool tables_changed = false;
        bool flush_failed = false;
        bool aborted = false;
        uint64_t last_used_seq = 0ULL;
    };

    void lose() noexcept { __atomic_store_n(&lost_, true, __ATOMIC_RELEASE); }

    uint32_t find_owner_locked(uintptr_t owner) const noexcept {
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) return s;
        }
        return kNoSlot;
    }

    bool is_owner_loaded(uintptr_t owner) noexcept {
        hw_.lock_space();
        bool found = false;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                found = true;
                break;
            }
        }
        hw_.unlock_space();
        return found;
    }

    uint32_t pick_victim_locked() const noexcept {
        uint32_t best = kNoSlot;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].busy) continue;
            if (slots_[s].owner == 0u) return s;
            if (best == kNoSlot || slots_[s].priority < slots_[best].priority ||
                (slots_[s].priority == slots_[best].priority &&
                 slots_[s].last_used_seq < slots_[best].last_used_seq)) {
                best = s;
            }
        }
        return best;
    }

    bool timed_out(uint64_t &previous, uint32_t fallback, uint32_t timeout_us,
                   uint32_t &elapsed_us) noexcept {
        const uint64_t now = hw_.now_us();
        // Charge a bounded wait only when the clock failed to advance.
        const uint64_t delta = now == previous ? fallback : now - previous;
        previous = now;
        elapsed_us = delta >= UINT32_MAX - elapsed_us ? UINT32_MAX : elapsed_us + uint32_t(delta);
        return elapsed_us >= timeout_us;
    }

    bool acquire_and_submit(const Space &space, const JobPayload &job, uint64_t &previous,
                            uint32_t timeout_us, uint32_t &out_slot, uint32_t &elapsed_us,
                            bool &state_lost) noexcept {
        uint32_t fallback = 0;
        for (uint32_t reset_retries = 0u;;) {
            hw_.lock_sched();
            if (lost() || hw_.stopping || timed_out(previous, fallback, timeout_us, elapsed_us)) {
                hw_.unlock_sched();
                return false;
            }
            if (__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE)) {
                hw_.unlock_sched();
                hw_.relax();
                fallback = Hw::kRelaxUs;
                continue;
            }

            uint32_t s = find_owner_locked(space.owner);
            if (s != kNoSlot && slots_[s].busy) {
                /* Only one stream per client may run at a time. */
                hw_.unlock_sched();
                hw_.relax();
                fallback = Hw::kRelaxUs;
                continue;
            }

            if (space.has_state && *space.has_state) {
                state_lost = s != kNoSlot ? !slots_[s].started || !hw_.ring_has_room(s, job)
                                          : !hw_.has_suspended(space.owner);
                if (state_lost) {
                    hw_.unlock_sched();
                    return false;
                }
            }

            if (s == kNoSlot) {
                s = pick_victim_locked();
                if (s == kNoSlot) {
                    /* All hardware slots are currently busy with other clients. */
                    hw_.unlock_sched();
                    hw_.relax();
                    fallback = Hw::kRelaxUs;
                    continue;
                }
            }

            fallback = 0;
            if (prepare_slot_locked(s, space, job)) {
                if (timed_out(previous, 0, timeout_us, elapsed_us)) {
                    hw_.unlock_sched();
                    return false;
                }
                slots_[s].busy = true;
                slots_[s].aborted = false;
                slots_[s].priority = space.priority;
                slots_[s].last_used_seq = ++seq_;
                hw_.submit(s, space, job);
                hw_.unlock_sched();
                out_slot = s;
                return true;
            }

            // Even the last failed attempt may have left a live group.
            const bool recovered = recover_gpu_locked() && reset_retries++ == 0u;
            hw_.unlock_sched();
            if (!recovered) return false;
        }
    }

    bool prepare_slot_locked(uint32_t s, const Space &space, const JobPayload &job) noexcept {
        auto &sl = slots_[s];
        if (sl.owner != space.owner || sl.root_pa != space.root_pa) {
            if (sl.owner != 0u || sl.started) {
                /* Preserve CS0 state (HEAP_SET + TILER_OOM handler) when evicting a healthy idle client. */
                if (!evict_idle_slot_locked(s)) return false;
            }
            if (!load_slot_locked(s, space)) return false;
        } else {
            const bool prev_flush_err = __atomic_exchange_n(&sl.flush_failed, false, __ATOMIC_ACQ_REL);
            const bool dirty = __atomic_exchange_n(&sl.tables_changed, false, __ATOMIC_ACQ_REL);
            if (prev_flush_err) return false;
            if (dirty) {
                hw_.lock_space();
                const bool flushed = hw_.flush_space(s);
                hw_.unlock_space();
                if (!flushed) {
                    (void)contain_slot_locked(s, false);
                    return false;
                }
            }
        }

        if (sl.started && hw_.ring_has_room(s, job)) return true;
        if (sl.started && !hw_.stop_group(s)) return false;
        // START can take effect even if its ACK times out.
        sl.started = true;
        if (!hw_.start_group(s, space)) {
            (void)contain_slot_locked(s, false);
            return false;
        }
        return true;
    }

    bool load_slot_locked(uint32_t s, const Space &space) noexcept {
        auto &sl = slots_[s];
        __atomic_store_n(&sl.tables_changed, false, __ATOMIC_RELEASE);
        __atomic_store_n(&sl.flush_failed, false, __ATOMIC_RELEASE);
        hw_.lock_space();
        sl.owner = space.owner; /* load failure may already have taken effect in HW */
        sl.root_pa = space.root_pa;
        const bool ok = hw_.load_space(s, space.root_pa);
        hw_.unlock_space();
        if (!ok) {
            (void)contain_slot_locked(s, false);
        }
        return ok;
    }

    bool unload_slot_locked(uint32_t s) noexcept {
        auto &sl = slots_[s];
        hw_.lock_space();
        bool ok = true;
        if (sl.owner != 0u) {
            if (hw_.unload_space(s)) {
                sl.owner = 0u;
                sl.root_pa = 0ULL;
                sl.priority = 0u;
                sl.tables_changed = false;
                sl.flush_failed = false;
            } else {
                ok = false;
            }
        }
        hw_.unlock_space();
        return ok;
    }

    /* Evict a healthy idle client from slot s using CSG SUSPEND so its CS0 registers/heap/handlers
     * survive slot turnover across >7 concurrent clients. Falls back to terminate if suspend fails. */
    bool evict_idle_slot_locked(uint32_t s) noexcept {
        if (slots_[s].started) {
            const uintptr_t old_owner = slots_[s].owner;
            if (!hw_.suspend_group(s, old_owner)) {
                hw_.drop_suspended(old_owner);
                if (!hw_.stop_group(s)) return false;
            }
            slots_[s].started = false;
        }
        return unload_slot_locked(s);
    }

    /* Level-1 containment on slot s only. After a page fault, unload AS first so stalled transactions
     * unblock and the CSG can terminate cleanly (matches Panthor MMU fault ordering). */
    bool contain_slot_locked(uint32_t s, bool page_fault) noexcept {
        const uintptr_t old_owner = slots_[s].owner;
        if (old_owner != 0u) hw_.drop_suspended(old_owner);
        if (page_fault && slots_[s].started) {
            // Best effort to unblock termination. Only the post-stop
            // detach can retire the owner and authorize memory reuse.
            hw_.lock_space();
            (void)hw_.unload_space(s);
            hw_.unlock_space();
        }
        if (slots_[s].started) {
            // Keep the owner for quarantine if both termination and reset fail.
            if (!hw_.stop_group(s)) return false;
            slots_[s].started = false;
        }
        return unload_slot_locked(s);
    }

    JobResult finish_fault_or_timeout(uint32_t slot, JobState state, uint32_t elapsed_us) noexcept {
        hw_.report(slot, state, elapsed_us);
        hw_.lock_sched();
        if (slots_[slot].aborted) {
            slots_[slot].busy = false;
            slots_[slot].aborted = false;
            hw_.unlock_sched();
            return JobResult::Reset;
        }
        const bool contained = contain_slot_locked(slot, state == JobState::PageFault);
        slots_[slot].busy = false;
        if (!contained) {
            (void)recover_gpu_locked();
        }
        hw_.unlock_sched();
        return state == JobState::Running ? JobResult::TimedOut : JobResult::Faulted;
    }

    /* Level-2 recovery: drain all concurrent slot waiters, reset the GPU and reload FW unless stopping.
     * Caller holds sched_lock and must NOT have its own slot marked busy. */
    bool recover_gpu_locked() noexcept {
        if (lost()) return false;
        __atomic_store_n(&reset_pending_, true, __ATOMIC_RELEASE);
        for (uint32_t i = 0u; i < num_slots_; ++i) {
            if (slots_[i].busy) {
                __atomic_store_n(&slots_[i].aborted, true, __ATOMIC_RELEASE);
                hw_.wake_slot(i);
            }
        }

        /* Wait (bounded) for all sibling polling threads to exit. */
        bool all_idle = false;
        for (uint64_t waited = 0u; waited <= (hw_.stopping ? kShutdownDrainUs : kDrainLimitUs);
             waited += Hw::kRelaxUs) {
            all_idle = true;
            for (uint32_t i = 0u; i < num_slots_; ++i) {
                if (slots_[i].busy) {
                    all_idle = false;
                    break;
                }
            }
            if (all_idle) break;
            hw_.unlock_sched();
            hw_.relax();
            hw_.lock_sched();
        }

        if (!all_idle) {
            lose();
            __atomic_store_n(&reset_pending_, false, __ATOMIC_RELEASE);
            return false;
        }

        const bool reset_ok = hw_.reset_gpu();
        if (reset_ok) {
            hw_.lock_space();
            for (uint32_t i = 0u; i < num_slots_; ++i) {
                slots_[i] = {};
            }
            hw_.unlock_space();
            __atomic_add_fetch(&reset_count_, 1ULL, __ATOMIC_RELAXED);
        } else {
            lose();
        }
        __atomic_store_n(&reset_pending_, false, __ATOMIC_RELEASE);
        return reset_ok;
    }

    Hw hw_{};
    Slot slots_[kMaxSlots]{};
    uint32_t num_slots_ = kMaxSlots;
    uint64_t seq_ = 0ULL;
    uint64_t reset_count_ = 0ULL;
    bool reset_pending_ = false;
    bool lost_ = false;
};

} // namespace malum::rk3588_mali
