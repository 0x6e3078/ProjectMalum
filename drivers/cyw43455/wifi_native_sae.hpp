#pragma once
/* WPA3-Personal: the SAE exchange (IEEE 802.11-2020, 12.4) for group 19, NIST P-256.
 *
 * The radio firmware sends and receives the authentication frames but leaves their content to the host. Nothing
 * here touches the radio, so the host tests run it against an independent access point written in Python.
 */

#include "cyw43455_station.hpp"

namespace malum::wifi_native::native {

void hmac_sha256(const uint8_t *key, size_t key_bytes, const uint8_t *data, size_t bytes,
                 uint8_t out[32]) noexcept;
// KDF-SHA256 (12.7.1.7.2). The label is a C string, `bits` a multiple of 8.
void kdf_sha256(const uint8_t key[32], const char *label, const uint8_t *context, size_t context_bytes,
                uint8_t *out, unsigned bits) noexcept;

struct FieldElement {
    uint64_t v[4]; // Least significant first, in Montgomery form.
};
struct CurvePoint {
    FieldElement x, y, z; // Homogeneous. z = 0 is the point at infinity.
};

// The two ways to turn a password into a curve point.
bool sae_password_loop(ByteView password, const uint8_t *own, const uint8_t *peer, CurvePoint &out) noexcept;
bool sae_password_hash(ByteView password, ByteView ssid, const uint8_t *own, const uint8_t *peer,
                       CurvePoint &out) noexcept;
// Affine coordinates, big endian. False for the point at infinity.
bool write_point(const CurvePoint &point, uint8_t out[64]) noexcept;

class SaeExchange {
  public:
    enum class Step : uint8_t { None, Send, Accepted, Failed };
    using Random = void (*)(void *, uint32_t);

    // Prepares the commit frame. False only for unusable input.
    bool start(ByteView password, ByteView ssid, const uint8_t *own, const uint8_t *peer,
               bool hash_to_element, Random random) noexcept;
    // `body` starts at the authentication algorithm number. After Send, frame() is the answer.
    Step input(ByteView body) noexcept;
    // The last frame again, with a new confirm counter where that applies.
    ByteView repeat() noexcept;
    ByteView frame() const noexcept { return {frame_, frame_bytes_}; }
    const uint8_t *pmk() const noexcept { return pmk_; }
    const uint8_t *pmkid() const noexcept { return pmkid_; }
    bool confirming() const noexcept { return state_ == State::Confirmed; }
    // Why it failed: the access point's status code, or 15 when its confirm does not match (wrong password).
    uint16_t status() const noexcept { return status_; }
    void reset() noexcept { erase_secret(this, sizeof(*this)); }

  private:
    enum class State : uint8_t { Idle, Committed, Confirmed, Accepted };
    void write_commit(ByteView token) noexcept;
    void write_confirm() noexcept;
    bool derive_keys() noexcept;
    void confirm_value(const uint8_t counter[2], const uint8_t *first, const uint8_t *second,
                       uint8_t out[32]) const noexcept;

    State state_ = State::Idle;
    bool hash_to_element_ = false;
    uint8_t tokens_ = 0;
    uint16_t status_ = 0;
    uint16_t confirms_ = 0;
    uint16_t frame_bytes_ = 0;
    CurvePoint password_point_{};
    uint8_t rand_[32]{};
    uint8_t own_[96]{};  // Scalar and element, as sent.
    uint8_t peer_[96]{}; // Scalar and element, as received.
    uint8_t kck_[32]{};
    uint8_t pmk_[32]{};
    uint8_t pmkid_[16]{};
    uint8_t frame_[kSaeFrameMax]{};
};

} // namespace malum::wifi_native::native
