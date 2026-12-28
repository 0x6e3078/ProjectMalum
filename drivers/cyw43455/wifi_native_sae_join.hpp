#pragma once
/* Runs the SAE exchange for one join: takes the firmware's authentication events, answers them from the radio
 * worker and gives the result back to the firmware, which then associates. */

#include "cyw43455_link.hpp"
#include "wifi_native_sae.hpp"

namespace malum::wifi_native::native {

class SaeJoin {
  public:
    enum class Result : uint8_t { Idle, Accepted, Failed };

    void reset() noexcept;
    // The join has been handed to the firmware, which will ask for the exchange.
    bool arm(ByteView password, ByteView ssid, const uint8_t *own, uint64_t now_us) noexcept;
    // ControlLink::ExternalAuth. Called while a frame is being received, so it only takes notes.
    void event(unsigned what, ByteView frame) noexcept;
    // Accepted and Failed are reported once. Failed has already told the firmware.
    Result service(ControlLink &radio, const StationBss &bss, SaeExchange::Random random,
                   uint64_t now_us) noexcept;
    bool waiting() const noexcept { return armed_; }
    const uint8_t *pmk() const noexcept { return exchange_.pmk(); }
    // The access point took the password but not the association: use the other method with it next time.
    void association_refused() noexcept { swap_method(); }

  private:
    static constexpr uint64_t kAnswerUs = 1000000, kRequestUs = 5000000;
    static constexpr unsigned kTries = 4, kFrames = 3;

    Result fail(ControlLink &radio, uint16_t reason) noexcept;
    void swap_method() noexcept;

    SaeExchange exchange_;
    bool armed_ = false, begin_ = false, stop_ = false, running_ = false;
    unsigned tries_ = 0;
    uint64_t since_us_ = 0;
    unsigned head_ = 0, count_ = 0;
    struct {
        uint16_t bytes;
        uint8_t data[kSaeFrameMax];
    } frames_[kFrames]{};
    uint8_t own_[6]{}, peer_[6]{};
    uint8_t ssid_[32]{}, password_[64]{};
    uint8_t ssid_bytes_ = 0, password_bytes_ = 0;
    // Kept across joins.
    uint8_t swapped_[6]{};
    bool can_swap_ = false;
};

} // namespace malum::wifi_native::native
