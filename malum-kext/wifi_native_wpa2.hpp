#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

#include "cyw43455_station.hpp"

namespace ravyn::wifi_native::native {

/* IEEE 802.11i WPA2-PSK 4-Way Handshake and Group Key Handshake engine.
 *
 * Uses the 32-byte PMK provided by macOS WCL in apple80211AssocCandidates (+0x40)
 * so Raspberry Pi CYW43455 firmware (7.45.265, which omits the in-firmware supplicant)
 * completes WPA2-PSK authentication, PTK/GTK installation, and periodic GTK rekeying
 * transparently inside the native macOS IO80211 driver.
 */
class Wpa2Supplicant {
  public:
    static constexpr size_t kMaxReplyBytes = 14 + 4 + 95 + kRsnIeMax;

    enum class Action : uint8_t {
        None,
        SendM2,
        InstallPtkGtkAndSendM4,
        InstallGtkAndSendG2,
        MicMismatch,
    };

    struct Result {
        Action action = Action::None;
        uint8_t reply[kMaxReplyBytes]{};
        size_t reply_len = 0;
        uint8_t tk[16]{};
        uint8_t gtk[16]{};
        uint8_t rsc[8]{};
        uint8_t gtk_index = 1;
        bool have_gtk = false;
    };

    using Aes128DecryptFn = bool (*)(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;

    void reset() noexcept;
    bool arm(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6], ByteView assoc_rsn,
             uint64_t entropy_seed) noexcept;
    bool armed() const noexcept { return armed_; }
    bool ptk_installed() const noexcept { return ptk_installed_; }

    void process_eapol(ByteView ethernet_frame, Aes128DecryptFn aes_dec, Result &out) noexcept;

    // Crypto primitives exposed for host self-testing.
    static void sha1(const uint8_t *data, size_t len, uint8_t out[20]) noexcept;
    static void hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len,
                          uint8_t out[20]) noexcept;
    static void derive_ptk(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                           const uint8_t anonce[32], const uint8_t snonce[32], uint8_t ptk[48]) noexcept;
    static bool aes_key_unwrap(const uint8_t kek[16], const uint8_t *cipher, size_t cipher_len,
                               uint8_t *plain, size_t &plain_len, Aes128DecryptFn aes_dec) noexcept;

  private:
    bool armed_ = false;
    bool have_ptk_ = false;
    bool ptk_installed_ = false;
    bool have_replay_ = false;
    uint8_t pmk_[32]{};
    uint8_t aa_[6]{};
    uint8_t spa_[6]{};
    uint8_t snonce_[32]{};
    uint8_t anonce_[32]{};
    uint8_t kck_[16]{};
    uint8_t kek_[16]{};
    uint8_t tk_[16]{};
    uint8_t last_replay_[8]{};
    uint8_t assoc_rsn_[kRsnIeMax]{};
    size_t assoc_rsn_len_ = 0;
    uint32_t nonce_counter_ = 0;
};

struct PendingEapolReply {
    bool active;
    uint8_t frame[Wpa2Supplicant::kMaxReplyBytes];
    size_t frame_len;
    Wpa2Supplicant::Action action;
    uint8_t tk[sizeof(Wpa2Supplicant::Result::tk)];
    uint8_t gtk[sizeof(Wpa2Supplicant::Result::gtk)];
    uint8_t rsc[6];
    uint8_t gtk_index;
    bool have_gtk;
    unsigned attempts;
};

static_assert(sizeof(PendingEapolReply::tk) == sizeof(Wpa2Supplicant::Result::tk));
static_assert(sizeof(PendingEapolReply::gtk) == sizeof(Wpa2Supplicant::Result::gtk));
static_assert(sizeof(PendingEapolReply::rsc) <= sizeof(Wpa2Supplicant::Result::rsc));
static_assert(sizeof(PendingEapolReply::frame) == sizeof(Wpa2Supplicant::Result::reply));

inline bool stage_pending_eapol(PendingEapolReply &p, const Wpa2Supplicant::Result &res) noexcept {
    if (res.reply_len > sizeof(p.frame)) return false;
    p.active = true;
    for (size_t i = 0; i < res.reply_len; ++i)
        p.frame[i] = res.reply[i];
    p.frame_len = res.reply_len;
    p.action = res.action;
    for (size_t i = 0; i < sizeof(p.tk); ++i)
        p.tk[i] = res.tk[i];
    for (size_t i = 0; i < sizeof(p.gtk); ++i)
        p.gtk[i] = res.gtk[i];
    for (size_t i = 0; i < sizeof(p.rsc); ++i)
        p.rsc[i] = res.rsc[i];
    p.gtk_index = res.gtk_index;
    p.have_gtk = res.have_gtk;
    p.attempts = 0;
    return true;
}

bool aes128_decrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;

} // namespace ravyn::wifi_native::native
