#pragma once
#include <stdint.h>

#include "v3d_failure.hpp"

namespace malum::v3d {

// program_mmu_and_irqs has the MMU abort a page-table-invalid access and send
// illegal addresses to the scratch page. Every such fault seen on the Pi so far
// (57 in the 2026-12-14..17 UART logs: 10 while binning, 47 while rendering, never
// a write or cap violation) failed its job and reset the GPU. Instead, while a
// control list runs, they are counted and logged and the wait goes on. The job
// keeps its deadline: one the fault really stops still times out and is reset,
// and its buffers stay pinned until it retires. A job that runs on may have read
// scratch bytes where its data was missing; it still completes as Succeeded.
// Write and cap violations, TFU and compute-only jobs, and pi5_v3d_mmu_fatal=1
// keep failing at once. So does a write to the page behind a buffer: that page is
// there for reads only (PageTable::guard).
//
// A job that faults on every tile must not turn into an interrupt storm: after
// kSoftFaultWakes faults the job's waits stop waking for page-table faults, and
// what latched meanwhile is acknowledged once when the wait ends.
struct SoftFaults {
    static constexpr uint32_t kSoftFaultWakes = 8u;

    bool fatal;        // pi5_v3d_mmu_fatal=1
    uint64_t seqno;    // job now running (0: a v1 job)
    uint32_t absorbed; // faults taken in it
    uint64_t total;    // faults taken, all jobs (read without hw_lock)
    uint64_t jobs;     // jobs that took one or more (read without hw_lock)
    uint64_t muted;    // jobs that reached kSoftFaultWakes (read without hw_lock)
    LogGate log;
    uint64_t address; // the newest fault of the running job, and what the job was doing
    uint32_t phase;   // FaultPhase bits

    // Callers hold hw_lock for all of the below.
    void begin(uint64_t seq) noexcept {
        seqno = seq;
        absorbed = 0u;
        address = 0u;
        phase = 0u;
    }

    // hub: HUB status bits a wait returned; pti, errors: the page-table-invalid bit and
    // all MMU error bits; control_list: the wait is for binning or rendering completion.
    bool absorbable(uint32_t hub, uint32_t pti, uint32_t errors, bool control_list) const noexcept {
        return !fatal && control_list && (hub & errors) == pti;
    }

    // True while the running job's waits should leave page-table faults masked.
    bool silenced(bool control_list) const noexcept { return control_list && absorbed >= kSoftFaultWakes; }

    void take() noexcept {
        if (!absorbed) __atomic_add_fetch(&jobs, 1ULL, __ATOMIC_RELAXED);
        if (absorbed < UINT32_MAX) ++absorbed;
        if (absorbed == kSoftFaultWakes) __atomic_add_fetch(&muted, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&total, 1ULL, __ATOMIC_RELAXED);
    }

    // QUERY_QUEUE word [6] bits 8..15.
    uint32_t reported() const noexcept { return absorbed > 0xffu ? 0xffu : absorbed; }
};

// One driver wait that runs past absorbed faults. wait(hub_mask, poll_us, hub) is the
// hardware wait; absorb(hub) takes an absorbable fault out of hub and returns true when
// nothing else is left to report; settle() acknowledges a fault status that latched
// while faults were masked. The deadline is wait's own and absolute, poll_us the
// polling-mode budget of the whole call, so absorbed faults never extend either.
template <class Clock, class Wait, class Absorb, class Settle>
bool wait_past_faults(const SoftFaults &soft, bool control_list, uint32_t pti, uint32_t hub_mask,
                      uint32_t poll_us, Clock now_us, Wait wait, Absorb absorb, Settle settle) noexcept {
    const uint64_t start = now_us();
    for (;;) {
        const bool silenced = soft.silenced(control_list);
        const uint64_t spent = now_us() - start;
        const uint32_t poll = spent >= poll_us ? 0u : static_cast<uint32_t>(poll_us - spent);
        uint32_t hub = 0u;
        const bool got = wait(silenced ? hub_mask & ~pti : hub_mask, poll, hub);
        if (got && (hub & pti) && absorb(hub)) continue;
        if ((silenced || soft.silenced(control_list)) && (hub_mask & pti)) settle();
        return got;
    }
}

// The last fault that was let past, for ioreg: the job, the address, the buffer there as in
// QUERY_QUEUE word [8], and MALUM_FAILF_* bits | FaultPhase << 16.
struct SoftFaultReport {
    uint64_t seqno, address, buffer, flags;
};
enum FaultPhase : uint32_t { kFaultBinning = 1u, kFaultRendering = 2u, kFaultCompute = 4u };

constexpr uint32_t fault_phase_bits(bool rendering, bool binning, bool compute) noexcept {
    return (binning ? kFaultBinning : 0u) | (rendering ? kFaultRendering : 0u) |
           (compute ? kFaultCompute : 0u);
}

constexpr SoftFaultReport soft_fault_report(uint64_t seqno, uint64_t address, uint32_t handle, uint32_t rel,
                                            uint32_t flags, uint32_t phase) noexcept {
    return {seqno, address, handle | (uint64_t{rel} << 32),
            uint64_t{flags | MALUM_FAILF_VA} | (uint64_t{phase} << 16)};
}

// What the waiting job was doing, from the completion bits it waited for.
constexpr const char *fault_phase(bool rendering, bool binning, bool compute) noexcept {
    if (rendering && binning) return "rendering+binning";
    if (rendering && compute) return "rendering+compute";
    if (rendering) return "rendering";
    return binning ? "binning" : "other";
}

} // namespace malum::v3d
