#include "mirror_range.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// A small deterministic generator: the cases must be the same on every run.
static uint32_t next(uint32_t *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

static int inside(MalumByteRange r, uint64_t b) {
    return !malum_range_is_empty(r) && r.lo <= b && b < r.hi;
}

// Every byte the fetch reads inside the buffer is in the range, and the
// range is exactly the span of those bytes (not a byte more).
static void check_fetch(void) {
    uint32_t s = 1;
    for (unsigned n = 0; n < 20000; ++n) {
        const uint64_t len = next(&s) % 4096, offset = next(&s) % 512, stride = next(&s) % 64;
        const uint64_t lo = next(&s) % 40, hi = lo + next(&s) % 17;
        const uint64_t kmin = next(&s) % 50, span = next(&s) % 50;
        const uint64_t kmax = n % 7 == 0 && kmin ? kmin - 1 : kmin + span; // some empty element ranges
        const MalumByteRange r = malum_fetch_range(offset, stride, lo, hi, kmin, kmax, len);
        uint64_t first = UINT64_MAX, last = 0;
        for (uint64_t k = kmin; k <= kmax; ++k) {
            for (uint64_t b = offset + k * stride + lo; b < offset + k * stride + hi; ++b) {
                if (b >= len) continue;
                assert(inside(r, b));
                if (b < first) first = b;
                if (b + 1 > last) last = b + 1;
            }
        }
        if (first == UINT64_MAX)
            assert(malum_range_is_empty(r));
        else // exact, but for elements past the end of the buffer (then up to its end)
            assert(r.lo == first && last <= r.hi && r.hi <= len &&
                   (r.hi == last || offset + kmax * stride + lo >= len));
    }
    // Saturation: a span past 64 bits is the rest of the buffer, never a wrapped one.
    MalumByteRange r = malum_fetch_range(100, UINT64_MAX / 2, 0, 16, 0, 5, 1000);
    assert(r.lo == 100 && r.hi == 1000);
    r = malum_fetch_range(UINT64_MAX - 4, 1, 0, 16, 0, 0, 1000);
    assert(malum_range_is_empty(r));
    // A stride of 0 reads the same bytes for every element.
    r = malum_fetch_range(64, 0, 8, 24, 0, 1000, 4096);
    assert(r.lo == 72 && r.hi == 88);
}

static void check_args(void) {
    MalumByteRange r = malum_arg_range(256, 64, 4096);
    assert(r.lo == 256 && r.hi == 320);
    r = malum_arg_range(256, UINT64_MAX, 4096);
    assert(r.lo == 256 && r.hi == 4096);
    r = malum_arg_range(4090, 64, 4096);
    assert(r.lo == 4090 && r.hi == 4096);
    assert(malum_range_is_empty(malum_arg_range(256, 0, 4096)));
    assert(malum_range_is_empty(malum_arg_range(4096, 64, 4096)));
}

static void check_union(void) {
    MalumByteRange r = malum_range_empty();
    malum_range_add(&r, malum_range_empty());
    assert(malum_range_is_empty(r));
    malum_range_add(&r, (MalumByteRange){100, 200});
    assert(r.lo == 100 && r.hi == 200);
    malum_range_add(&r, (MalumByteRange){300, 310});
    assert(r.lo == 100 && r.hi == 310);
    malum_range_add(&r, (MalumByteRange){50, 60});
    assert(r.lo == 50 && r.hi == 310);
    malum_range_add(&r, (MalumByteRange){400, 400});
    assert(r.lo == 50 && r.hi == 310);
}

static void check_indices(void) {
    uint8_t buf[64];
    const uint16_t a[] = {7, 3, 0xffff, 9, 4};
    memcpy(buf + 1, a, sizeof a); // unaligned on purpose
    uint32_t mn, mx;
    assert(malum_index_bounds(buf + 1, 5, 2, 1, &mn, &mx) && mn == 3 && mx == 9);
    assert(malum_index_bounds(buf + 1, 5, 2, 0, &mn, &mx) && mn == 3 && mx == 0xffff);
    const uint16_t cut[] = {0xffff, 0xffff};
    memcpy(buf, cut, sizeof cut);
    assert(!malum_index_bounds(buf, 2, 2, 1, &mn, &mx));
    assert(!malum_index_bounds(buf, 0, 2, 0, &mn, &mx));
    const uint32_t b[] = {5, 0xffffffffu, 2, 11};
    memcpy(buf + 3, b, sizeof b);
    assert(malum_index_bounds(buf + 3, 4, 4, 1, &mn, &mx) && mn == 2 && mx == 11);
    assert(malum_index_bounds(buf + 3, 4, 4, 0, &mn, &mx) && mn == 2 && mx == 0xffffffffu);

    uint64_t kmin, kmax;
    assert(malum_base_vertex(3, 9, 10, &kmin, &kmax) && kmin == 13 && kmax == 19);
    assert(malum_base_vertex(3, 9, -3, &kmin, &kmax) && kmin == 0 && kmax == 6);
    assert(!malum_base_vertex(3, 9, -4, &kmin, &kmax));
    assert(!malum_base_vertex(0, 0xffffffffu, 1, &kmin, &kmax));
}

// The pointer bound: exact ceilings, and no bound when the sum overflows or reaches 2^limit.
static void check_affine(void) {
    uint64_t e;
    // std_vert-like: a float4x4 per instance, 64 * I + 64
    assert(malum_affine_end(64, 0, 64, 0, 32, 1000, 3, &e) && e == 256);
    // (16 * V + c) / 16 rounds up
    assert(malum_affine_end(15, 16, 0, 4, 32, 9, 0, &e) && e == 10);
    assert(malum_affine_end(16, 16, 0, 4, 32, 9, 0, &e) && e == 10);
    assert(malum_affine_end(17, 16, 0, 4, 32, 9, 0, &e) && e == 11);
    assert(malum_affine_end(0, 0, 0, 0, 64, 0, 0, &e) && e == 0);
    // at the shader's wrap limit there is no bound
    assert(!malum_affine_end(0, 16, 0, 0, 32, 0x10000000u, 0, &e));
    assert(malum_affine_end(0, 16, 0, 0, 32, 0x0fffffffu, 0, &e) && e == 0xfffffff0u);
    assert(!malum_affine_end(UINT64_MAX, 1, 0, 0, 64, 1, 0, &e));
    assert(!malum_affine_end(0, UINT64_MAX, 0, 0, 64, 2, 0, &e));
    assert(!malum_affine_end(0, 0, 2, 0, 64, 0, UINT64_MAX, &e));
    assert(!malum_affine_end(1, 0, 0, 64, 64, 0, 0, &e));
    // brute force against the definition
    uint32_t s = 7;
    for (unsigned n = 0; n < 20000; ++n) {
        const uint64_t c = next(&s) % 5000, v = next(&s) % 300, i = next(&s) % 300;
        const unsigned sh = next(&s) % 9, lim = 10 + next(&s) % 20;
        const uint64_t V = next(&s) % 400, I = next(&s) % 400;
        const uint64_t num = c + v * V + i * I;
        const int ok = malum_affine_end(c, v, i, sh, lim, V, I, &e);
        assert(ok == (num < (1ull << lim)));
        if (ok) assert(e * (1ull << sh) >= num && (e == 0 || (e - 1) * (1ull << sh) < num));
    }
}

int main(void) {
    check_fetch();
    check_args();
    check_union();
    check_indices();
    check_affine();
    puts("PASS mirror ranges: fetch extents, argument sizes, unions, index bounds, pointer bounds");
    return 0;
}
