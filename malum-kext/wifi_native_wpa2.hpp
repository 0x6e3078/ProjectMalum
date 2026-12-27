#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

#include "cyw43455_station.hpp"

namespace malum::wifi_native::native {

/* 4-Way Handshake and Group Key Handshake engine for WPA2-PSK and, after an SAE exchange, WPA3-Personal.
 *
 * Uses the 32-byte PMK provided by macOS WCL in apple80211AssocCandidates (+0x40)
 * so Raspberry Pi CYW43455 firmware (7.45.265, which omits the in-firmware supplicant)
 * completes WPA2-PSK authentication, PTK/GTK installation, and periodic GTK rekeying
 * transparently inside the native macOS IO80211 driver.
 */
class Wpa2Supplicant {
  public:
    static constexpr size_t kMaxReplyBytes = 14 + 4 + 95 + kRsnIeMax + kRsnxeMax;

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
        // WPA3 only: the key that protects broadcast management frames.
        uint8_t igtk[16]{};
        uint8_t ipn[6]{};
        uint8_t igtk_index = 4;
        bool have_igtk = false;
    };

    using Aes128DecryptFn = bool (*)(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;

    void reset() noexcept;
    // Without `assoc_rsn`, message 1 waits until set_assoc_rsn() tells what the association request held.
    bool arm(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6], ByteView assoc_rsn,
             uint64_t entropy_seed) noexcept;
    // WPA3: `pmk` comes from SAE, `assoc_ies` are the RSNE and RSNXE of our association request, `peer` holds
    // what the access point announced, which message 3 has to repeat.
    bool arm_sae(const uint8_t pmk[32], const StationBss &peer, const uint8_t spa[6], ByteView assoc_ies,
                 uint64_t entropy_seed) noexcept;
    bool armed() const noexcept { return armed_; }
    bool ptk_installed() const noexcept { return ptk_installed_; }
    bool needs_assoc_rsn() const noexcept { return armed_ && !assoc_rsn_len_; }
    bool message1_waits() const noexcept { return needs_assoc_rsn() && have_pending_; }

    void process_eapol(ByteView ethernet_frame, Aes128DecryptFn aes_dec, Result &out) noexcept;
    // Answers a message 1 that waited.
    void set_assoc_rsn(ByteView assoc_rsn, Result &out) noexcept;

    // Crypto primitives exposed for host self-testing.
    static void sha1(const uint8_t *data, size_t len, uint8_t out[20]) noexcept;
    static void hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len,
                          uint8_t out[20]) noexcept;
    static void derive_ptk(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6],
                           const uint8_t anonce[32], const uint8_t snonce[32], uint8_t ptk[48]) noexcept;
    static bool aes_key_unwrap(const uint8_t kek[16], const uint8_t *cipher, size_t cipher_len,
                               uint8_t *plain, size_t &plain_len, Aes128DecryptFn aes_dec) noexcept;

    static void aes_cmac(const uint8_t key[16], const uint8_t *data, size_t bytes, uint8_t out[16]) noexcept;

  private:
    // One pairwise key and the access point's nonce it was made from.
    struct Ptk {
        uint8_t anonce[32];
        uint8_t kck[16];
        uint8_t kek[16];
        uint8_t tk[16];
    };

    void compute_mic(const uint8_t kck[16], const uint8_t *data, size_t bytes,
                     uint8_t out[16]) const noexcept;
    size_t build_reply(const uint8_t kck[16], uint8_t *out, uint8_t eapol_ver, uint16_t key_info,
                       const uint8_t *replay, const uint8_t *nonce, ByteView key_data) const noexcept;
    bool read_group_keys(const uint8_t kek[16], ByteView key_data, Aes128DecryptFn aes_dec, bool message3,
                         Result &out) noexcept;
    void answer_message1(Result &out) const noexcept;

    bool sae_ = false;
    uint8_t peer_ies_[kRsnIeMax + kRsnxeMax]{};
    size_t peer_rsn_len_ = 0, peer_rsnxe_len_ = 0;
    bool armed_ = false;
    bool ptk_installed_ = false; // current_ is valid.
    bool have_pending_ = false;
    bool have_replay_ = false;
    uint8_t pmk_[32]{};
    uint8_t aa_[6]{};
    uint8_t spa_[6]{};
    uint8_t snonce_[32]{};
    // Anybody can send message 1, so what it leads to waits until a message 3 proves it (802.11 12.7.6.3, TPTK).
    Ptk current_{};
    Ptk pending_{};
    uint8_t message1_replay_[8]{}; // Of the message 1 that pending_ was made from.
    uint8_t message1_version_ = 0;
    uint8_t last_replay_[8]{};
    uint8_t assoc_rsn_[kRsnIeMax + kRsnxeMax]{};
    size_t assoc_rsn_len_ = 0;
    uint32_t nonce_counter_ = 0;
};

// What macOS hands over for a join: a finished key, or the text of a password.
struct JoinSecret {
    uint8_t bytes[64];
    unsigned count;
    bool text;

    void set(const uint8_t *data, unsigned size, bool is_text) noexcept;
    // WPA2 needs the key (IEEE 802.11-2020, J.4.1: PBKDF2 with HMAC-SHA-1, 4096 rounds). False, and nothing
    // changes, for a text that cannot be a WPA2 password.
    bool make_wpa2_key(ByteView ssid) noexcept;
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
    uint8_t igtk[16];
    uint8_t ipn[6];
    uint8_t igtk_index;
    bool have_igtk;
    unsigned attempts;
    uint64_t sent_us; // Message 4 is with the radio and its keys are not in use yet.
};

static_assert(sizeof(PendingEapolReply::tk) == sizeof(Wpa2Supplicant::Result::tk));
static_assert(sizeof(PendingEapolReply::gtk) == sizeof(Wpa2Supplicant::Result::gtk));
static_assert(sizeof(PendingEapolReply::rsc) <= sizeof(Wpa2Supplicant::Result::rsc));
static_assert(sizeof(PendingEapolReply::frame) == sizeof(Wpa2Supplicant::Result::reply));

// False if the reply is dropped. While the pairwise key still waits, only another message 4 may take its place: any
// other reply would replace the only copy of that key. The access point sends its message again.
inline bool stage_pending_eapol(PendingEapolReply &p, const Wpa2Supplicant::Result &res) noexcept {
    if (res.reply_len > sizeof(p.frame)) return false;
    if (p.active && p.sent_us && res.action != Wpa2Supplicant::Action::InstallPtkGtkAndSendM4) return false;
    p.sent_us = 0;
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
    for (size_t i = 0; i < sizeof(p.igtk); ++i)
        p.igtk[i] = res.igtk[i];
    for (size_t i = 0; i < sizeof(p.ipn); ++i)
        p.ipn[i] = res.ipn[i];
    p.igtk_index = res.igtk_index;
    p.have_igtk = res.have_igtk;
    p.attempts = 0;
    return true;
}

// The keys the radio is using. Group keys are by key index: 0 to 3 for data, 4 and 5 for management frames.
struct InstalledKey {
    bool valid;
    uint8_t tk[16];
    struct Group {
        bool valid;
        uint8_t key[16];
    } group[6];
};

// The radio encrypts a frame when it leaves, not when it is handed over, and the access point can only read message 4
// unencrypted. So the keys wait. The wait also covers the first repeat of message 3, usually after 100 ms, in case
// message 4 was lost: it is then answered unencrypted as well.
inline constexpr uint64_t kKeyDelayUs = 150000;

// One step of the pending reply. `done`: nothing is left to do and `p` can be erased.
struct EapolStep {
    bool done, sent, keys, installed;
};

// A key already in use is not installed again: that would restart its packet numbers or its replay counter.
template <typename Link>
bool install_group_key(InstalledKey &keys, Link &link, unsigned index, const uint8_t *key,
                       const uint8_t *counter) noexcept {
    constexpr unsigned slots = sizeof(keys.group) / sizeof(keys.group[0]);
    if (index < slots && keys.group[index].valid && same_bytes(keys.group[index].key, key, 16)) return true;
    if (!link.set_ccmp_key(false, index, key, counter)) return false;
    if (index < slots) {
        for (unsigned i = 0; i < 16u; ++i)
            keys.group[index].key[i] = key[i];
        keys.group[index].valid = true;
    }
    return true;
}

// A repeated message 3 or group message is answered, but its keys are not installed again.
template <typename Link>
EapolStep service_pending_eapol(PendingEapolReply &p, InstalledKey &key, Link &link,
                                uint64_t now_us) noexcept {
    using Action = Wpa2Supplicant::Action;
    EapolStep step{};
    if (p.sent_us) {
        if (now_us - p.sent_us < kKeyDelayUs) return step;
        step.sent = true;
    } else {
        const auto tx = link.send_data({p.frame, p.frame_len});
        if (tx == Link::Tx::Blocked && ++p.attempts < 100u) return step;
        step.sent = tx == Link::Tx::Sent;
        const bool known = key.valid && same_bytes(key.tk, p.tk, sizeof(key.tk));
        if (step.sent && p.action == Action::InstallPtkGtkAndSendM4 && !known) {
            p.sent_us = now_us ? now_us : 1;
            return step;
        }
    }
    step.done = true;
    const bool pairwise = p.sent_us != 0;
    if (!step.sent || !(pairwise || p.action == Action::InstallGtkAndSendG2)) return step;
    step.keys = true;
    bool ok = !pairwise || link.set_ccmp_key(true, 0, p.tk, nullptr);
    if (ok && pairwise) {
        for (size_t i = 0; i < sizeof(key.tk); ++i)
            key.tk[i] = p.tk[i];
        key.valid = true;
    }
    ok = ok && (!p.have_gtk || install_group_key(key, link, p.gtk_index, p.gtk, p.rsc)) &&
         (!p.have_igtk || install_group_key(key, link, p.igtk_index, p.igtk, p.ipn));
    step.installed = ok && (!pairwise || link.authorize());
    return step;
}

struct AssocRsnStep {
    bool done, read, changed;
};

// Ported from Pectin (github.com/Cosmo/pectin, dbb7979b) by Cosmo; MIT license.
// The access point accepts message 2 only if it repeats the RSN element of the association request bit for bit. In
// the first request after it starts, the firmware announces other replay counters than it was asked for. So read back
// what it sent. If it does not say, what was asked for has to do.
template <typename Link>
AssocRsnStep confirm_assoc_rsn(Wpa2Supplicant &wpa2, Link &link, Wpa2Supplicant::Result &res) noexcept {
    if (!wpa2.needs_assoc_rsn() || link.station() != Link::Station::Associated) return {};
    uint8_t rsn[kRsnIeMax], rsnxe[kRsnxeMax];
    unsigned rsnxe_bytes = 0;
    const unsigned bytes = link.association_rsn(rsn, rsnxe, rsnxe_bytes);
    const ByteView asked = link.last_assoc_rsn();
    wpa2.set_assoc_rsn(bytes ? ByteView{rsn, bytes} : asked, res);
    return {true, bytes != 0, bytes && (bytes != asked.count || !same_bytes(rsn, asked.bytes, bytes))};
}

bool aes128_decrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;
void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept;

} // namespace malum::wifi_native::native
