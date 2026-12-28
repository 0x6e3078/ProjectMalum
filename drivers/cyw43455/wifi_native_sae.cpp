/* WPA3-Personal: SAE for group 19. Written from IEEE 802.11-2020 clause 12.4, FIPS 180-4, FIPS 198-1, RFC 5869 and
 * RFC 9380. The point addition is algorithm 4 of Renes, Costello and Batina, "Complete addition formulas for prime
 * order elliptic curves" (2015): one sequence for every case, so nothing depends on the password's bits. */
#include "wifi_native_sae.hpp"
#include "vma2_kpi.hpp"

namespace malum::wifi_native::native {
namespace {

constexpr uint16_t kGroup = 19;
constexpr uint16_t kStatusTokenRequired = 76, kStatusHashToElement = 126, kStatusChallengeFail = 15;
constexpr uint8_t kExtensionElement = 255, kTokenContainer = 93;
constexpr unsigned kTokenMax = 256;

constexpr uint32_t kSha256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
constexpr uint32_t kSha256Start[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

constexpr uint32_t rotr(uint32_t v, unsigned n) noexcept {
    return (v >> n) | (v << (32 - n));
}

struct Sha256 {
    uint32_t h[8];
    uint8_t block[64];
    uint32_t total = 0;

    Sha256() noexcept { mem_copy(h, kSha256Start, sizeof(h)); }
    void add(const uint8_t *data, size_t bytes) noexcept {
        while (bytes--) {
            block[total++ & 63u] = *data++;
            if (!(total & 63u)) compress();
        }
    }
    void finish(uint8_t *out) noexcept {
        const uint64_t bits = uint64_t{total} * 8;
        uint8_t pad = 0x80;
        do {
            add(&pad, 1);
            pad = 0;
        } while ((total & 63u) != 56);
        for (unsigned i = 0; i < 8; ++i) {
            pad = static_cast<uint8_t>(bits >> (56 - 8 * i));
            add(&pad, 1);
        }
        for (unsigned i = 0; i < 32; ++i)
            out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
    }

  private:
    [[gnu::noinline]] void compress() noexcept {
        uint32_t w[64], s[8];
        mem_copy(s, h, sizeof(s));
        for (unsigned i = 0; i < 64; ++i) {
            if (i < 16)
                w[i] = static_cast<uint32_t>(net_u16(block + 4 * i)) << 16 | net_u16(block + 4 * i + 2);
            else
                w[i] = w[i - 16] + w[i - 7] + (rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
                       (rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10));
            const uint32_t t1 = s[7] + (rotr(s[4], 6) ^ rotr(s[4], 11) ^ rotr(s[4], 25)) +
                                ((s[4] & s[5]) ^ (~s[4] & s[6])) + kSha256[i] + w[i];
            const uint32_t t2 = (rotr(s[0], 2) ^ rotr(s[0], 13) ^ rotr(s[0], 22)) +
                                ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            for (unsigned k = 7; k; --k)
                s[k] = s[k - 1];
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (unsigned i = 0; i < 8; ++i)
            h[i] += s[i];
        erase_secret(w, sizeof(w));
    }
};

// HMAC over several pieces.
struct Hmac {
    Sha256 inner, outer;
    Hmac(const uint8_t *key, size_t bytes) noexcept {
        uint8_t k[64];
        mem_zero(k, sizeof(k));
        if (bytes > sizeof(k)) {
            Sha256 hash;
            hash.add(key, bytes);
            hash.finish(k);
        } else {
            mem_copy(k, key, bytes);
        }
        for (auto &b : k)
            b ^= 0x36;
        inner.add(k, sizeof(k));
        for (auto &b : k)
            b ^= 0x36 ^ 0x5c;
        outer.add(k, sizeof(k));
        erase_secret(k, sizeof(k));
    }
    ~Hmac() { erase_secret(this, sizeof(*this)); }
    Hmac &add(const void *data, size_t bytes) noexcept {
        inner.add(static_cast<const uint8_t *>(data), bytes);
        return *this;
    }
    void finish(uint8_t *out) noexcept {
        uint8_t digest[32];
        inner.finish(digest);
        outer.add(digest, sizeof(digest));
        outer.finish(out);
        erase_secret(digest, sizeof(digest));
    }
};

size_t text_bytes(const char *text) noexcept {
    size_t n = 0;
    while (text[n])
        ++n;
    return n;
}

using Wide = unsigned __int128;
using Fe = FieldElement;

constexpr Fe kP{{0xffffffffffffffff, 0x00000000ffffffff, 0, 0xffffffff00000001}};
constexpr Fe kOrder{{0xf3b9cac2fc632551, 0xbce6faada7179e84, 0xffffffffffffffff, 0xffffffff00000000}};
constexpr Fe kInverseExponent{{0xfffffffffffffffd, 0x00000000ffffffff, 0, 0xffffffff00000001}}; // p - 2
constexpr Fe kRootExponent{{0, 0x0000000040000000, 0x4000000000000000, 0x3fffffffc0000000}};    // (p + 1) / 4
constexpr Fe kToMontgomery{{0x0000000000000003, 0xfffffffbffffffff, 0xfffffffffffffffe, 0x00000004fffffffd}};
constexpr Fe kPlainOne{{1, 0, 0, 0}};
constexpr Fe kPlainB{{0x3bce3c3e27d2604b, 0x651d06b0cc53b0f6, 0xb3ebbd55769886bc, 0x5ac635d8aa3a93e7}};

constexpr uint64_t mask_of(bool v) noexcept {
    return ~(uint64_t{v} - 1);
}

// out = take ? a : out
void choose(Fe &out, const Fe &a, uint64_t mask) noexcept {
    for (unsigned i = 0; i < 4; ++i)
        out.v[i] ^= (out.v[i] ^ a.v[i]) & mask;
}

// out = a - b, returning the borrow.
[[gnu::noinline]] bool subtract(Fe &out, const Fe &a, const Fe &b) noexcept {
    uint64_t borrow = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const Wide t = Wide{a.v[i]} - b.v[i] - borrow;
        out.v[i] = static_cast<uint64_t>(t);
        borrow = static_cast<uint64_t>(t >> 64) & 1u;
    }
    return borrow != 0;
}

// a + b mod m, both below m.
[[gnu::noinline]] void add_mod(Fe &out, const Fe &a, const Fe &b, const Fe &m) noexcept {
    Fe sum, less;
    uint64_t carry = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const Wide t = Wide{a.v[i]} + b.v[i] + carry;
        sum.v[i] = static_cast<uint64_t>(t);
        carry = static_cast<uint64_t>(t >> 64);
    }
    const bool borrow = subtract(less, sum, m);
    choose(sum, less, mask_of(carry || !borrow));
    out = sum;
}

void sub_mod(Fe &out, const Fe &a, const Fe &b) noexcept {
    Fe diff, wrapped = {};
    const uint64_t mask = mask_of(subtract(diff, a, b));
    choose(wrapped, kP, mask);
    // diff + (p or 0), dropping the carry that undoes the borrow.
    uint64_t carry = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const Wide t = Wide{diff.v[i]} + wrapped.v[i] + carry;
        out.v[i] = static_cast<uint64_t>(t);
        carry = static_cast<uint64_t>(t >> 64);
    }
}

// a * b / 2^256 mod p. -1/p mod 2^64 is 1, which saves the usual extra multiplication.
[[gnu::noinline]] void mul(Fe &out, const Fe &a, const Fe &b) noexcept {
    uint64_t t[6]{};
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned pass = 0; pass < 2; ++pass) {
            const uint64_t factor = pass ? t[0] : a.v[i];
            const uint64_t *by = pass ? kP.v : b.v;
            uint64_t carry = 0;
            for (unsigned j = 0; j < 4; ++j) {
                const Wide x = Wide{factor} * by[j] + t[j] + carry;
                t[j] = static_cast<uint64_t>(x);
                carry = static_cast<uint64_t>(x >> 64);
            }
            const Wide x = Wide{t[4]} + carry;
            t[4] = static_cast<uint64_t>(x);
            t[5] += static_cast<uint64_t>(x >> 64);
        }
        for (unsigned j = 0; j < 5; ++j)
            t[j] = t[j + 1];
        t[5] = 0;
    }
    Fe result{{t[0], t[1], t[2], t[3]}}, less;
    const bool borrow = subtract(less, result, kP);
    choose(result, less, mask_of(t[4] || !borrow));
    out = result;
}

[[gnu::noinline]] void power(Fe &out, const Fe &base, const Fe &exponent) noexcept {
    Fe result;
    mul(result, kPlainOne, kToMontgomery);
    for (unsigned bit = 256; bit--;) {
        mul(result, result, result);
        if (exponent.v[bit / 64] >> (bit % 64) & 1u) mul(result, result, base); // The exponents are public.
    }
    out = result;
}

bool equal(const Fe &a, const Fe &b) noexcept {
    uint64_t diff = 0;
    for (unsigned i = 0; i < 4; ++i)
        diff |= a.v[i] ^ b.v[i];
    return diff == 0;
}

void read_plain(Fe &out, const uint8_t *big_endian) noexcept {
    for (unsigned i = 0; i < 4; ++i) {
        uint64_t word = 0;
        for (unsigned b = 0; b < 8; ++b)
            word = word << 8 | big_endian[8 * (3 - i) + b];
        out.v[i] = word;
    }
}

void write_plain(const Fe &in, uint8_t *big_endian) noexcept {
    for (unsigned i = 0; i < 32; ++i)
        big_endian[31 - i] = static_cast<uint8_t>(in.v[i / 8] >> (8 * (i % 8)));
}

void write_field(const Fe &in, uint8_t *big_endian) noexcept {
    Fe plain;
    mul(plain, in, kPlainOne);
    write_plain(plain, big_endian);
}

bool is_odd(const Fe &in) noexcept {
    Fe plain;
    mul(plain, in, kPlainOne);
    return plain.v[0] & 1u;
}

// x^3 - 3x + b
void curve(Fe &out, const Fe &x) noexcept {
    Fe t, b;
    mul(t, x, x);
    mul(t, t, x);
    for (unsigned i = 0; i < 3; ++i)
        sub_mod(t, t, x);
    mul(b, kPlainB, kToMontgomery);
    add_mod(out, t, b, kP);
}

// A square root of `in` if it has one. The other root when `odd` asks for it.
bool square_root(Fe &out, const Fe &in, bool odd) noexcept {
    Fe root, check, other;
    power(root, in, kRootExponent);
    mul(check, root, root);
    sub_mod(other, Fe{}, root);
    choose(root, other, mask_of(is_odd(root) != odd));
    out = root;
    return equal(check, in);
}

// Registers of the addition: 0-2 first point, 3-5 second, 6-8 result, 9-13 t0-t4, 14 the curve's b.
struct Op {
    uint8_t kind, to, a, b;
};
enum : uint8_t { M, A, S, X1 = 0, Y1, Z1, X2, Y2, Z2, X3, Y3, Z3, T0, T1, T2, T3, T4, B };
constexpr Op kAddition[] = {
    {M, T0, X1, X2}, {M, T1, Y1, Y2}, {M, T2, Z1, Z2}, {A, T3, X1, Y1}, {A, T4, X2, Y2}, {M, T3, T3, T4},
    {A, T4, T0, T1}, {S, T3, T3, T4}, {A, T4, Y1, Z1}, {A, X3, Y2, Z2}, {M, T4, T4, X3}, {A, X3, T1, T2},
    {S, T4, T4, X3}, {A, X3, X1, Z1}, {A, Y3, X2, Z2}, {M, X3, X3, Y3}, {A, Y3, T0, T2}, {S, Y3, X3, Y3},
    {M, Z3, B, T2},  {S, X3, Y3, Z3}, {A, Z3, X3, X3}, {A, X3, X3, Z3}, {S, Z3, T1, X3}, {A, X3, T1, X3},
    {M, Y3, B, Y3},  {A, T1, T2, T2}, {A, T2, T1, T2}, {S, Y3, Y3, T2}, {S, Y3, Y3, T0}, {A, T1, Y3, Y3},
    {A, Y3, T1, Y3}, {A, T1, T0, T0}, {A, T0, T1, T0}, {S, T0, T0, T2}, {M, T1, T4, Y3}, {M, T2, T0, Y3},
    {M, Y3, X3, Z3}, {A, Y3, Y3, T2}, {M, X3, T3, X3}, {S, X3, X3, T1}, {M, Z3, T4, Z3}, {M, T1, T3, T0},
    {A, Z3, Z3, T1},
};

[[gnu::noinline]] void add_points(CurvePoint &out, const CurvePoint &a, const CurvePoint &b) noexcept {
    Fe r[15];
    mem_copy(r, &a, sizeof(a));
    mem_copy(r + 3, &b, sizeof(b));
    mul(r[B], kPlainB, kToMontgomery);
    for (const auto &op : kAddition) {
        if (op.kind == M)
            mul(r[op.to], r[op.a], r[op.b]);
        else if (op.kind == A)
            add_mod(r[op.to], r[op.a], r[op.b], kP);
        else
            sub_mod(r[op.to], r[op.a], r[op.b]);
    }
    mem_copy(&out, r + 6, sizeof(out));
    erase_secret(r, sizeof(r));
}

[[gnu::noinline]] void multiply_point(CurvePoint &out, const CurvePoint &point,
                                      const uint8_t *scalar) noexcept {
    CurvePoint sum{}, with;
    mul(sum.y, kPlainOne, kToMontgomery); // Infinity is (0 : 1 : 0).
    for (unsigned bit = 0; bit < 256; ++bit) {
        add_points(sum, sum, sum);
        add_points(with, sum, point);
        const uint64_t mask = mask_of(scalar[bit / 8] >> (7 - bit % 8) & 1u);
        choose(sum.x, with.x, mask);
        choose(sum.y, with.y, mask);
        choose(sum.z, with.z, mask);
    }
    out = sum;
    erase_secret(&sum, sizeof(sum));
    erase_secret(&with, sizeof(with));
}

void set_affine(CurvePoint &out, const Fe &x, const Fe &y) noexcept {
    out.x = x;
    out.y = y;
    mul(out.z, kPlainOne, kToMontgomery);
}

bool read_point(CurvePoint &out, const uint8_t *bytes) noexcept {
    Fe x, y, right, left, less;
    read_plain(x, bytes);
    read_plain(y, bytes + 32);
    if (!subtract(less, x, kP) || !subtract(less, y, kP)) return false;
    mul(x, x, kToMontgomery);
    mul(y, y, kToMontgomery);
    curve(right, x);
    mul(left, y, y);
    set_affine(out, x, y);
    return equal(left, right);
}

// 1 < scalar < order
bool valid_scalar(const Fe &scalar) noexcept {
    Fe less;
    return subtract(less, scalar, kOrder) && ((scalar.v[0] >> 1) | scalar.v[1] | scalar.v[2] | scalar.v[3]);
}

// The larger address first, as every SAE hash wants them.
void order_addresses(const uint8_t *a, const uint8_t *b, uint8_t (&out)[12]) noexcept {
    unsigned i = 0;
    while (i < 5 && a[i] == b[i])
        ++i;
    const bool first = a[i] > b[i];
    mem_copy(out, first ? a : b, 6);
    mem_copy(out + 6, first ? b : a, 6);
}

// RFC 9380 6.6.2 with Z = -10, for `wide`, 48 big endian bytes.
void map_to_curve(CurvePoint &out, const uint8_t *wide) noexcept {
    uint8_t high[32];
    mem_zero(high, sizeof(high));
    mem_copy(high + 16, wide, 16);
    Fe u, low, less, one, ten, zu2, t, num, den, x1, x2, g1, g2, y1, y2;
    read_plain(u, high);
    read_plain(low, wide + 16);
    const bool below = subtract(less, low, kP);
    choose(low, less, mask_of(!below));
    mul(low, low, kToMontgomery);
    mul(u, u, kToMontgomery);
    mul(u, u, kToMontgomery); // times 2^256
    add_mod(u, u, low, kP);

    mul(one, kPlainOne, kToMontgomery);
    ten = {};
    for (unsigned i = 0; i < 10; ++i)
        add_mod(ten, ten, one, kP);
    mul(zu2, u, u);
    mul(zu2, zu2, ten);
    sub_mod(zu2, Fe{}, zu2); // Z u^2
    mul(t, zu2, zu2);
    add_mod(t, t, zu2, kP); // Z^2 u^4 + Z u^2
    // x1 = b (t + 1) / (3 t), or b / (Z a) = b / 30 when t is zero.
    const uint64_t zero = mask_of(equal(t, Fe{}));
    add_mod(num, t, one, kP);
    choose(t, ten, zero);
    add_mod(den, t, t, kP);
    add_mod(den, den, t, kP);
    power(den, den, kInverseExponent);
    mul(num, num, den);
    mul(x1, kPlainB, kToMontgomery);
    mul(x1, x1, num);
    mul(x2, zu2, x1);
    curve(g1, x1);
    curve(g2, x2);
    const bool odd = is_odd(u);
    const uint64_t first = mask_of(square_root(y1, g1, odd));
    (void)square_root(y2, g2, odd);
    choose(x2, x1, first);
    choose(y2, y1, first);
    set_affine(out, x2, y2);
    erase_secret(high, sizeof(high));
}

} // namespace

void hmac_sha256(const uint8_t *key, size_t key_bytes, const uint8_t *data, size_t bytes,
                 uint8_t out[32]) noexcept {
    Hmac(key, key_bytes).add(data, bytes).finish(out);
}

void kdf_sha256(const uint8_t key[32], const char *label, const uint8_t *context, size_t context_bytes,
                uint8_t *out, unsigned bits) noexcept {
    uint8_t block[32], counter[2], length[2];
    store_le16(length, static_cast<uint16_t>(bits));
    for (unsigned done = 0; done < bits / 8; done += sizeof(block)) {
        store_le16(counter, static_cast<uint16_t>(done / sizeof(block) + 1));
        Hmac(key, 32)
            .add(counter, 2)
            .add(label, text_bytes(label))
            .add(context, context_bytes)
            .add(length, 2)
            .finish(block);
        const unsigned left = bits / 8 - done;
        mem_copy(out + done, block, left < sizeof(block) ? left : sizeof(block));
    }
    erase_secret(block, sizeof(block));
}

bool write_point(const CurvePoint &point, uint8_t out[64]) noexcept {
    Fe inverse, t;
    power(inverse, point.z, kInverseExponent);
    mul(t, point.x, inverse);
    write_field(t, out);
    mul(t, point.y, inverse);
    write_field(t, out + 32);
    return !equal(point.z, Fe{});
}

// 12.4.4.2.2. Always 40 rounds: how many are needed would say something about the password.
bool sae_password_loop(ByteView password, const uint8_t *own, const uint8_t *peer, CurvePoint &out) noexcept {
    uint8_t addresses[12], prime[32], seed[32], value[32];
    order_addresses(own, peer, addresses);
    write_plain(kP, prime);
    Fe x{}, y{};
    uint64_t found = 0;
    for (uint8_t counter = 1; counter <= 40; ++counter) {
        Hmac(addresses, sizeof(addresses)).add(password.bytes, password.count).add(&counter, 1).finish(seed);
        kdf_sha256(seed, "SAE Hunting and Pecking", prime, sizeof(prime), value, 256);
        Fe tried, right, root, less;
        read_plain(tried, value);
        const bool below = subtract(less, tried, kP);
        mul(tried, tried, kToMontgomery);
        curve(right, tried);
        const bool square = square_root(root, right, seed[31] & 1u);
        const uint64_t usable = mask_of(below) & mask_of(square);
        choose(x, tried, usable & ~found);
        choose(y, root, usable & ~found);
        found |= usable;
    }
    set_affine(out, x, y);
    erase_secret(seed, sizeof(seed));
    erase_secret(value, sizeof(value));
    return found != 0;
}

// 12.4.4.2.3 and 12.4.4.3.3.
bool sae_password_hash(ByteView password, ByteView ssid, const uint8_t *own, const uint8_t *peer,
                       CurvePoint &out) noexcept {
    uint8_t seed[32], wide[64], label[] = "SAE Hash to Element u1 P1";
    constexpr unsigned label_bytes = sizeof(label) - 1;
    Hmac(ssid.bytes, ssid.count).add(password.bytes, password.count).finish(seed);
    CurvePoint parts[2];
    for (auto &part : parts) {
        uint8_t counter = 1;
        Hmac(seed, sizeof(seed)).add(label, label_bytes).add(&counter, 1).finish(wide);
        counter = 2;
        Hmac(seed, sizeof(seed)).add(wide, 32).add(label, label_bytes).add(&counter, 1).finish(wide + 32);
        map_to_curve(part, wide);
        ++label[label_bytes - 4]; // u2 P2
        ++label[label_bytes - 1];
    }
    add_points(parts[0], parts[0], parts[1]);

    uint8_t addresses[12];
    constexpr uint8_t zeros[32]{};
    order_addresses(own, peer, addresses);
    hmac_sha256(zeros, sizeof(zeros), addresses, sizeof(addresses), seed);
    // val mod (order - 1) + 1
    Fe value, limit, less;
    read_plain(value, seed);
    subtract(limit, kOrder, kPlainOne);
    const bool below = subtract(less, value, limit);
    choose(value, less, mask_of(!below));
    add_mod(value, value, kPlainOne, kOrder);
    write_plain(value, seed);
    multiply_point(out, parts[0], seed);
    erase_secret(wide, sizeof(wide));
    erase_secret(parts, sizeof(parts));
    return !equal(out.z, Fe{});
}

void SaeExchange::write_commit(ByteView token) noexcept {
    uint8_t *p = frame_;
    store_le16(p, 3);
    store_le16(p + 2, 1);
    store_le16(p + 4, hash_to_element_ ? kStatusHashToElement : 0);
    store_le16(p + 6, kGroup);
    p += 8;
    if (!hash_to_element_) {
        mem_copy(p, token.bytes, token.count);
        p += token.count;
    }
    mem_copy(p, own_, sizeof(own_));
    p += sizeof(own_);
    if (hash_to_element_ && token.count) {
        p[0] = kExtensionElement;
        p[1] = static_cast<uint8_t>(token.count + 1);
        p[2] = kTokenContainer;
        mem_copy(p + 3, token.bytes, token.count);
        p += 3 + token.count;
    }
    frame_bytes_ = static_cast<uint16_t>(p - frame_);
}

bool SaeExchange::start(ByteView password, ByteView ssid, const uint8_t *own, const uint8_t *peer,
                        bool hash_to_element, Random random) noexcept {
    reset();
    hash_to_element_ = hash_to_element;
    if (!password.count || !(hash_to_element ? sae_password_hash(password, ssid, own, peer, password_point_)
                                             : sae_password_loop(password, own, peer, password_point_)))
        return false;
    uint8_t mask_bytes[32];
    Fe rand, mask, scalar;
    do {
        random(rand_, sizeof(rand_));
        random(mask_bytes, sizeof(mask_bytes));
        read_plain(rand, rand_);
        read_plain(mask, mask_bytes);
        if (!valid_scalar(rand) || !valid_scalar(mask)) continue;
        add_mod(scalar, rand, mask, kOrder);
        if (valid_scalar(scalar)) break;
    } while (true);
    write_plain(scalar, own_);
    CurvePoint element;
    multiply_point(element, password_point_, mask_bytes);
    sub_mod(element.y, Fe{}, element.y);
    const bool ok = write_point(element, own_ + 32);
    erase_secret(mask_bytes, sizeof(mask_bytes));
    erase_secret(&mask, sizeof(mask));
    erase_secret(&rand, sizeof(rand));
    write_commit({});
    state_ = State::Committed;
    return ok;
}

bool SaeExchange::derive_keys() noexcept {
    CurvePoint theirs, shared;
    Fe scalar, own;
    read_plain(scalar, peer_);
    if (!valid_scalar(scalar) || !read_point(theirs, peer_ + 32)) return false;
    // K = rand * (peer scalar * PWE + peer element)
    multiply_point(shared, password_point_, peer_);
    add_points(shared, shared, theirs);
    multiply_point(shared, shared, rand_);
    uint8_t secret[64], sum[32], keys[64];
    if (!write_point(shared, secret)) return false;
    constexpr uint8_t zeros[32]{};
    uint8_t seed[32];
    hmac_sha256(zeros, sizeof(zeros), secret, 32, seed);
    read_plain(own, own_);
    add_mod(scalar, scalar, own, kOrder);
    write_plain(scalar, sum);
    kdf_sha256(seed, "SAE KCK and PMK", sum, sizeof(sum), keys, 512);
    mem_copy(kck_, keys, 32);
    mem_copy(pmk_, keys + 32, 32);
    mem_copy(pmkid_, sum, 16);
    erase_secret(&shared, sizeof(shared));
    erase_secret(secret, sizeof(secret));
    erase_secret(seed, sizeof(seed));
    erase_secret(keys, sizeof(keys));
    return true;
}

void SaeExchange::confirm_value(const uint8_t counter[2], const uint8_t *first, const uint8_t *second,
                                uint8_t out[32]) const noexcept {
    Hmac(kck_, sizeof(kck_)).add(counter, 2).add(first, 96).add(second, 96).finish(out);
}

void SaeExchange::write_confirm() noexcept {
    store_le16(frame_, 3);
    store_le16(frame_ + 2, 2);
    store_le16(frame_ + 4, 0);
    store_le16(frame_ + 6, ++confirms_);
    confirm_value(frame_ + 6, own_, peer_, frame_ + 8);
    frame_bytes_ = 40;
}

ByteView SaeExchange::repeat() noexcept {
    if (state_ == State::Confirmed) write_confirm();
    return frame();
}

SaeExchange::Step SaeExchange::input(ByteView body) noexcept {
    if (body.count < 6 || load_le16(body.bytes) != 3) return Step::None;
    const unsigned transaction = load_le16(body.bytes + 2);
    const uint16_t status = load_le16(body.bytes + 4);
    if (transaction == 1 && state_ == State::Committed) {
        status_ = status;
        if (status == kStatusTokenRequired) {
            // The access point is busy and wants proof that this address is real: the same commit with its token.
            const unsigned head = hash_to_element_ ? 11 : 8;
            if (body.count <= head || body.count > head + kTokenMax || ++tokens_ > 3) return Step::Failed;
            if (hash_to_element_ && (body.bytes[8] != kExtensionElement ||
                                     body.bytes[10] != kTokenContainer || body.bytes[9] + 10u != body.count))
                return Step::Failed;
            write_commit({body.bytes + head, body.count - head});
            return Step::Send;
        }
        if (status != (hash_to_element_ ? kStatusHashToElement : 0)) return Step::Failed;
        if (body.count < 8 + sizeof(peer_) || load_le16(body.bytes + 6) != kGroup) return Step::Failed;
        if (same_bytes(body.bytes + 8, own_, sizeof(own_))) return Step::None; // Our own frame, reflected.
        mem_copy(peer_, body.bytes + 8, sizeof(peer_));
        if (!derive_keys()) return Step::Failed;
        write_confirm();
        state_ = State::Confirmed;
        return Step::Send;
    }
    if (transaction == 2 && state_ == State::Confirmed) {
        status_ = status;
        if (status) return Step::Failed;
        if (body.count < 40) return Step::None;
        uint8_t expected[32];
        confirm_value(body.bytes + 6, peer_, own_, expected);
        uint8_t diff = 0;
        for (unsigned i = 0; i < sizeof(expected); ++i)
            diff |= static_cast<uint8_t>(expected[i] ^ body.bytes[8 + i]);
        if (diff) {
            status_ = kStatusChallengeFail;
            return Step::Failed;
        }
        state_ = State::Accepted;
        return Step::Accepted;
    }
    return Step::None;
}

} // namespace malum::wifi_native::native
