#pragma once
/* Reads the variables out of a saved CHRP NVRAM bank and decides which of them may return after a restart.
 * No kernel types, so host tests can run it. */

#include <stddef.h>
#include <stdint.h>

namespace nvram_store {

inline constexpr uint32_t kMaxName = 64u;

/* Variables that never come back from the disk, separated by spaces; '*' ends a prefix. The kernel's boot
 * arguments and SIP setting come from the image, and a stored value must neither change them nor look as if it
 * had. The rest are orders to IODTNVRAM or a boot loader (reset, recovery, one-time boot), and nonces. */
inline constexpr char kNeverRestored[] =
    "boot-args csr-* amfi* boot-command auto-boot* recovery-* internet-recovery* one-time-* "
    "allow-root-hash-mismatch security-* sep-* boot-nonce* nonce-* com.apple.System.boot-nonce* "
    "com.apple.System.sep.* IONVRAM-* ResetNVRam ObliterateNVRam clear-test-vars krn.* debug-*";

inline bool restorable(const char *name) noexcept {
    uint32_t length = 0u;
    for (; name[length]; ++length)
        if (name[length] <= ' ' || name[length] > '~' || name[length] == ':') return false;
    if (!length || length > kMaxName) return false;
    for (const char *p = kNeverRestored; *p;) {
        const char *n = name;
        while (*n && *n == *p) {
            ++n;
            ++p;
        }
        if (*p == '*' || (!*n && (*p == ' ' || !*p))) return false;
        while (*p && *p != ' ')
            ++p;
        while (*p == ' ')
            ++p;
    }
    return true;
}

/* Expands a stored value: 0xFF n stands for (n & 0x7F) bytes of 0x00, or of 0xFF when bit 7 of n is set.
 * Returns the length, or ~0u when the value is malformed or longer than `room`. */
inline uint32_t decode_value(const uint8_t *in, uint32_t bytes, uint8_t *out, uint32_t room) noexcept {
    uint32_t n = 0u;
    for (uint32_t i = 0; i < bytes; ++i) {
        uint32_t repeat = 1u;
        uint8_t value = in[i];
        if (value == 0xFFu) {
            if (++i == bytes) return ~0u;
            repeat = in[i] & 0x7Fu;
            value = in[i] & 0x80u ? 0xFFu : 0u;
        }
        if (repeat > room - n) return ~0u;
        while (repeat--)
            out[n++] = value;
    }
    return n;
}

/* Calls each(system, name, value, value_bytes) for every variable, `value` still encoded. Returns false at
 * the first thing that doesn't parse. */
template <class Each> bool for_each_variable(const uint8_t *bank, uint32_t bank_bytes, Each each) noexcept {
    constexpr uint32_t kHeader = 16u;
    for (uint32_t at = 0, size; at < bank_bytes; at += size) {
        if (bank_bytes - at < kHeader) return false;
        const uint8_t *header = bank + at;
        size = (header[2] | static_cast<uint32_t>(header[3]) << 8) * 16u;
        if (size < kHeader || size > bank_bytes - at) return false;
        const uint8_t kind = header[4] == '2' ? header[5] : header[4]; /* "2common" or "common" */
        if (header[0] != 0x70u || (kind != 's' && kind != 'c')) continue;
        const uint8_t *p = header + kHeader, *end = header + size;
        while (p < end && *p) {
            char name[kMaxName + 1u];
            uint32_t length = 0u;
            for (; p < end && *p && *p != '='; ++p, ++length)
                if (length < kMaxName) name[length] = static_cast<char>(*p);
            if (p == end || !*p) return false;
            const uint8_t *value = ++p;
            while (p < end && *p)
                ++p;
            if (p == end) return false;
            if (length <= kMaxName) {
                name[length] = '\0';
                each(kind == 's', static_cast<const char *>(name), value, static_cast<uint32_t>(p - value));
            }
            ++p;
        }
    }
    return true;
}

} // namespace nvram_store
