/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_sdio_dat1.hpp"

namespace malum::wifi_native::sdio {

constexpr int kThreadWaiting = -1;
namespace {
constexpr unsigned kDat1IntId = 306; // BCM2712 SDIO2 GIC SPI 274.
constexpr uint32_t kCccrIen = 4;
constexpr uint32_t kCccrIntPending = 5;
constexpr uint8_t kFunctionInterrupts = 0x06;
constexpr uint8_t kMasterAndFunctions = 7;

int64_t relay(bool enable) noexcept {
    register uint64_t x0 __asm__("x0") = 0x77770008ULL; // Existing Pectin EL2 SPI relay ABI.
    register uint64_t x1 __asm__("x1") = kDat1IntId;
    register uint64_t x2 __asm__("x2") = enable ? 1u : 0u;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return static_cast<int64_t>(x0);
}
} // namespace

bool Dat1Interrupt::start() noexcept {
    lock_ = kpi_IOSimpleLockAlloc();
    if (!lock_) return false;
    IORegistryEntry *entry = kpi_IOBSDRegistryEntryForDeviceTree(const_cast<char *>("/arm-io/sdio2"));
    if (!entry) return false;
    nub_ = reinterpret_cast<IOService *>(const_cast<OSObject *>(
        kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(entry), "IOService")));
    if (!nub_) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(entry));
        return false;
    }
    const auto rc =
        kpi_IOService_registerInterrupt(nub_, 0, reinterpret_cast<OSObject *>(nub_), handle, this);
    if (rc != kIOReturnSuccess) return false;
    registered_ = true;
    if (kpi_IOService_enableInterrupt(nub_, 0) != kIOReturnSuccess || relay(true) != 0) return false;
    relay_armed_ = true;

    if (!host_.read(0, kCccrIen, original_ien_)) return false;
    ien_changed_ = true;
    if (!host_.write(0, kCccrIen, original_ien_ | kMasterAndFunctions)) return false;
    if (!rearm_after_drain()) return false;
    klog("[MALUM-WIFI-NATIVE] SDIO2 DAT1 enabled (GIC INTID=%u)\n", kDat1IntId);
    return true;
}

Dat1Interrupt::~Dat1Interrupt() {
    if (registered_) {
        host_.enable_dat1(false);
        // IOInterruptController::disableInterrupt waits for the active handler outside interrupt context.
        (void)kpi_IOService_disableInterrupt(nub_, 0);
        if (relay_armed_) (void)relay(false);
        (void)kpi_IOService_unregisterInterrupt(nub_, 0);
        // A running handler can only have masked the signal, never enabled it.
        if (ien_changed_) (void)host_.write(0, kCccrIen, original_ien_);
        klog("[MALUM-WIFI-NATIVE] SDIO2 DAT1 disabled (interrupts=%u)\n", count());
    }
    if (nub_) kpi_OSObject_release(reinterpret_cast<const OSObject *>(nub_));
    if (lock_) kpi_IOSimpleLockFree(lock_);
}

void Dat1Interrupt::handle(OSObject *, void *context, IOService *, int) noexcept {
    auto &irq = *static_cast<Dat1Interrupt *>(context);
    kpi_IOSimpleLockLock(irq.lock_);
    if (irq.armed_ && irq.host_.dat1_asserted()) {
        irq.host_.enable_dat1(false);
        irq.armed_ = false;
        irq.pending_ = true;
        __atomic_add_fetch(&irq.count_, 1u, __ATOMIC_RELAXED);
        (void)kpi_thread_wakeup_prim(&irq.pending_, true, 0);
    }
    kpi_IOSimpleLockUnlock(irq.lock_);
}

bool Dat1Interrupt::rearm_after_drain(unsigned retries) noexcept {
    uint8_t card_pending = 0;
    if (!host_.read(0, kCccrIntPending, card_pending)) return false;
    const bool card_has_work = card_pending & kFunctionInterrupts;
    // The mailbox ACK can take effect after the last F2 read. Keep DAT1
    // masked and let the owner check again without generating a level storm.
    if (!card_has_work)
        early_ = 0;
    else if (early_ < retries)
        ++early_;
    else
        kpi_IOSleep(1);
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(lock_);
    if (card_has_work) {
        if (armed_) host_.enable_dat1(false);
        armed_ = false;
        pending_ = true;
    } else if (!armed_) {
        armed_ = true;
        host_.enable_dat1(true);
    }
    kpi_IOSimpleLockUnlock(lock_);
    kpi_ml_set_interrupts_enabled(interrupts);
    return true;
}

void Dat1Interrupt::kick() noexcept {
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(lock_);
    if (!pending_) {
        pending_ = true;
        (void)kpi_thread_wakeup_prim(&pending_, true, 0);
    }
    kpi_IOSimpleLockUnlock(lock_);
    kpi_ml_set_interrupts_enabled(interrupts);
}

bool Dat1Interrupt::take() noexcept {
    const bool ready = pending_;
    pending_ = false;
    return ready;
}

bool Dat1Interrupt::wait(uint64_t deadline_abs) noexcept {
    const bool interrupts = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(lock_);
    const bool immediate = take();
    const int wait_state = immediate ? 0 : kpi_assert_wait_deadline(&pending_, kThreadUnint, deadline_abs);
    kpi_IOSimpleLockUnlock(lock_);
    kpi_ml_set_interrupts_enabled(interrupts);
    if (immediate) return true;
    if (wait_state != kThreadWaiting) return false;
    (void)kpi_thread_block(nullptr);
    const bool enabled = kpi_ml_set_interrupts_enabled(false);
    kpi_IOSimpleLockLock(lock_);
    const bool received = take();
    kpi_IOSimpleLockUnlock(lock_);
    kpi_ml_set_interrupts_enabled(enabled);
    return received;
}

} // namespace malum::wifi_native::sdio
