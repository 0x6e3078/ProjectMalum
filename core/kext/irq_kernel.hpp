#pragma once
/* The kernel side of irq_wait.hpp, and registering a device tree node's interrupt. */
#include "irq_wait.hpp"
#include "vma2_kpi.hpp"

namespace malum {

struct KernelWait {
    IOSimpleLock *simple;

    bool init() noexcept { return simple || (simple = kpi_IOSimpleLockAlloc()) != nullptr; }
    uint64_t now_us() const noexcept { return now_usec(); }
    void pause(uint64_t elapsed_us) const noexcept {
        if (elapsed_us < 250u)
            __asm__ volatile("yield");
        else
            udelay(elapsed_us < 2000u ? 1u : 5u);
    }
    static bool may_sleep() noexcept {
        uint64_t daif = 0u;
        __asm__ volatile("mrs %0, daif" : "=r"(daif));
        return (daif & 0x80u) == 0u;
    }
    bool lock() noexcept {
        const bool interrupts = kpi_ml_set_interrupts_enabled(false);
        kpi_IOSimpleLockLock(simple);
        return interrupts;
    }
    void unlock(bool interrupts) noexcept {
        kpi_IOSimpleLockUnlock(simple);
        kpi_ml_set_interrupts_enabled(interrupts);
    }
    bool prepare(void *event, uint32_t us) noexcept {
        uint64_t now = 0u, delta = 0u;
        kpi_clock_get_uptime(&now);
        kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(us) * 1000u, &delta);
        return kpi_assert_wait_deadline(event, kThreadUnint, now + delta) == kThreadWaiting;
    }
    void block() noexcept { (void)kpi_thread_block(nullptr); }
    void wake(void *event) noexcept { (void)kpi_thread_wakeup_prim(event, false, kThreadAwakened); }
};

using DeviceInterrupt = InterruptWait<KernelWait>;

/* Tell EL2 about a GIC-400 interrupt: it routes it to every core, and relays it on cores that need that. */
inline bool relay_spi(uint32_t intid, bool enable) noexcept {
    register uint64_t x0 __asm__("x0") = 0x77770008ULL;
    register uint64_t x1 __asm__("x1") = intid;
    register uint64_t x2 __asm__("x2") = enable ? 1u : 0u;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return x0 == 0u;
}

/* Interrupt `index` of the device tree node at `path`, enabled at the interrupt controller. Null when the image has
 * no such node or IOKit refuses. The node keeps its reference: the handler stays for good. */
inline IOService *take_interrupt(const char *path, int index, IOInterruptHandlerFn handler,
                                 void *context) noexcept {
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(path);
    if (!entry) return nullptr;
    auto *nub = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    if (nub && kpi_IOService_registerInterrupt(nub, index, reinterpret_cast<OSObject *>(nub), handler,
                                               context) == kIOReturnSuccess) {
        if (kpi_IOService_enableInterrupt(nub, index) == kIOReturnSuccess) return nub;
        (void)kpi_IOService_unregisterInterrupt(nub, index);
    }
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
    return nullptr;
}

inline void give_back_interrupt(IOService *nub, int index) noexcept {
    (void)kpi_IOService_disableInterrupt(nub, index);
    (void)kpi_IOService_unregisterInterrupt(nub, index);
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(nub));
}

} // namespace malum
