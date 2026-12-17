#pragma once
#include "v3d71_hw.hpp"

namespace ravyn::v3d {

// Each display buffer has its own slot. Serialize access under the V3D lock.
// The BO table owns the underlying pages, until replacement under the same lock.
struct DisplayMapping {
    uint64_t physical;
    BoCreateResult buffer;

    bool owns(uint32_t handle) const noexcept { return handle && buffer.handle == handle; }

    bool contains(uint32_t address) const noexcept {
        return buffer.handle && address >= buffer.gpu_va && address - buffer.gpu_va < buffer.aligned_size;
    }

    template <class Map>
    bool resolve(uint64_t base, size_t bytes, BoCreateResult &out, Map map, bool in_use) noexcept {
        if (!base || !bytes) return false;
        if (!buffer.handle || physical != base || bytes > buffer.aligned_size) {
            if (in_use) return false;
            const auto *bo = map(base, bytes);
            if (!bo) return false;
            physical = base;
            buffer = {bo->handle, bo->gpu_va, bo->size_bytes};
        }
        out = buffer;
        return true;
    }
};

} // namespace ravyn::v3d
