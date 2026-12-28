#pragma once
/*
 * Copying and clearing memory in the kext.
 *
 * The kext is freestanding, may not use vector registers and is built with -mstrict-align, so a plain
 * byte loop stays a byte loop: about one byte per cycle. Clearing the 8 MB of a full-screen texture that
 * way would take about 3 ms at 2.7 GHz, a fifth of a frame.
 *
 *   ram_copy, ram_zero   ordinary cached memory only: the kernel's own memcpy and bzero. bzero uses
 *                        DC ZVA and memcpy unaligned accesses. Both fault on Device memory. Use them only
 *                        where the allocation in view asks for default caching; otherwise mem_*.
 *   mem_copy, mem_zero   any memory, ml_io_map()ped too: 8 bytes at a time where both sides are aligned,
 *                        never an unaligned access.
 *
 * -DMALUM_PLAIN_LOOPS builds all four as the byte loops they replace. Those stay here as plain::copy and
 * plain::zero; tests/hot_memory_driver.cpp compares every size and alignment with them.
 */
#include <stddef.h>
#include <stdint.h>

#if !__STDC_HOSTED__
extern "C" void *kpi_memcpy(void *dst, const void *src, size_t len);
extern "C" void kpi_bzero(void *dst, size_t len);
#endif

namespace malum {

namespace plain {

inline void zero(void *dst, size_t len) noexcept {
    auto *p = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < len; ++i)
        p[i] = 0;
}

inline void copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < len; ++i)
        d[i] = s[i];
}

} // namespace plain

/* Not inlined: some 200 callers, most of them for a few bytes. */
namespace words {

using Word = uint64_t __attribute__((may_alias));

[[gnu::noinline]] inline void zero(void *dst, size_t len) noexcept {
    auto *p = static_cast<uint8_t *>(dst);
    for (; len && (reinterpret_cast<uintptr_t>(p) & 7u); --len)
        *p++ = 0;
    for (; len >= 16u; len -= 16u, p += 16) {
        auto *w = reinterpret_cast<Word *>(p);
        w[0] = 0;
        w[1] = 0;
    }
    for (; len; --len)
        *p++ = 0;
}

/* Copies upwards, like plain::copy, so moving data down within a buffer works too. */
[[gnu::noinline]] inline void copy(void *dst, const void *src, size_t len) noexcept {
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    if (((reinterpret_cast<uintptr_t>(d) ^ reinterpret_cast<uintptr_t>(s)) & 7u) == 0u) {
        for (; len && (reinterpret_cast<uintptr_t>(d) & 7u); --len)
            *d++ = *s++;
        for (; len >= 16u; len -= 16u, d += 16, s += 16) {
            const auto *from = reinterpret_cast<const Word *>(s);
            const Word first = from[0], second = from[1];
            auto *to = reinterpret_cast<Word *>(d);
            to[0] = first;
            to[1] = second;
        }
    }
    for (; len; --len)
        *d++ = *s++;
}

} // namespace words

#if defined(MALUM_PLAIN_LOOPS)
inline void mem_zero(void *dst, size_t len) noexcept {
    plain::zero(dst, len);
}
inline void mem_copy(void *dst, const void *src, size_t len) noexcept {
    plain::copy(dst, src, len);
}
inline void ram_zero(void *dst, size_t len) noexcept {
    plain::zero(dst, len);
}
inline void ram_copy(void *dst, const void *src, size_t len) noexcept {
    plain::copy(dst, src, len);
}
#else
inline void mem_zero(void *dst, size_t len) noexcept {
    words::zero(dst, len);
}
inline void mem_copy(void *dst, const void *src, size_t len) noexcept {
    words::copy(dst, src, len);
}
#if __STDC_HOSTED__ /* the unit tests: no kernel to call */
inline void ram_zero(void *dst, size_t len) noexcept {
    words::zero(dst, len);
}
inline void ram_copy(void *dst, const void *src, size_t len) noexcept {
    words::copy(dst, src, len);
}
#else
inline void ram_zero(void *dst, size_t len) noexcept {
    kpi_bzero(dst, len);
}
inline void ram_copy(void *dst, const void *src, size_t len) noexcept {
    kpi_memcpy(dst, src, len);
}
#endif
#endif

} // namespace malum
