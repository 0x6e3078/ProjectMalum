#pragma once
// What macOS is told about the link while it is up.
#include "cyw43455_scan.hpp"

namespace malum::wifi_native {

// Running totals kept by the firmware. They wrap at 32 bits.
struct FirmwareTotals {
    uint32_t tx, tx_fail, tx_retry, beacons;
};

inline constexpr uint32_t kFirmwareCounterBytes = 1300;

// The flat "counters" block: version, length, then one 32-bit total after another. Versions from 30 on
// use a list of tagged blocks instead and are not read here.
constexpr bool parse_firmware_counters(ByteView data, FirmwareTotals &totals) noexcept {
    constexpr uint32_t tx = 4, tx_retry = 12, beacons = 344, tx_fail = 432, needed = 436;
    if (data.count < needed) return false;
    const unsigned version = load_le16(data.bytes), length = load_le16(data.bytes + 2);
    if (!version || version >= 30 || length < needed) return false;
    totals = {load_le32(data.bytes + tx), load_le32(data.bytes + tx_fail), load_le32(data.bytes + tx_retry),
              load_le32(data.bytes + beacons)};
    return true;
}

constexpr FirmwareTotals since(const FirmwareTotals &now, const FirmwareTotals &before) noexcept {
    return {now.tx - before.tx, now.tx_fail - before.tx_fail, now.tx_retry - before.tx_retry,
            now.beacons - before.beacons};
}

// One access point sends about ten beacons a second. Far more means the field is something else.
constexpr bool plausible_beacons(uint32_t beacons, uint64_t elapsed_us) noexcept {
    return beacons <= elapsed_us / 10000u + 10u;
}

// What the link did between two reports.
struct LinkChange {
    uint32_t rx; // Frames that reached the driver.
    FirmwareTotals firmware;
    bool firmware_known;
};

// Turns running totals into one report every five seconds. Only real counts: with the access point gone
// they stay at zero, and macOS leaves by itself.
class LinkReporter {
  public:
    static constexpr uint64_t kPeriodUs = 5000000;
    static constexpr unsigned kTries = 3;

    void stop() noexcept {
        running_ = false;
        failed_ = 0;
    }
    bool due(uint64_t now) const noexcept { return !running_ || now - reported_us_ >= kPeriodUs; }
    // False once the firmware has failed to answer several times in a row, or answered nonsense.
    bool asks() const noexcept { return failed_ < kTries; }

    // `totals` is null without an answer. The first call of a connection only takes the starting values and
    // returns false.
    bool update(uint64_t now, const FirmwareTotals *totals, uint64_t rx, LinkChange &change) noexcept {
        const bool first = !running_;
        if (first) known_ = false;
        running_ = true;
        reported_us_ = now;
        change = {static_cast<uint32_t>(rx - rx_), {}, false};
        rx_ = rx;
        if (!totals) {
            if (asks()) ++failed_;
        } else {
            failed_ = 0;
            const auto counts = since(*totals, totals_);
            if (known_ && plausible_beacons(counts.beacons, now - totals_us_)) {
                change.firmware = counts;
                change.firmware_known = true;
            } else if (known_) {
                failed_ = kTries;
            }
            totals_ = *totals;
            totals_us_ = now;
            known_ = true;
        }
        return !first;
    }

  private:
    bool running_ = false, known_ = false;
    unsigned failed_ = 0;
    uint64_t reported_us_ = 0, totals_us_ = 0, rx_ = 0;
    FirmwareTotals totals_{};
};

} // namespace malum::wifi_native
