#include "radio_pins.hpp"

namespace malum::radio {
namespace {
IOSimpleLock *g_lock = nullptr;
} // namespace

void init_pins() noexcept {
    if (!g_lock) g_lock = kpi_IOSimpleLockAlloc();
}

uint32_t update_pins(const MmioRegion &region, uint32_t offset, uint32_t mask, uint32_t value) noexcept {
    if (g_lock) kpi_IOSimpleLockLock(g_lock);
    const uint32_t original = region.rd32(offset);
    region.wr32(offset, (original & ~mask) | (value & mask));
    if (g_lock) kpi_IOSimpleLockUnlock(g_lock);
    return original & mask;
}

} // namespace malum::radio
