#pragma once
/* Speed options of the native Wi-Fi driver (boot-arg malum_wifi_fast=<sum of bits>) and the parts of them that
 * run without hardware. Sources: SD Host Controller and SDIO simplified specifications, the CYW43455 datasheet
 * (002-15051, section 9.1 and table 21) and the Pi 5 firmware device tree. See docs/WIFI_PERF.md. */

#include <stddef.h>
#include <stdint.h>

namespace malum::wifi_native {

enum FastBit : uint32_t {
    kFastDdr50 = 1u << 0, /* SDIO data on both clock edges: 400 instead of 200 Mbit/s on the wire */
    kFastDma = 1u << 1,   /* ADMA2 for transfers of 512 bytes and more, instead of CPU copies from the FIFO */
    kFastIrq = 1u << 2,   /* sleep until the chip raises DAT1 or a packet is queued, instead of 1 ms polls */
    kFastBusy = 1u << 3,  /* no sleep while frames are moving, FIFO copies without per-word barriers, one
                             command per sent frame, received frames handed over in groups */
    kFastBlockAck = 1u << 4, /* ask for the largest 802.11n/ac receive window, 64 frames */
    kFastNoSleep = 1u << 5,  /* 802.11 power save off: the Pi is on mains power */
    kFastPool = 1u << 6,     /* 2048 instead of 512 packet buffers shared with macOS */
    kFastPriority = 1u << 7, /* voice, video and background packets use their own 802.11e queues */
    kFastAll = (1u << 8) - 1u,
};

/* What runs without the boot-arg: the fastest of the sums measured on a Pi 5, see docs/WIFI_PERF.md. */
inline constexpr uint32_t kFastDefault = kFastDdr50 | kFastIrq | kFastBusy;

// Boot-arg malum_wifi_diag=<sum of bits>: tells the causes of lost frames apart. Transmit power is not touched.
enum : uint32_t {
    kDiagCounters = 1u << 0, // log every firmware total that changed since the last link report
    kDiagNoNoise = 1u << 1,  // do not ask for the noise level once a second
    kDiagFewTries = 1u << 2, // leave the retry limits at the firmware's own values, see kFrameTries
    kDiagNoCoex = 1u << 3,   // no Bluetooth coexistence in the Wi-Fi firmware
    kDiagSlowRate = 1u << 4, // send everything at 24 Mbit/s, which needs far less signal than the fast rates
    kDiagNoScans = 1u << 5,  // answer scans with nothing while connected, so the radio stays on its channel
};

/* How often the radio sends a frame before it gives up. The firmware starts with 7 (short) and 6 (long), and on a
 * Pi 5 in a busy home 1 to 3% of the pings were lost that way.
 * With 15 none of 800 was. A frame nobody answers now holds the queue for about 50 ms instead of 10. */
inline constexpr uint32_t kFrameTries = 15;

constexpr uint32_t fast_options(bool present, uint32_t value) noexcept {
    return (present ? value : kFastDefault) & kFastAll;
}

/* Which options an SDIO data error takes away. DDR50 goes first, since it halves the timing margin; an error
 * without it is blamed on DMA. An option that was taken away stays off until the next boot. */
class FastLink {
  public:
    constexpr void allow(uint32_t options) noexcept { allowed_ = options & ~banned_; }
    constexpr bool on(FastBit bit) const noexcept { return (allowed_ & bit) != 0; }
    constexpr void ban(FastBit bit) noexcept {
        banned_ |= bit;
        allowed_ &= ~static_cast<uint32_t>(bit);
    }
    constexpr void data_error() noexcept {
        if (on(kFastDdr50))
            ban(kFastDdr50);
        else if (on(kFastDma))
            ban(kFastDma);
    }

  private:
    uint32_t allowed_ = 0;
    uint32_t banned_ = 0;
};

/* 64-bit ADMA2 descriptor, SD Host Controller specification 3.00. */
struct __attribute__((packed, aligned(4))) AdmaDescriptor {
    uint16_t control; /* 0x21 = valid, transfer data; 0x02 = last */
    uint16_t length;  /* 0 means 65536 */
    uint32_t low, high;
};
static_assert(sizeof(AdmaDescriptor) == 12);

struct DmaSegment {
    uint64_t address;
    uint32_t bytes;
};

/* Describes the first `bytes` of a buffer made of these segments. Returns the descriptor count, 0 if the
 * buffer is too small or a piece is not a multiple of 4 bytes at a 4-byte address. */
constexpr unsigned build_adma(AdmaDescriptor *out, unsigned capacity, const DmaSegment *segments,
                              unsigned segment_count, uint32_t bytes) noexcept {
    if (!bytes || (bytes & 3u)) return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < segment_count && bytes; ++i) {
        uint64_t address = segments[i].address;
        uint32_t left = segments[i].bytes < bytes ? segments[i].bytes : bytes;
        while (left) {
            const uint32_t piece = left > 65536u ? 65536u : left;
            if (count == capacity || (address & 3u) || (piece & 3u)) return 0;
            out[count++] = {0x21u, static_cast<uint16_t>(piece), static_cast<uint32_t>(address),
                            static_cast<uint32_t>(address >> 32)};
            address += piece;
            left -= piece;
            bytes -= piece;
        }
    }
    if (bytes || !count) return 0;
    out[count - 1].control |= 2u;
    return count;
}

/* Test data for the DDR50 check: every byte lane sees fast toggles, long runs and noise. */
constexpr uint32_t link_pattern(uint32_t round, uint32_t word) noexcept {
    switch (round & 3u) {
    case 0:
        return (word & 1u) ? 0x0f0f0f0fu : 0xf0f0f0f0u; /* all four data lines flip on every edge */
    case 1:
        return (word & 1u) ? 0xffffffffu : 0u;
    case 2:
        return 0x01020408u << (word & 3u);
    default: {
        uint32_t x = (round * 0x9e3779b9u) ^ (word * 0x85ebca6bu) ^ 0x5bd1e995u;
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    }
    }
}

} // namespace malum::wifi_native
