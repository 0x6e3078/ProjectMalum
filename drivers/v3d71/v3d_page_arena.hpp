#pragma once
#include <stdint.h>

namespace malum::v3d {

// GPU page numbers are in 4 KiB units. Allocation granularity is 64 KiB.
// Keep holes in first-fit order, using the last hole to fill a vacancy.
// That order is observable in the addresses returned to rendering clients.
//
// Every hole ends below the frontier at a live reservation (neighbouring
// holes are joined, and one that reaches the frontier lowers it), and no
// two holes end at the same one. So there are never more holes than live
// reservations: a Capacity of the reservation count can hold all of them.
// With less, a release that finds the table full cannot be recorded and
// its addresses are gone until the arena is reset; 'lost' counts them.
struct PageRange {
    uint32_t first, end;
    uint32_t count() const { return end - first; }
};

template <uint32_t Entries, uint32_t Capacity> struct PageArena {
    static constexpr uint32_t group = 16;
    static constexpr uint32_t base = 0x01000000u >> 12;
    static constexpr uint32_t limit = Entries - group;
    static constexpr uint32_t storage_bytes = sizeof(PageRange) * Capacity;
    static_assert(Entries > base + group && Capacity);

    PageRange *holes;
    uint32_t used, frontier;
    uint32_t lost; /* pages released while the hole table was full */

    void reset(PageRange *storage) {
        holes = storage;
        used = 0;
        frontier = base;
        lost = 0;
    }

    PageRange take(uint32_t pages) {
        if (!pages || pages >= limit - base) return {};
        const auto size = (pages + group - 1) & ~(group - 1);
        for (unsigned i = 0; i < used; ++i) {
            PageRange &candidate = holes[i];
            if (candidate.count() < size) continue;
            const PageRange result{candidate.first, candidate.first + size};
            candidate.first = result.end;
            if (candidate.first == candidate.end) erase(i);
            return result;
        }

        // Preserve the strict high-water limit of the original 4 GiB layout.
        if (size >= limit - frontier) return {};
        const auto start = frontier;
        frontier += size;
        return {start, frontier};
    }

    void give(PageRange returned) {
        if (returned.first < base || returned.first >= returned.end || returned.end > frontier) return;
        // A release can join the two holes on either side. Restart the
        // search after each swap so both are removed in first-fit order.
        while (join(returned)) {
        }
        if (returned.end == frontier)
            frontier = returned.first;
        else if (used < Capacity)
            holes[used++] = returned;
        else
            lost += returned.count();
    }

  private:
    void erase(unsigned i) {
        --used;
        if (i != used) holes[i] = holes[used];
    }

    bool join(PageRange &range) {
        for (unsigned i = 0; i < used; ++i) {
            const PageRange other = holes[i];
            if (other.end == range.first)
                range.first = other.first;
            else if (other.first == range.end)
                range.end = other.end;
            else
                continue;
            erase(i);
            return true;
        }
        return false;
    }
};

} // namespace malum::v3d
