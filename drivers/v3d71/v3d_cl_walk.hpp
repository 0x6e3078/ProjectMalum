#pragma once
#include <stdint.h>

#include "v3d_jobs.h"

/* Reading a V3D 7.1 control list back after a render job stopped: packet lengths, the layout
 * of a render control list (RCL), and where a control-list address lies for the job. The
 * opcodes and lengths are Mesa's (MIT) src/broadcom/cle/v3d_packet.xml, as generated into
 * drivers/v3d71/metal/v3d_packet_v71_pack.h; the field positions read here are the ones that header
 * packs. Header-only so tests/drivers/gpu_cl_walk_test.cpp can drive it. */

namespace malum::v3d {

enum : uint8_t {
    kClHalt = 0,
    kClEndOfRendering = 13,
    kClReturn = 18,
    kClGenericTileList = 20,
    kClBranchImplicitTileList = 21,
    kClSupertileCoordinates = 23,
    kClRenderingModeCfg = 121,
    kClSupertileCfg = 122,
    kClTileListSetBase = 123,
    kClTileCoordinates = 124,
};

struct ClOpLength {
    uint8_t op, length;
};

/* {opcode, bytes} for every V3D 7.1 packet, by opcode */
inline constexpr ClOpLength kClOpLengths[] = {
    {0, 1},   {1, 1},   {4, 1},   {5, 1},   {6, 1},   {7, 1},   {8, 1},   {9, 1},   {10, 1},  {11, 1},
    {12, 1},  {13, 1},  {14, 2},  {15, 5},  {16, 5},  {17, 5},  {18, 1},  {19, 1},  {20, 9},  {21, 2},
    {22, 8},  {23, 3},  {25, 1},  {26, 1},  {27, 1},  {29, 13}, {30, 13}, {31, 1},  {32, 10}, {33, 11},
    {34, 14}, {36, 10}, {37, 11}, {38, 14}, {39, 14}, {43, 9},  {44, 9},  {54, 5},  {55, 5},  {56, 2},
    {57, 5},  {64, 5},  {65, 5},  {66, 5},  {67, 5},  {71, 2},  {72, 5},  {73, 9},  {74, 2},  {75, 1},
    {76, 3},  {77, 10}, {80, 6},  {83, 2},  {84, 5},  {86, 9},  {87, 5},  {88, 1},  {89, 5},  {91, 5},
    {92, 5},  {93, 9},  {96, 4},  {97, 1},  {98, 5},  {99, 1},  {100, 5}, {104, 5}, {105, 5}, {106, 9},
    {107, 9}, {108, 9}, {109, 9}, {110, 9}, {111, 9}, {112, 9}, {119, 2}, {120, 9}, {121, 9}, {122, 9},
    {123, 5}, {124, 4}, {125, 1}, {126, 2},
};

/* Bytes in the packet with this opcode, the opcode byte included; 0 for one the driver never
 * emits (the binner's own primitive packets in tile lists among them). */
constexpr uint8_t cl_packet_length(uint8_t op) noexcept {
    for (const ClOpLength &e : kClOpLengths)
        if (e.op == op) return e.length;
    return 0;
}

constexpr uint32_t cl_u32(const uint8_t *p) noexcept {
    return uint32_t{p[0]} | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
}

struct ClPacket {
    uint32_t offset;
    uint8_t op;
    uint8_t length; /* 0: an opcode without a known length, where the walk stopped */
};

/* Calls f(ClPacket) for every packet in [0, n) and returns the offset the walk stopped at: n,
 * or the first unknown or truncated packet (reported to f with length 0 or its own length). */
template <class F> uint32_t cl_walk(const uint8_t *p, uint32_t n, F &&f) noexcept {
    uint32_t off = 0;
    while (off < n) {
        const uint8_t op = p[off];
        const uint8_t len = cl_packet_length(op);
        if (!len || len > n - off) {
            f(ClPacket{off, op, 0});
            return off;
        }
        f(ClPacket{off, op, len});
        off += len;
    }
    return off;
}

/* The packet covering byte `at` of the list, or {at, byte, 0} when the walk stops before it. */
inline ClPacket cl_packet_at(const uint8_t *p, uint32_t n, uint32_t at) noexcept {
    ClPacket hit{at, at < n ? p[at] : uint8_t{0}, 0};
    bool found = false;
    cl_walk(p, n, [&](const ClPacket &k) noexcept {
        if (!found && k.length && at >= k.offset && at - k.offset < k.length) {
            hit = k;
            found = true;
        }
    });
    return hit;
}

inline constexpr uint32_t kRclMaxLists = 4;

/* What an RCL sets up, as far as reading it back needs. */
struct RclLayout {
    uint32_t width, height;  /* TILE_RENDERING_MODE_CFG_COMMON */
    uint32_t tile_w, tile_h; /* pixels */
    uint32_t render_targets;
    uint32_t tiles_x, tiles_y; /* MULTICORE_RENDERING_SUPERTILE_CFG */
    uint32_t st_w, st_h;       /* supertile in tiles */
    uint32_t frame_st_w, frame_st_h;
    uint32_t supertiles; /* SUPERTILE_COORDINATES packets */
    uint32_t first_col, first_row, last_col, last_row;
    uint32_t lists; /* START_ADDRESS_OF_GENERIC_TILE_LIST packets */
    uint32_t list_start[kRclMaxLists], list_end[kRclMaxLists];
    uint32_t bases; /* MULTICORE_RENDERING_TILE_LIST_SET_BASE packets */
    uint32_t base[kRclMaxLists];
    uint32_t packets;
    uint32_t walked; /* bytes the walk understood */
    bool ended;      /* END_OF_RENDERING seen */
};

inline RclLayout rcl_layout(const uint8_t *p, uint32_t n) noexcept {
    RclLayout l{};
    l.walked = cl_walk(p, n, [&](const ClPacket &k) noexcept {
        if (!k.length) return;
        const uint8_t *q = p + k.offset;
        ++l.packets;
        switch (k.op) {
        case kClRenderingModeCfg:
            if ((q[1] & 7u) == 0u) { /* sub id 0: the common configuration */
                l.render_targets = (q[1] >> 4) + 1u;
                l.width = q[2] | (uint32_t{q[3]} << 8);
                l.height = q[4] | (uint32_t{q[5]} << 8);
                l.tile_w = 8u << ((q[7] >> 4) & 7u);
                l.tile_h = 8u << ((q[7] >> 7) | ((q[8] & 3u) << 1));
            }
            break;
        case kClSupertileCfg:
            l.st_w = q[1] + 1u;
            l.st_h = q[2] + 1u;
            l.frame_st_w = q[3];
            l.frame_st_h = q[4];
            l.tiles_x = q[5] | ((uint32_t{q[6]} & 0xfu) << 8);
            l.tiles_y = (q[6] >> 4) | (uint32_t{q[7]} << 4);
            break;
        case kClSupertileCoordinates:
            if (!l.supertiles) {
                l.first_col = q[1];
                l.first_row = q[2];
            }
            l.last_col = q[1];
            l.last_row = q[2];
            ++l.supertiles;
            break;
        case kClGenericTileList:
            if (l.lists < kRclMaxLists) {
                l.list_start[l.lists] = cl_u32(q + 1);
                l.list_end[l.lists] = cl_u32(q + 5);
            }
            ++l.lists;
            break;
        case kClTileListSetBase:
            if (l.bases < kRclMaxLists) l.base[l.bases] = cl_u32(q + 1) & ~0xfu;
            ++l.bases;
            break;
        case kClEndOfRendering:
            l.ended = true;
            break;
        default:
            break;
        }
    });
    return l;
}

/* Where a control-list address of a render job lies: the codes the client reads (v3d_jobs.h) */
enum ClWhere : uint8_t {
    kWhereUnknown = MALUM_WHERE_UNKNOWN,
    kWhereRcl = MALUM_WHERE_RCL,              /* the job's RCL */
    kWhereGeneric = MALUM_WHERE_GENERIC,      /* a generic tile list the RCL points at */
    kWhereTileLists = MALUM_WHERE_TILE_LISTS, /* the tile lists the binner wrote (qma, qms) */
    kWhereOther = MALUM_WHERE_OTHER,          /* some other buffer */
};

struct ClPlace {
    ClWhere where;
    uint32_t offset; /* into that list, or into the tile memory */
    uint32_t list;   /* generic list number */
    bool initial;    /* tile lists: inside the 64-byte first block of a tile */
    uint32_t tile, tile_x, tile_y;
};

/* Tile lists start in one 64-byte block per tile, from the base the RCL sets, in row order
 * (Mesa's v3dx_rcl.c offsets layer l by l * tiles_x * tiles_y * 64 the same way); later blocks
 * are chained from the rest of the tile memory. */
inline constexpr uint32_t kTileListInitialBlock = 64;

inline ClPlace place_cl_address(uint32_t ca, uint32_t rcl_start, uint32_t rcl_end, const RclLayout &l,
                                uint32_t qma, uint32_t qms) noexcept {
    ClPlace r{};
    /* CA == the end: every packet was read and the frame has not finished */
    if (ca >= rcl_start && ca <= rcl_end && rcl_end > rcl_start) {
        r.where = kWhereRcl;
        r.offset = ca - rcl_start;
        return r;
    }
    const uint32_t lists = l.lists < kRclMaxLists ? l.lists : kRclMaxLists;
    for (uint32_t i = 0; i < lists; ++i) {
        if (ca >= l.list_start[i] && ca < l.list_end[i]) {
            r.where = kWhereGeneric;
            r.offset = ca - l.list_start[i];
            r.list = i;
            return r;
        }
    }
    if (qms && ca >= qma && ca - qma < qms) {
        r.where = kWhereTileLists;
        r.offset = ca - qma;
        uint32_t base = qma;
        const uint32_t bases = l.bases < kRclMaxLists ? l.bases : kRclMaxLists;
        for (uint32_t i = 0; i < bases; ++i)
            if (l.base[i] <= ca && l.base[i] >= base) base = l.base[i];
        const uint32_t tiles = l.tiles_x * l.tiles_y;
        const uint32_t index = (ca - base) / kTileListInitialBlock;
        if (tiles && index < tiles) {
            r.initial = true;
            r.tile = index;
            r.tile_x = index % l.tiles_x;
            r.tile_y = index / l.tiles_x;
        }
        return r;
    }
    return r;
}

/* Text helpers that need no printf: they write NUL-terminated text into [buf, buf + cap) and
 * return the length; output that does not fit is cut short. */
struct TextOut {
    char *buf;
    uint32_t cap, len;

    void put(char c) noexcept {
        if (len + 1u < cap) {
            buf[len++] = c;
            buf[len] = 0;
        }
    }
    void str(const char *s) noexcept {
        while (*s)
            put(*s++);
    }
    void hex(uint32_t v, uint32_t min_digits = 1) noexcept {
        char t[8];
        uint32_t k = 0;
        do {
            t[k++] = "0123456789abcdef"[v & 0xfu];
            v >>= 4;
        } while (v && k < 8u);
        while (k < min_digits && k < 8u)
            t[k++] = '0';
        while (k)
            put(t[--k]);
    }
    void dec(uint32_t v) noexcept {
        char t[10];
        uint32_t k = 0;
        do {
            t[k++] = static_cast<char>('0' + v % 10u);
            v /= 10u;
        } while (v && k < 10u);
        while (k)
            put(t[--k]);
    }
};

/* The list's packets as "offset:opcode" (both hex), a run of one opcode as "offset:opcodexN",
 * the place the walk stopped as "offset:opcode?". Starts at the packet `from` lies in. */
inline uint32_t format_cl_ops(const uint8_t *p, uint32_t n, uint32_t from, char *buf, uint32_t cap) noexcept {
    TextOut o{buf, cap, 0};
    if (cap) buf[0] = 0;
    uint32_t run_off = 0, run_len = 0;
    uint8_t run_op = 0;
    auto flush = [&]() noexcept {
        if (!run_len) return;
        if (o.len) o.put(' ');
        o.hex(run_off);
        o.put(':');
        o.hex(run_op);
        if (run_len > 1u) {
            o.put('x');
            o.dec(run_len);
        }
        run_len = 0;
    };
    cl_walk(p, n, [&](const ClPacket &k) noexcept {
        if (k.length && k.offset + k.length <= from) return;
        if (!k.length) {
            flush();
            if (o.len) o.put(' ');
            o.hex(k.offset);
            o.put(':');
            o.hex(k.op);
            o.put('?');
            return;
        }
        if (run_len && k.op == run_op) {
            ++run_len;
            return;
        }
        flush();
        run_off = k.offset;
        run_op = k.op;
        run_len = 1;
    });
    flush();
    return o.len;
}

/* Bytes as hex pairs, a '|' before the byte at `mark` (pass n or more for none). */
inline uint32_t format_cl_bytes(const uint8_t *p, uint32_t n, uint32_t mark, char *buf,
                                uint32_t cap) noexcept {
    TextOut o{buf, cap, 0};
    if (cap) buf[0] = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (i == mark)
            o.put('|');
        else if (i)
            o.put(' ');
        o.hex(p[i], 2);
    }
    return o.len;
}

} // namespace malum::v3d
