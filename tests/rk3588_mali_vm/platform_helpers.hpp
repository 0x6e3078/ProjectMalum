// SPDX-License-Identifier: MIT
#pragma once
#include "vma2_kpi.hpp"

namespace malum::platform {
struct ScopedIoLock {
    IOLock *lock;
    explicit ScopedIoLock(IOLock *l) : lock(l) {
        if (lock) {
            CHECK(!lock->held);
            lock->held = true;
        }
    }
    ~ScopedIoLock() {
        if (lock) lock->held = false;
    }
};

struct DeviceDmaRegion {
    OSObject *desc;
    uint64_t phys, size_bytes;
    void release() {
        if (!desc) return;
        kpi_IOGeneralMemoryDescriptor_complete(desc, kIODirectionInOut);
        kpi_OSObject_release(desc);
        desc = nullptr;
    }
    bool alloc(size_t n, size_t alignment) {
        CHECK(alignment == kHostPageSize);
        bool ctrl = n == 3 * kHostPageSize;
        if (fail == (ctrl ? Fail::Control : Fail::Tables)) return false;
        auto *p = descriptor(n, ctrl ? OSObject::Control : OSObject::Table);
        if (kpi_IOGeneralMemoryDescriptor_prepare(p, kIODirectionInOut)) {
            kpi_OSObject_release(p);
            return false;
        }
        desc = p;
        if (fail == (ctrl ? Fail::ControlSegment : Fail::TableSegment) ||
            fail == (ctrl ? Fail::ControlCpu : Fail::TableCpu)) {
            release();
            return false;
        }
        phys = p->pa;
        size_bytes = n;
        // Put successive control pages just outside the configured physical aperture.
        if (!ctrl && fail == Fail::Root) phys = aperture;
        if (ctrl && fail == Fail::Ring) phys = aperture;
        if (ctrl && fail == Fail::Sync) phys = aperture - kHostPageSize;
        if (ctrl && fail == Fail::Context) phys = aperture - 2 * kHostPageSize;
        return true;
    }
};
} // namespace malum::platform
