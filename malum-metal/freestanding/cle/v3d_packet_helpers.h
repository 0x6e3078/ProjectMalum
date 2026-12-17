#pragma once

// Packing interface required by Mesa's generated V3D 7.1 command lists.
// The freestanding Metal translation unit never unpacks command lists.
#include <stdint.h>
#include <string.h>

static inline uint32_t fui(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

// Both endpoints are inclusive. Limit the shifted result so a value that
// wraps in its own field cannot set a bit in the next field.
static inline uint64_t util_bitpack_uint(uint64_t value, unsigned low, unsigned high) {
    return (value << low) & (UINT64_MAX >> (63 - high));
}

static inline uint64_t util_bitpack_sint(int64_t value, unsigned low, unsigned high) {
    return util_bitpack_uint((uint64_t)value, low, high);
}

// Viewport and LOD values round halfway cases away from zero.
static inline uint64_t util_bitpack_sfixed(float value, unsigned low, unsigned high, unsigned fraction) {
    const float units = value * (1u << fraction);
    const float rounded = units + __builtin_copysignf(0.5f, units);
    return util_bitpack_sint((int64_t)rounded, low, high);
}

static inline uint64_t util_bitpack_ufixed(float value, unsigned low, unsigned high, unsigned fraction) {
    if (value <= 0) return 0;
    const uint64_t units = (uint64_t)(value * (1u << fraction) + 0.5f);
    return util_bitpack_uint(units, low, high);
}
