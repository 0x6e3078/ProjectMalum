#include "wifi_native_sae_join.hpp"

namespace malum::wifi_native::native {

void SaeJoin::reset() noexcept {
    exchange_.reset();
    erase_secret(password_, sizeof(password_));
    armed_ = begin_ = stop_ = running_ = false;
    count_ = 0;
}

bool SaeJoin::arm(ByteView password, ByteView ssid, const uint8_t *own, uint64_t now_us) noexcept {
    // The request can come in while the join command is still being answered.
    const bool begin = begin_;
    reset();
    if (!password.count || password.count > sizeof(password_) || ssid.count > sizeof(ssid_)) return false;
    begin_ = begin;
    can_swap_ = false;
    mem_copy(password_, password.bytes, password.count);
    mem_copy(ssid_, ssid.bytes, ssid.count);
    mem_copy(own_, own, sizeof(own_));
    password_bytes_ = static_cast<uint8_t>(password.count);
    ssid_bytes_ = static_cast<uint8_t>(ssid.count);
    since_us_ = now_us;
    armed_ = true;
    return true;
}

void SaeJoin::event(unsigned what, ByteView frame) noexcept {
    if (what == 1) {
        begin_ = true;
    } else if (what == 3) {
        stop_ = true;
    } else if (what == 2 && count_ < kFrames && frame.count <= kSaeFrameMax) {
        auto &slot = frames_[(head_ + count_++) % kFrames];
        slot.bytes = static_cast<uint16_t>(frame.count);
        mem_copy(slot.data, frame.bytes, frame.count);
    }
}

void SaeJoin::swap_method() noexcept {
    if (!can_swap_) return;
    if (same_bytes(swapped_, peer_, 6))
        mem_zero(swapped_, sizeof(swapped_));
    else
        mem_copy(swapped_, peer_, sizeof(swapped_));
}

SaeJoin::Result SaeJoin::fail(ControlLink &radio, uint16_t reason) noexcept {
    // Reason 15 means the access point understood us and the password is wrong. Anything else may be the method.
    if (reason != 15) swap_method();
    klog("[MALUM-WIFI-NATIVE] SAE failed (status=%u reason=%u tries=%u)\n", exchange_.status(), reason,
         tries_);
    radio.abandon(reason);
    reset();
    return Result::Failed;
}

SaeJoin::Result SaeJoin::service(ControlLink &radio, const StationBss &bss, SaeExchange::Random random,
                                 uint64_t now_us) noexcept {
    if (!armed_) return Result::Idle;
    if (stop_ || radio.station() != ControlLink::Station::Joining) return fail(radio, 1);
    bool send = false;
    if (begin_) {
        begin_ = false;
        mem_copy(peer_, bss.bssid, sizeof(peer_));
        can_swap_ = bss.sae_h2e;
        // Both sides must use the hash if both say they can, and the firmware speaks for us.
        const bool hash =
            bss.sae_h2e && radio.firmware_sae_pwe() != same_bytes(swapped_, peer_, sizeof(peer_));
        running_ =
            exchange_.start({password_, password_bytes_}, {ssid_, ssid_bytes_}, own_, peer_, hash, random);
        klog("[MALUM-WIFI-NATIVE] SAE started (hash_to_element=%u offered=%u ok=%u)\n", hash, bss.sae_h2e,
             running_);
        if (!running_) return fail(radio, 1);
        send = true;
    }
    while (count_ && running_ && !send) {
        const auto &slot = frames_[head_];
        const auto step = exchange_.input({slot.data, slot.bytes});
        head_ = (head_ + 1) % kFrames;
        --count_;
        if (step == SaeExchange::Step::Failed)
            return fail(radio, exchange_.confirming() && exchange_.status() ? 15 : 1);
        if (step == SaeExchange::Step::Accepted) {
            armed_ = running_ = false;
            erase_secret(password_, sizeof(password_));
            if (radio.finish_sae(exchange_.pmkid())) return Result::Accepted;
            return fail(radio, 1);
        }
        send = step == SaeExchange::Step::Send;
    }
    if (send) {
        tries_ = 1;
        since_us_ = now_us;
        (void)radio.send_sae(exchange_.frame(), bss);
    } else if (now_us - since_us_ > (running_ ? kAnswerUs : kRequestUs)) {
        // Many access points say nothing at all when the password is wrong.
        if (!running_ || tries_ == kTries) return fail(radio, running_ && exchange_.confirming() ? 15 : 1);
        ++tries_;
        since_us_ = now_us;
        (void)radio.send_sae(exchange_.repeat(), bss);
    }
    return Result::Idle;
}

} // namespace malum::wifi_native::native
