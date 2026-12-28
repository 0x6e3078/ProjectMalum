/* mfv3d_cl.h - control-list packing glue for Mesa's generated V3D 7.1 packers.
 *
 * Mesa's gen_pack_header.py emits V3D71_<PACKET>_pack() functions that need
 * four hooks: the user-data type passed to every packer, the address type of
 * address fields, how to turn an address into a 32-bit GPU VA, and a callback
 * for each address so the driver can track which BOs a job references (the
 * kernel needs that list to keep them resident). This header provides those
 * hooks, modelled on src/broadcom/vulkan/v3dv_cl.h (MIT).
 */
#ifndef MFV3D_CL_H
#define MFV3D_CL_H

#include "mfv3d.h"

#include <assert.h>
#include <string.h>

struct mf_addr {
    struct mf_bo *bo;
    uint32_t offset;
};

static inline struct mf_addr mf_addr(struct mf_bo *bo, uint32_t offset) {
    struct mf_addr a = {bo, offset};
    return a;
}

void mf_job_add_bo(struct mf_job *job, struct mf_bo *bo);

static inline void mf_cl_pack_emit_reloc(struct mf_cl *cl, const struct mf_addr *addr) {
    if (cl && cl->job && addr->bo) mf_job_add_bo(cl->job, addr->bo);
}

#define __gen_user_data struct mf_cl
#define __gen_address_type struct mf_addr
#define __gen_address_offset(reloc) (((reloc)->bo ? (reloc)->bo->offset : 0) + (reloc)->offset)
#define __gen_emit_reloc mf_cl_pack_emit_reloc

#ifndef V3D_VERSION
#define V3D_VERSION 71
#endif
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

static inline uint32_t mf_cl_offset(const struct mf_cl *cl) {
    return (uint32_t)(cl->next - cl->base);
}

static inline struct mf_addr mf_cl_address(const struct mf_cl *cl) {
    return mf_addr(cl->bo, mf_cl_offset(cl));
}

/* Reserve space; on overflow the job is marked failed and emission goes to a
 * scratch area so callers need no per-packet checks. */
uint8_t *mf_cl_reserve(struct mf_cl *cl, uint32_t bytes);

#define mf_packet_header(packet) V3DX(packet##_header)
#define mf_packet_length(packet) V3DX(packet##_length)
#define mf_packet_pack(packet) V3DX(packet##_pack)
#define mf_packet_struct(packet) V3DX(packet)

/* cl_emit() from Mesa: declare an unpacked struct, let the caller fill it in
 * the following block, then pack it into the CL. */
#define mf_cl_emit(cl, packet, name)                                                                         \
    for (struct mf_packet_struct(packet) name = {mf_packet_header(packet)}, *_loop_terminate = &name;        \
         __builtin_expect(_loop_terminate != NULL, 1); ({                                                    \
             uint8_t *_out = mf_cl_reserve((cl), mf_packet_length(packet));                                  \
             mf_packet_pack(packet)((cl), _out, &name);                                                      \
             _loop_terminate = NULL;                                                                         \
         }))

/* Pack a structure (no opcode) such as a shader record or texture state. */
#define mf_cl_emit_struct(cl, packet, name)                                                                  \
    for (struct mf_packet_struct(packet) name = {0}, *_loop_terminate = &name;                               \
         __builtin_expect(_loop_terminate != NULL, 1); ({                                                    \
             uint8_t *_out = mf_cl_reserve((cl), mf_packet_length(packet));                                  \
             mf_packet_pack(packet)((cl), _out, &name);                                                      \
             _loop_terminate = NULL;                                                                         \
         }))

static inline void mf_cl_align(struct mf_cl *cl, uint32_t alignment) {
    uint32_t off = mf_cl_offset(cl);
    uint32_t pad = (alignment - (off % alignment)) % alignment;
    if (pad) memset(mf_cl_reserve(cl, pad), 0, pad);
}

static inline void mf_cl_u32(struct mf_cl *cl, uint32_t v) {
    memcpy(mf_cl_reserve(cl, 4), &v, 4);
}

#endif
