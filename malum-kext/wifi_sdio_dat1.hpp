#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_sdio_bcm2712.hpp"

namespace ravyn::wifi_native::sdio {

// The interrupt filter only masks/latches DAT1. The single SDIO owner drains F1/F2 in thread context.
class Dat1Interrupt {
  public:
    explicit Dat1Interrupt(Bcm2712Host &host) noexcept : host_(host) {}
    ~Dat1Interrupt();
    Dat1Interrupt(const Dat1Interrupt &) = delete;
    Dat1Interrupt &operator=(const Dat1Interrupt &) = delete;

    bool start() noexcept;
    bool rearm_after_drain() noexcept;
    bool wait(uint64_t deadline_abs) noexcept;
    unsigned count() const noexcept { return __atomic_load_n(&count_, __ATOMIC_RELAXED); }

  private:
    static void handle(OSObject *, void *context, IOService *, int) noexcept;
    bool take() noexcept;
    Bcm2712Host &host_;
    IOService *nub_ = nullptr;
    IOSimpleLock *lock_ = nullptr;
    unsigned count_ = 0;
    uint8_t original_ien_ = 0;
    bool registered_ = false;
    bool relay_armed_ = false;
    bool ien_changed_ = false;
    bool pending_ = false;
    bool armed_ = false;
};

} // namespace ravyn::wifi_native::sdio
