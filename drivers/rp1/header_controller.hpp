#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "header_config.hpp"
#include "header_pins.hpp"
#include "rp1_msi.hpp"
#include "vma2_kpi.hpp"

namespace malum::header {
struct Interrupts {
    IOService *nub;
    uint32_t enabled;
    bool prepare(uint64_t base) noexcept;
    bool route(unsigned vector, IOInterruptHandlerFn handler, void *argument) noexcept;
    void acknowledge(unsigned vector) noexcept { rp1::msi::acknowledge(source(vector)); }
};
struct Service {
    IOService *node;
    CustomMetaClass type;
};
struct Controller {
    Interrupts irq;
    IOSimpleLock *edgeLock;
    uint32_t watched;
    struct Events {
        uint32_t rising, falling;
    } events[pinCount];
    Bank<MmioRegion> bank;
    Config config;
    IOLock *lock;
    Claims claims;
    MmioRegion wire, ssi, clocks;
    Service gpio, i2c, spi;
    CustomMetaClass clientClass, serialClass, peripheralClass;
    uint64_t *clientMethods, *serialMethods;
    uint32_t clientBytes;
};
extern Controller *board;
void publishSerial() noexcept;
} // namespace malum::header
