#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include <stdint.h>

// IOServiceOpen type 0. IOConnectCallStructMethod with one complete request
// and one complete reply. Addresses and GPIO numbers are never MMIO offsets.
#define RP1_GPIO_SERVICE "MalumRP1GPIO"
#define RP1_I2C_SERVICE "MalumRP1I2C"
#define RP1_SPI_SERVICE "MalumRP1SPI"
enum RP1Operation {
    RP1Inventory,
    RP1Claim,
    RP1Read,
    RP1Write,
    RP1Release,
    RP1Edges,
    RP1I2CTransfer,
    RP1SPITransfer,
    RP1Watch
};
enum RP1Bias { RP1NoPull, RP1PullUp, RP1PullDown };
enum RP1Direction { RP1Input, RP1Output };
enum RP1Edge { RP1Falling = 1, RP1Rising = 2 };
enum { RP1MaxBytes = 256, RP1Version = 1 };

typedef struct {
    uint32_t version;
    uint32_t target; // GPIO number, 7-bit I2C address, or SPI chip select
    uint32_t direction, bias, level;
    uint32_t mode, hz; // SPI mode 0..3, maximum clock
    uint32_t writeCount, readCount;
    uint32_t timeoutMs; // RP1Edges only, zero returns immediately
    uint8_t bytes[RP1MaxBytes];
} RP1Request;

typedef struct {
    uint32_t version;
    uint32_t reserved, claimed; // GPIO bitmaps. Claimed includes all connections.
    uint32_t i2cHz, spiMask;    // Only the opened controller supplies inventory.
    uint32_t level, edges;
    uint32_t hz, count;
    uint32_t interrupts, rising, falling;
    uint8_t bytes[RP1MaxBytes];
} RP1Reply;
