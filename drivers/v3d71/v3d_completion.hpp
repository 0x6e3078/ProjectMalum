#pragma once
#include <stdint.h>

namespace malum::v3d {

enum class JobOutcome : uint8_t { Pending, Succeeded, Failed, Cancelled, Expired };

// The worker retires jobs in sequence under the queue lock. Only exceptions
// need storage. Successful frames never evict a failure, even in a long run.
template <unsigned Capacity> struct CompletionHistory {
    static_assert(Capacity > 0);
    uint64_t completed, expiredThrough;
    struct Exception {
        uint64_t sequence;
        JobOutcome outcome;
    } exceptions[Capacity];
    unsigned next;

    void retire(uint64_t seq, bool ok, bool cancelled) noexcept {
        completed = seq;
        if (ok && !cancelled) return;
        expiredThrough = exceptions[next].sequence;
        exceptions[next] = {seq, cancelled ? JobOutcome::Cancelled : JobOutcome::Failed};
        next = (next + 1) % Capacity;
    }

    JobOutcome result(uint64_t seq) const noexcept {
        if (seq > completed) return JobOutcome::Pending;
        if (!seq) return JobOutcome::Succeeded; // empty fence
        if (seq <= expiredThrough) return JobOutcome::Expired;
        unsigned i = next;
        do {
            i = i ? i - 1 : Capacity - 1;
            const auto &entry = exceptions[i];
            if (entry.sequence < seq) break;
            if (entry.sequence == seq) return entry.outcome;
        } while (i != next);
        return JobOutcome::Succeeded;
    }
};

} // namespace malum::v3d
