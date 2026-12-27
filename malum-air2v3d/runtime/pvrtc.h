/* Ported from Pectin (github.com/Cosmo/pectin, 6932d9a9) by Cosmo; MIT license. */
/* PVRTC blocks to texels, in the language that C and Metal share: for the kernel pectin_decode_pvrtc
 * (mfcs_texels.metal). The format: Khronos Data Format Specification, "PVRTC Compressed Texture Image Formats".
 *
 * An image is a square with a power of two on each side. Its blocks are in Morton order, each 64 bits for 4 x 4 texels
 * (4 bits each) or 8 x 4 (2 bits): the modulation, then the two colours. */
#ifndef PECTIN_PVRTC_H
#define PECTIN_PVRTC_H

#ifdef __METAL_VERSION__
#define PVRTC_BLOCKS device const uint *
#define PVRTC_LOCAL thread
#else
typedef unsigned int uint;
#define PVRTC_BLOCKS const uint *
#define PVRTC_LOCAL
#endif

typedef struct {
    uint columns, rows, pitch; /* blocks; words from one row of blocks in memory to the next */
    uint wide;                 /* 1: 8 x 4 texels */
} PvrtcImage;

/* The first word of the block at (x, y), which wraps around the image. y has the lower bits of the Morton order. */
static inline uint pvrtc_at(PvrtcImage m, uint x, uint y) {
    uint at = 0u, bit = 0u;
    x &= m.columns - 1u;
    y &= m.rows - 1u;
    for (uint side = 1u; side < m.columns || side < m.rows; side <<= 1) {
        if (side < m.rows) at |= (y & side ? 1u : 0u) << bit++;
        if (side < m.columns) at |= (x & side ? 1u : 0u) << bit++;
    }
    return at / m.columns * m.pitch + at % m.columns * 2u;
}

/* The colours of a block: 5 bits for red, green and blue, 4 for alpha */
static inline void pvrtc_colour(uint word, uint second, PVRTC_LOCAL uint *c) {
    const uint v = second ? word >> 16 : word & 0xfffeu;
    if (v & 0x8000u) {
        c[0] = v >> 10 & 31u;
        c[1] = v >> 5 & 31u;
        c[2] = v & 31u;
        if (!second) c[2] |= c[2] >> 4;
        c[3] = 15u;
    } else {
        c[0] = v >> 7 & 30u;
        c[0] |= c[0] >> 4;
        c[1] = v >> 3 & 30u;
        c[1] |= c[1] >> 4;
        c[2] = v << 1 & 30u;
        c[2] |= second ? c[2] >> 4 : c[2] >> 3;
        c[3] = v >> 11 & 14u;
    }
}

/* How much of the second colour a texel takes, in eighths. 16 more: transparent */
static inline uint pvrtc_modulation(PVRTC_BLOCKS blocks, PvrtcImage m, uint x, uint y) {
    const uint at = pvrtc_at(m, m.wide ? x >> 3 : x >> 2, y >> 2);
    const uint bits = blocks[at], mode = blocks[at + 1u] & 1u;
    if (!m.wide) {
        const uint v = bits >> ((y & 3u) * 8u + (x & 3u) * 2u) & 3u;
        return mode ? (v == 2u ? 20u : v ? v * 4u - (v == 3u ? 4u : 0u) : 0u) : v * 3u - (v >> 1);
    }
    if (!mode) return (bits >> ((y & 3u) * 8u + (x & 7u)) & 1u) * 8u;
    /* every second texel, and in the lower bit of two of them how to make the others */
    const uint i = (y & 3u) * 8u + (x & 6u);
    uint v = bits >> i & 3u;
    if (i == 0u || (i == 20u && (bits & 1u))) v = (v & 2u) | v >> 1;
    return v * 3u - (v >> 1);
}

/* RGBA8 */
static inline uint pvrtc_texel(PVRTC_BLOCKS blocks, PvrtcImage m, uint x, uint y) {
    const uint width = m.wide ? 8u : 4u, shift = m.wide ? 3u : 2u;
    const uint px = x + m.columns * width - width / 2u, py = y + m.rows * 4u - 2u;
    const uint fx = px & (width - 1u), fy = py & 3u;
    uint sum[2][4] = {{0u, 0u, 0u, 0u}, {0u, 0u, 0u, 0u}};
    for (uint i = 0u; i < 4u; ++i) {
        const uint weight = (i & 1u ? fx : width - fx) * (i & 2u ? fy : 4u - fy);
        const uint word = blocks[pvrtc_at(m, (px >> shift) + (i & 1u), (py >> 2) + (i >> 1)) + 1u];
        for (uint second = 0u; second < 2u; ++second) {
            uint c[4];
            pvrtc_colour(word, second, c);
            for (uint k = 0u; k < 4u; ++k)
                sum[second][k] += c[k] * weight;
        }
    }

    uint how;
    const uint at = pvrtc_at(m, x >> shift, y >> 2), bits = blocks[at];
    if (!m.wide || !(blocks[at + 1u] & 1u) || !((x + y) & 1u)) {
        how = pvrtc_modulation(blocks, m, x, y);
    } else {
        const uint w = m.columns * 8u, h = m.rows * 4u;
        const uint across =
            pvrtc_modulation(blocks, m, x + w - 1u, y) + pvrtc_modulation(blocks, m, x + 1u, y);
        const uint down = pvrtc_modulation(blocks, m, x, y + h - 1u) + pvrtc_modulation(blocks, m, x, y + 1u);
        how = !(bits & 1u)      ? (across + down + 2u) >> 2
              : bits >> 20 & 1u ? (down + 1u) >> 1
                                : (across + 1u) >> 1;
    }
    uint texel = 0u;
    for (uint k = 0u; k < 4u; ++k) {
        uint v[2];
        for (uint i = 0u; i < 2u; ++i) {
            const uint s = m.wide ? sum[i][k] >> 1 : sum[i][k];
            v[i] = k < 3u ? (s >> 1) + (s >> 6) : s + (s >> 4);
        }
        const uint part = how & 15u;
        texel |= (k == 3u && how > 15u ? 0u : (v[0] * (8u - part) + v[1] * part) >> 3) << (8u * k);
    }
    return texel;
}
#endif
