/*
 * Project Malum -- wire protocol between the WindowServer Metal plug-in (RavynV3DMetal, arm64e, freestanding) and the
 * GPU daemon (malum_gpud, arm64, Mesa v3d + the HakiOS/DarwinTV Metal-over-Gallium library).
 *
 * One unix socket, one client. The plug-in sends the Metal command stream (render passes, draws, texture data) and a
 * PRESENT per frame; the daemon replies with the damaged rectangle, which it has written as BGRA8 into the shared
 * file MG_FB at the same position and stride as the screen (row stride MG_FB_STRIDE bytes), so the plug-in copies it
 * to the scanout framebuffer.
 *
 * Everything is little-endian and naturally aligned; every payload begins with its struct, then the byte runs the
 * struct's *_len fields announce, in the order of the fields.
 * SPDX-License-Identifier: MIT
 */
#ifndef MALUM_GPU_PROTO_H
#define MALUM_GPU_PROTO_H
#include <stdint.h>

#define MG_SOCK "/private/tmp/malum-gpu.sock"   /* unused: WindowServer's sandbox refuses unix-socket connects (EPERM) */
/* The transport: two FIFOs, which the sandbox treats as files. The daemon keeps MG_REQ open read-write (so a client's
 * non-blocking write open succeeds exactly when the daemon runs) and answers on MG_REP. Every client begins with MG_HELLO,
 * which resets the daemon's state. */
#define MG_REQ "/private/tmp/malum-gpu.req"
#define MG_REP "/private/tmp/malum-gpu.rep"
#define MG_FB "/private/tmp/malum-gpu.fb"
#define MG_FB_STRIDE (4096u * 4u)           /* bytes per row of the shared frame */
#define MG_FB_ROWS 2304u
#define MG_FB_SIZE ((size_t)MG_FB_STRIDE * MG_FB_ROWS)
#define MG_MAGIC 0x4d475055u                /* 'MGPU' */

enum {
    MG_HELLO = 1,   /* client -> daemon, empty; daemon answers MG_REPLY {status 0} */
    MG_PASS = 2,    /* a render pass begins on a target */
    MG_TEX = 3,     /* texture contents (new or changed) */
    MG_DRAW = 4,
    MG_PRESENT = 5, /* finish the queued work, answer with the damage rectangle */
    MG_REPLY = 6,
};

struct mg_hdr {
    uint32_t magic, type, len, seq;
};

struct mg_pass {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t load;            /* MTLLoadAction: 0 dont care, 1 load, 2 clear */
    float clear[4];
    uint32_t init_len;        /* bytes of initial contents that follow: only when the daemon has no such target and load == 1 */
    uint32_t pad;
};

struct mg_tex {
    uint64_t id;
    uint32_t w, h, fmt, pitch;
    uint32_t sw;              /* MTLTextureSwizzleChannels, 0 for none */
    uint32_t len;
    uint32_t pad;
};

struct mg_draw {
    char label[160];
    uint32_t prim, start, count, indexed, itype, inst;
    int32_t base_vertex;
    uint32_t has_vp, has_sc;
    float vp[6];
    uint32_t sc[4];
    uint32_t vb_len[16], fb_len[16];     /* bytes of each bound buffer, from its bound offset; 0: nothing bound */
    uint32_t ft_kind[32];                /* 0 none, 1 a render target the daemon has, 2 a texture sent with MG_TEX */
    uint64_t ft_id[32];
    uint64_t rt_id;                      /* the render target the draw is for */
    uint32_t ib_len;
    uint32_t pad;
};

struct mg_present {
    uint64_t id;
    uint32_t w, h;            /* of the target */
    uint32_t x, y, dw, dh;    /* rectangle wanted; dw == 0: all of it */
};

struct mg_reply {
    uint32_t status;          /* 0 ok */
    uint32_t x, y, w, h;      /* what was written to MG_FB */
    uint32_t draws, drawn, refused;
};

#endif
