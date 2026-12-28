/* Standalone freestanding bitpack helpers for Mesa v3d_packet_v71_pack.h */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#ifndef NDEBUG
#define NDEBUG 1
#endif
#ifndef assert
#define assert(x) ((void)0)
#endif
#ifndef util_bitpack_validate_value
#define util_bitpack_validate_value(x) ((void)(x))
#endif

static inline uint32_t fui(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}
static inline float uif(uint32_t u) {
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline uint64_t util_bitpack_uint(uint64_t v, uint32_t start, uint32_t end) {
    const uint32_t bits = end - start + 1u;
    const uint64_t mask = (bits >= 64u) ? ~0ULL : ((1ULL << bits) - 1ULL);
    return (v & mask) << start;
}

static inline uint64_t util_bitpack_sint(int64_t v, uint32_t start, uint32_t end) {
    const uint32_t bits = end - start + 1u;
    const uint64_t mask = (bits >= 64u) ? ~0ULL : ((1ULL << bits) - 1ULL);
    return ((uint64_t)v & mask) << start;
}

static inline uint64_t util_bitpack_ufixed(float v, uint32_t start, uint32_t end, uint32_t fract_bits) {
    const float scaled = v * (float)(1u << fract_bits);
    const uint64_t iv = (scaled <= 0.0f) ? 0ULL : (uint64_t)(scaled + 0.5f);
    return util_bitpack_uint(iv, start, end);
}

static inline uint64_t util_bitpack_sfixed(float v, uint32_t start, uint32_t end, uint32_t fract_bits) {
    const float scaled = v * (float)(1u << fract_bits);
    const int64_t iv = (scaled >= 0.0f) ? (int64_t)(scaled + 0.5f) : (int64_t)(scaled - 0.5f);
    return util_bitpack_sint(iv, start, end);
}
