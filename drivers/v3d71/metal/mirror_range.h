#pragma once
#include <stdint.h>

// Byte ranges of a host buffer that a GPU job can read, for copying only
// those bytes into the buffer's GPU mirror. A range is empty when lo >= hi.
// Every helper saturates instead of wrapping: a range that cannot be
// represented becomes the rest of the buffer, never a smaller one.
typedef struct {
    uint64_t lo, hi;
} MalumByteRange;

static inline MalumByteRange malum_range_empty(void) {
    return (MalumByteRange){UINT64_MAX, 0};
}

static inline int malum_range_is_empty(MalumByteRange r) {
    return r.lo >= r.hi;
}

// [lo, hi) clipped to a buffer of len bytes.
static inline MalumByteRange malum_range_clip(uint64_t lo, uint64_t hi, uint64_t len) {
    if (hi > len) hi = len;
    if (lo >= hi) return malum_range_empty();
    return (MalumByteRange){lo, hi};
}

// The smallest single range covering both (the gap between them included).
static inline void malum_range_add(MalumByteRange *r, MalumByteRange add) {
    if (malum_range_is_empty(add)) return;
    if (malum_range_is_empty(*r)) {
        *r = add;
        return;
    }
    if (add.lo < r->lo) r->lo = add.lo;
    if (add.hi > r->hi) r->hi = add.hi;
}

static inline uint64_t malum_sat_add(uint64_t a, uint64_t b) {
    uint64_t s;
    return __builtin_add_overflow(a, b, &s) ? UINT64_MAX : s;
}

static inline uint64_t malum_sat_mul(uint64_t a, uint64_t b) {
    uint64_t p;
    return __builtin_mul_overflow(a, b, &p) ? UINT64_MAX : p;
}

// A shader argument read through a binding at 'offset': [offset, offset + size).
// size UINT64_MAX (a pointer argument, no size in the AIR) runs to the end.
static inline MalumByteRange malum_arg_range(uint64_t offset, uint64_t size, uint64_t len) {
    if (!size) return malum_range_empty();
    return malum_range_clip(offset, malum_sat_add(offset, size), len);
}

// The vertex fetch of a binding at 'offset': element k (a vertex or an
// instance index) reads [offset + k * stride + lo, offset + k * stride + hi),
// for every k in [kmin, kmax]. A stride of 0 reads the same bytes for all.
static inline MalumByteRange malum_fetch_range(uint64_t offset, uint64_t stride, uint64_t lo, uint64_t hi,
                                               uint64_t kmin, uint64_t kmax, uint64_t len) {
    if (hi <= lo || kmax < kmin) return malum_range_empty();
    const uint64_t first = malum_sat_add(malum_sat_add(offset, malum_sat_mul(kmin, stride)), lo);
    const uint64_t last = malum_sat_add(malum_sat_add(offset, malum_sat_mul(kmax, stride)), hi);
    return malum_range_clip(first, last, len);
}

// The end of what a pointer argument's loads read from the binding offset:
// ceil((c + v * V + i * I) / 2^shift), for a vertex index of at most V and an
// instance index (and base instance) of at most I. Returns 0 when the sum
// overflows or is not below 2^limit (a limit of 64 or more has none), where
// the shader's own arithmetic could have wrapped.
static inline int malum_affine_end(uint64_t c, uint64_t v, uint64_t i, unsigned shift, unsigned limit,
                                   uint64_t V, uint64_t I, uint64_t *end) {
    uint64_t a, b, n;
    if (shift >= 64 || __builtin_mul_overflow(v, V, &a) || __builtin_mul_overflow(i, I, &b) ||
        __builtin_add_overflow(c, a, &n) || __builtin_add_overflow(n, b, &n))
        return 0;
    if (limit < 64 && (n >> limit)) return 0;
    *end = (n >> shift) + ((n & ((1ull << shift) - 1)) != 0);
    return 1;
}

// Smallest and largest of 'count' indices of isz (2 or 4) bytes. With
// restart, the strip restart value (all ones) is not a vertex and is skipped.
// Returns 0 when no index names a vertex.
static inline int malum_index_bounds(const uint8_t *p, uint64_t count, unsigned isz, int restart,
                                     uint32_t *min, uint32_t *max) {
    const uint32_t cut = isz == 2 ? 0xffffu : 0xffffffffu;
    uint32_t lo = UINT32_MAX, hi = 0;
    int any = 0;
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t v;
        if (isz == 2) {
            uint16_t s;
            __builtin_memcpy(&s, p + i * 2u, 2);
            v = s;
        } else {
            __builtin_memcpy(&v, p + i * 4u, 4);
        }
        if (restart && v == cut) continue;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        any = 1;
    }
    *min = lo;
    *max = hi;
    return any;
}

// Vertex indices [imin, imax] moved by a draw's base vertex. Returns 0 when
// one would be negative or past 32 bits: the caller assumes the whole buffer.
static inline int malum_base_vertex(uint32_t imin, uint32_t imax, int64_t base, uint64_t *kmin,
                                    uint64_t *kmax) {
    const int64_t a = (int64_t)imin + base, b = (int64_t)imax + base;
    if (a < 0 || b < 0 || b > (int64_t)UINT32_MAX) return 0;
    *kmin = (uint64_t)a;
    *kmax = (uint64_t)b;
    return 1;
}

// The buffers a render pass writes through its attachments: textures made with
// -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:] are stored to by
// the pass's tile stores whatever its pipelines do. parent[i] is attachment
// i's buffer (NULL: not a buffer's texture), stored[i] whether the pass
// stores it. Writes each buffer once, in attachment order, to out (room for
// n) and returns how many.
static inline unsigned malum_stored_parents(const void *const *parent, const uint8_t *stored, unsigned n,
                                            const void **out) {
    unsigned k = 0;
    for (unsigned i = 0; i < n; ++i) {
        if (!parent[i] || !stored[i]) continue;
        unsigned j = 0;
        while (j < k && out[j] != parent[i])
            ++j;
        if (j == k) out[k++] = parent[i];
    }
    return k;
}

// What a finished render pass copies back from its mirrors to host memory:
// every mirror when a pipeline stored to memory (or the "rpwb" switch asks
// for that), else only the buffers its attachments are stored to. A mirror
// the pass only read stays as uploaded, as host memory may hold newer CPU
// writes that a copy back would revert.
enum { MALUM_WB_NONE, MALUM_WB_ATTACHMENTS, MALUM_WB_ALL };
static inline int malum_pass_writeback(int pipelines_write, int rpwb_off, unsigned stored_parents) {
    if (pipelines_write || rpwb_off) return MALUM_WB_ALL;
    return stored_parents ? MALUM_WB_ATTACHMENTS : MALUM_WB_NONE;
}
