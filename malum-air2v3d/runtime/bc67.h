/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* BC6H and BC7 blocks to texels, in the language that C and Metal share: for the kernel pectin_decode_bc
 * (mfcs_decode_bc.metal) and the driver's own copies. The tables are the format's, as Mesa has them
 * (src/util/format/texcompress_bptc_tmp.h, MIT). */
#ifndef PECTIN_BC67_H
#define PECTIN_BC67_H

#ifdef __METAL_VERSION__
#define BC_TABLE constant
#define BC_LOCAL thread
#else
typedef unsigned int uint;
#define BC_TABLE static const
#define BC_LOCAL
#endif

BC_TABLE uint bc_subsets2[64] = {
    0x50505050u, 0x40404040u, 0x54545454u, 0x54505040u, 0x50404000u, 0x55545450u, 0x55545040u, 0x54504000u,
    0x50400000u, 0x55555450u, 0x55544000u, 0x54400000u, 0x55555440u, 0x55550000u, 0x55555500u, 0x55000000u,
    0x55150100u, 0x00004054u, 0x15010000u, 0x00405054u, 0x00004050u, 0x15050100u, 0x05010000u, 0x40505054u,
    0x00404050u, 0x05010100u, 0x14141414u, 0x05141450u, 0x01155440u, 0x00555500u, 0x15014054u, 0x05414150u,
    0x44444444u, 0x55005500u, 0x11441144u, 0x05055050u, 0x05500550u, 0x11114444u, 0x41144114u, 0x44111144u,
    0x15055054u, 0x01055040u, 0x05041050u, 0x05455150u, 0x14414114u, 0x50050550u, 0x41411414u, 0x00141400u,
    0x00041504u, 0x00105410u, 0x10541000u, 0x04150400u, 0x50410514u, 0x41051450u, 0x05415014u, 0x14054150u,
    0x41050514u, 0x41505014u, 0x40011554u, 0x54150140u, 0x50505500u, 0x00555050u, 0x15151010u, 0x54540404u,
};
BC_TABLE uint bc_subsets3[64] = {
    0xaa685050u, 0x6a5a5040u, 0x5a5a4200u, 0x5450a0a8u, 0xa5a50000u, 0xa0a05050u, 0x5555a0a0u, 0x5a5a5050u,
    0xaa550000u, 0xaa555500u, 0xaaaa5500u, 0x90909090u, 0x94949494u, 0xa4a4a4a4u, 0xa9a59450u, 0x2a0a4250u,
    0xa5945040u, 0x0a425054u, 0xa5a5a500u, 0x55a0a0a0u, 0xa8a85454u, 0x6a6a4040u, 0xa4a45000u, 0x1a1a0500u,
    0x0050a4a4u, 0xaaa59090u, 0x14696914u, 0x69691400u, 0xa08585a0u, 0xaa821414u, 0x50a4a450u, 0x6a5a0200u,
    0xa9a58000u, 0x5090a0a8u, 0xa8a09050u, 0x24242424u, 0x00aa5500u, 0x24924924u, 0x24499224u, 0x50a50a50u,
    0x500aa550u, 0xaaaa4444u, 0x66660000u, 0xa5a0a5a0u, 0x50a050a0u, 0x69286928u, 0x44aaaa44u, 0x66666600u,
    0xaa444444u, 0x54a854a8u, 0x95809580u, 0x96969600u, 0xa85454a8u, 0x80959580u, 0xaa141414u, 0x96960000u,
    0xaaaa1414u, 0xa05050a0u, 0xa0a5a5a0u, 0x96000000u, 0x40804080u, 0xa9a8a9a8u, 0xaaaaaa44u, 0x2a4a5254u,
};
/* the texels whose index has one bit less: the second subset of two; the second and the third of three */
BC_TABLE uint bc_anchors[64] = {
    0xf3fu, 0x83fu, 0x8ffu, 0x3ffu, 0xf8fu, 0xf3fu, 0x3ffu, 0x8ffu, 0xf8fu, 0xf8fu, 0xf6fu, 0xf6fu, 0xf6fu,
    0xf5fu, 0xf3fu, 0x83fu, 0xf3fu, 0x832u, 0xf88u, 0x3f2u, 0xf32u, 0x838u, 0xf68u, 0x8afu, 0x352u, 0xf88u,
    0x682u, 0xa62u, 0xf88u, 0xf58u, 0xaf2u, 0x8f2u, 0xf8fu, 0x3ffu, 0xf36u, 0xa58u, 0xa62u, 0x8a8u, 0x98fu,
    0xaffu, 0x6f2u, 0xf38u, 0x8f2u, 0xf52u, 0x3f2u, 0x6ffu, 0x6ffu, 0x8f6u, 0xf36u, 0x3f2u, 0xf56u, 0xf58u,
    0xf5fu, 0xf8fu, 0xf52u, 0xfa2u, 0xf5fu, 0xfafu, 0xf8fu, 0xfdfu, 0x3ffu, 0xfc2u, 0xf32u, 0x83fu,
};
/* BC7: subsets, partition bits, rotation, index selection, colour and alpha bits, a p-bit per endpoint or per
 * subset, index bits and second index bits */
BC_TABLE uint bc7_modes[8] = {
    0x03104043u, 0x03206062u, 0x02005063u, 0x02107062u, 0x32065301u, 0x22087101u, 0x04177001u, 0x02155062u,
};
/* BC6H: transformed, partition bits, endpoint bits, index bits and the bits of each delta (0: reserved) */
BC_TABLE uint bc6_modes[18] = {
    0x55530a51u, 0x66630751u, 0x44530b51u, 0xaaa40a00u, 0x45430b51u, 0x99940b01u,
    0x54430b51u, 0x88840c01u, 0x55530951u, 0x44441001u, 0x55630851u, 0x00000000u,
    0x56530851u, 0x00000000u, 0x65530851u, 0x00000000u, 0x66630650u, 0x00000000u,
};
/* the first of its fields and their number << 16 */
BC_TABLE uint bc6_first[18] = {
    0x00130000u, 0x00170013u, 0x0012002au, 0x0006003cu, 0x00140042u, 0x00090056u,
    0x0014005fu, 0x00090073u, 0x0013007cu, 0x0009008fu, 0x00130098u, 0x00000000u,
    0x001500abu, 0x00000000u, 0x001500c0u, 0x00000000u, 0x001700d5u, 0x00000000u,
};
/* endpoint, component << 2, first bit << 4, bits << 8, reversed << 12 */
BC_TABLE uint bc6_fields[236] = {
    0x0146u, 0x014au, 0x014bu, 0x0a00u, 0x0a04u, 0x0a08u, 0x0501u, 0x0147u, 0x0406u, 0x0505u, 0x010bu,
    0x0407u, 0x0509u, 0x011bu, 0x040au, 0x0502u, 0x012bu, 0x0503u, 0x013bu, 0x0156u, 0x0147u, 0x0157u,
    0x0700u, 0x010bu, 0x011bu, 0x014au, 0x0704u, 0x015au, 0x012bu, 0x0146u, 0x0708u, 0x013bu, 0x015bu,
    0x014bu, 0x0601u, 0x0406u, 0x0605u, 0x0407u, 0x0609u, 0x040au, 0x0602u, 0x0603u, 0x0a00u, 0x0a04u,
    0x0a08u, 0x0501u, 0x01a0u, 0x0406u, 0x0405u, 0x01a4u, 0x010bu, 0x0407u, 0x0409u, 0x01a8u, 0x011bu,
    0x040au, 0x0502u, 0x012bu, 0x0503u, 0x013bu, 0x0a00u, 0x0a04u, 0x0a08u, 0x0a01u, 0x0a05u, 0x0a09u,
    0x0a00u, 0x0a04u, 0x0a08u, 0x0401u, 0x01a0u, 0x0147u, 0x0406u, 0x0505u, 0x01a4u, 0x0407u, 0x0409u,
    0x01a8u, 0x011bu, 0x040au, 0x0402u, 0x010bu, 0x012bu, 0x0403u, 0x0146u, 0x013bu, 0x0a00u, 0x0a04u,
    0x0a08u, 0x0901u, 0x01a0u, 0x0905u, 0x01a4u, 0x0909u, 0x01a8u, 0x0a00u, 0x0a04u, 0x0a08u, 0x0401u,
    0x01a0u, 0x014au, 0x0406u, 0x0405u, 0x01a4u, 0x010bu, 0x0407u, 0x0509u, 0x01a8u, 0x040au, 0x0402u,
    0x011bu, 0x012bu, 0x0403u, 0x014bu, 0x013bu, 0x0a00u, 0x0a04u, 0x0a08u, 0x0801u, 0x12a0u, 0x0805u,
    0x12a4u, 0x0809u, 0x12a8u, 0x0900u, 0x014au, 0x0904u, 0x0146u, 0x0908u, 0x014bu, 0x0501u, 0x0147u,
    0x0406u, 0x0505u, 0x010bu, 0x0407u, 0x0509u, 0x011bu, 0x040au, 0x0502u, 0x012bu, 0x0503u, 0x013bu,
    0x0a00u, 0x0a04u, 0x0a08u, 0x0401u, 0x16a0u, 0x0405u, 0x16a4u, 0x0409u, 0x16a8u, 0x0800u, 0x0147u,
    0x014au, 0x0804u, 0x012bu, 0x0146u, 0x0808u, 0x013bu, 0x014bu, 0x0601u, 0x0406u, 0x0505u, 0x010bu,
    0x0407u, 0x0509u, 0x011bu, 0x040au, 0x0602u, 0x0603u, 0x0800u, 0x010bu, 0x014au, 0x0804u, 0x0156u,
    0x0146u, 0x0808u, 0x0157u, 0x014bu, 0x0501u, 0x0147u, 0x0406u, 0x0605u, 0x0407u, 0x0509u, 0x011bu,
    0x040au, 0x0502u, 0x012bu, 0x0503u, 0x013bu, 0x0800u, 0x011bu, 0x014au, 0x0804u, 0x015au, 0x0146u,
    0x0808u, 0x015bu, 0x014bu, 0x0501u, 0x0147u, 0x0406u, 0x0505u, 0x010bu, 0x0407u, 0x0609u, 0x040au,
    0x0502u, 0x012bu, 0x0503u, 0x013bu, 0x0600u, 0x0147u, 0x010bu, 0x011bu, 0x014au, 0x0604u, 0x0156u,
    0x015au, 0x012bu, 0x0146u, 0x0608u, 0x0157u, 0x013bu, 0x015bu, 0x014bu, 0x0601u, 0x0406u, 0x0605u,
    0x0407u, 0x0609u, 0x040au, 0x0602u, 0x0603u,
};

BC_TABLE uint bc_weights[3][16] = {
    {0, 21, 43, 64},
    {0, 9, 18, 27, 37, 46, 55, 64},
    {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64},
};

typedef struct {
    int e[6][4];               /* two endpoints per subset */
    uint subsets, anchors;     /* the subset of each texel (2 bits), the anchors (1 bit) */
    uint at, bits, at2, bits2; /* the indices */
    uint swap, rotation, kind; /* kind: 0 BC7, 1 and 2 BC6H unsigned and signed; 3: reserved */
} BcBlock;

static inline uint bc_bits(BC_LOCAL const uint *b, uint at, uint n) {
    if (!n) return 0;
    const uint word = at >> 5, shift = at & 31u;
    uint v = b[word] >> shift;
    if (shift + n > 32u) v |= b[word + 1u] << (32u - shift);
    return v & ((1u << n) - 1u);
}

static inline int bc_mix(int a, int b, uint index, uint bits) {
    const int w = (int)bc_weights[bits - 2u][index];
    return ((64 - w) * a + w * b + 32) >> 6;
}

static inline void bc_partition(BC_LOCAL BcBlock *o, uint count, uint partition) {
    const uint a = bc_anchors[partition];
    o->subsets = count == 1u ? 0u : count == 2u ? bc_subsets2[partition] : bc_subsets3[partition];
    o->anchors = 1u | (count == 2u   ? 1u << (a & 15u)
                       : count == 3u ? 1u << (a >> 4 & 15u) | 1u << (a >> 8)
                                     : 0u);
}

static inline void bc7_open(BC_LOCAL const uint *b, BC_LOCAL BcBlock *o) {
    uint mode = 0;
    while (mode < 8u && !(b[0] >> mode & 1u))
        ++mode;
    o->kind = mode < 8u ? 0u : 3u;
    if (mode == 8u) return;
    const uint m = bc7_modes[mode];
    const uint count = m & 15u, colour = m >> 12 & 15u, alpha = m >> 16 & 15u;
    const uint each = m >> 20 & 1u, shared = m >> 21 & 1u, ends = count * 2u;
    uint at = mode + 1u;
    bc_partition(o, count, bc_bits(b, at, m >> 4 & 15u));
    at += m >> 4 & 15u;
    o->rotation = bc_bits(b, at, (m >> 8 & 1u) * 2u);
    at += (m >> 8 & 1u) * 2u;
    o->swap = bc_bits(b, at, m >> 9 & 1u);
    at += m >> 9 & 1u;
    for (uint c = 0; c < 4u; ++c) {
        const uint n = c < 3u ? colour : alpha;
        for (uint i = 0; i < ends; ++i, at += n)
            o->e[i][c] = (int)bc_bits(b, at, n);
    }
    const uint p = each | shared;
    for (uint i = 0; i < ends; ++i) {
        const uint bit = p ? bc_bits(b, at + (each ? i : i >> 1), 1u) : 0u;
        for (uint c = 0; c < 4u; ++c) {
            const uint n = (c < 3u ? colour : alpha) + p;
            const uint v = ((uint)o->e[i][c] << p | bit) << (8u - n);
            o->e[i][c] = c == 3u && !alpha ? 255 : (int)(v | v >> n);
        }
    }
    at += each ? ends : shared ? count : 0u;
    o->at = at;
    o->bits = m >> 24 & 15u;
    o->at2 = at + 16u * o->bits - count;
    o->bits2 = m >> 28;
}

static inline int bc_signed(int v, uint bits) {
    const int top = 1 << (bits - 1u);
    return ((v & ((top << 1) - 1)) ^ top) - top;
}

static inline int bc6_unquantize(int v, uint bits, uint is_signed) {
    if (!is_signed) {
        if (bits >= 15u || !v) return v;
        return v == (1 << bits) - 1 ? 0xffff : ((v << 15) + 0x4000) >> (bits - 1u);
    }
    v = bc_signed(v, bits);
    if (bits >= 16u || !v) return v;
    const int a = v < 0 ? -v : v;
    const int r = a >= (1 << (bits - 1u)) - 1 ? 0x7fff : ((a << 15) + 0x4000) >> (bits - 1u);
    return v < 0 ? -r : r;
}

static inline void bc6_open(BC_LOCAL const uint *b, uint is_signed, BC_LOCAL BcBlock *o) {
    const uint wide = b[0] >> 1 & 1u;
    const uint mode = wide ? ((b[0] >> 1 & 14u) | (b[0] & 1u)) + 2u : b[0] & 3u;
    const uint m = bc6_modes[mode], bits = m >> 8 & 31u;
    o->kind = m ? 1u + is_signed : 3u;
    if (!m) return;
    uint at = wide ? 5u : 2u;
    for (uint i = 0; i < 4u; ++i)
        for (uint c = 0; c < 4u; ++c)
            o->e[i][c] = 0;
    const uint first = bc6_first[mode] & 0xffffu, last = first + (bc6_first[mode] >> 16);
    for (uint i = first; i < last; ++i) {
        const uint f = bc6_fields[i], n = f >> 8 & 15u;
        uint v = bc_bits(b, at, n);
        at += n;
        if (f >> 12) {
            uint r = 0;
            for (uint k = 0; k < n; ++k)
                r |= (v >> k & 1u) << (n - 1u - k);
            v = r;
        }
        o->e[f & 3u][f >> 2 & 3u] |= (int)(v << (f >> 4 & 15u));
    }
    const uint partition = m >> 4 & 15u, count = partition ? 2u : 1u;
    for (uint i = 0; i < count * 2u; ++i)
        for (uint c = 0; c < 3u; ++c) {
            if (i && (m & 1u))
                o->e[i][c] =
                    (o->e[0][c] + bc_signed(o->e[i][c], m >> (20u + c * 4u) & 15u)) & ((1 << bits) - 1);
        }
    for (uint i = 0; i < count * 2u; ++i)
        for (uint c = 0; c < 3u; ++c)
            o->e[i][c] = bc6_unquantize(o->e[i][c], bits, is_signed);
    bc_partition(o, count, bc_bits(b, at, partition));
    o->at = at + partition;
    o->bits = m >> 16 & 15u;
    o->bits2 = o->swap = o->rotation = 0;
    o->at2 = 0;
}

/* BC7: RGBA8 in out[0]. BC6H: RGBA16F in out[0] and out[1]. */
static inline void bc_texel(BC_LOCAL const uint *b, BC_LOCAL const BcBlock *o, uint texel, uint half_float,
                            BC_LOCAL uint *out) {
    if (o->kind == 3u) {
        out[0] = 0;
        out[1] = half_float ? 0x3c000000u : 0u;
        return;
    }
    uint before = 0;
    for (uint i = 0; i < 16u; ++i)
        before += i < texel ? o->anchors >> i & 1u : 0u;
    const uint anchor = o->anchors >> texel & 1u, s = (o->subsets >> (texel * 2u) & 3u) * 2u;
    const uint first = bc_bits(b, o->at + o->bits * texel - before, o->bits - anchor);
    const uint second = o->bits2 ? bc_bits(b, o->at2 + o->bits2 * texel - before, o->bits2 - anchor) : first;
    const uint bits2 = o->bits2 ? o->bits2 : o->bits;
    int v[4];
    for (uint c = 0; c < 4u; ++c) {
        const uint other = c < 3u ? o->swap : !o->swap;
        v[c] = bc_mix(o->e[s][c], o->e[s + 1u][c], other ? second : first, other ? bits2 : o->bits);
    }
    if (half_float) {
        for (uint c = 0; c < 3u; ++c) {
            if (o->kind == 1u)
                v[c] = v[c] * 31 / 64;
            else
                v[c] = v[c] < -1 ? (-v[c] * 31 / 32) | 0x8000 : v[c] * 31 / 32; /* never minus zero */
        }
        out[0] = (uint)v[0] | (uint)v[1] << 16;
        out[1] = (uint)v[2] | 0x3c000000u;
        return;
    }
    if (o->rotation) {
        const int t = v[o->rotation - 1u];
        v[o->rotation - 1u] = v[3];
        v[3] = t;
    }
    out[0] = (uint)v[0] | (uint)v[1] << 8 | (uint)v[2] << 16 | (uint)v[3] << 24;
    out[1] = 0;
}

#endif
