#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_sdio_bcm2712.hpp"

namespace malum::wifi_native::sdio {

// The interrupt filter only masks/latches DAT1. The single SDIO owner drains F1/F2 in thread context.
class Dat1Interrupt {
  public:
    explicit Dat1Interrupt(Bcm2712Host &host) noexcept : host_(host) {}
    ~Dat1Interrupt();
    Dat1Interrupt(const Dat1Interrupt &) = delete;
    Dat1Interrupt &operator=(const Dat1Interrupt &) = delete;

    bool start() noexcept;
    // `retries`: how many times in a row the caller may look again at once when the card says it has more
    // work. After that, and by default always, this waits 1 ms.
    bool rearm_after_drain(unsigned retries = 0) noexcept;
    bool wait(uint64_t deadline_abs) noexcept;
    // Ends a wait() from another thread, for a packet to send.
    void kick() noexcept;
    unsigned count() const noexcept { return __atomic_load_n(&count_, __ATOMIC_RELAXED); }

  private:
    static void handle(OSObject *, void *context, IOService *, int) noexcept;
    bool take() noexcept;
    Bcm2712Host &host_;
    IOService *nub_ = nullptr;
    IOSimpleLock *lock_ = nullptr;
    unsigned count_ = 0;
    unsigned early_ = 0;
    uint8_t original_ien_ = 0;
    bool registered_ = false;
    bool relay_armed_ = false;
    bool ien_changed_ = false;
    bool pending_ = false;
    bool armed_ = false;
};

} // namespace malum::wifi_native::sdio
