/* air2nir.h - prototype translator from Apple AIR (the LLVM bitcode inside
 * .metallib archives) to Mesa NIR, for the V3D back end.
 *
 * Scope (prototype): vertex and fragment functions, specialised for a set of
 * function-constant values; arbitrary reducible control flow (structurised
 * by nir_lower_goto_ifs); constant-address-space buffers become
 * UBOs (NIR load_ubo index = Metal [[buffer(n)]] slot), textures/samplers
 * keep their Metal slots, varyings are matched between stages by their AIR
 * name (e.g. "generated(3texDv2_f)") through a shared mf_air_varyings table.
 * Everything else fails with a precise reason, which the coverage survey
 * (tests/graphics/test_air2nir.c) aggregates over whole system metallibs. */
#ifndef AIR2NIR_H
#define AIR2NIR_H

#include <stddef.h>
#include <stdint.h>

#include "mfv3d.h"

struct nir_shader;

#define MF_AIR_MAX_VARYINGS 32
#define MF_AIR_INLINE_SAMPLER_BASE 16 /* Metal allows 16 argument samplers */
#define MF_AIR_MAX_INLINE_SAMPLERS 8  /* distinct constexpr samplers per function */
#define MF_AIR_IB_PARAM_UBO 31        /* UBO slot holding runtime uvec2 imageblock size */
#define MF_AIR_IB_PARAM_OFF 272       /* byte offset of uvec2(ib_w, ib_h) in MF_AIR_IB_PARAM_UBO */
/* Threadgroup buffer arguments ([[threadgroup(n)]], AIR address space 3): their lengths come from
 * setThreadgroupMemoryLength:atIndex: at dispatch time, so their shared-memory offsets are not
 * known when the AIR is translated. Each argument's offset is read as one 32-bit word at
 * MF_AIR_TG_PARAM_OFF + 4 n of MF_AIR_IB_PARAM_UBO; the compute back end (mfcs) replaces those
 * loads with the offsets of the variant it compiles for the lengths bound (after all of the
 * kernel's own threadgroup memory), and sizes the workgroup's shared memory to match. */
#define MF_AIR_TG_PARAM_OFF 4384
#define MF_AIR_MAX_TG_BUFFERS 31
/* The dispatch's size in MF_AIR_IB_PARAM_UBO: uvec3 [[threads_per_grid]] (any size with dispatchThreads:,
 * else threadgroups x threadgroup size), and uvec3 [[threads_per_threadgroup]], which is smaller in the
 * last group of a row of an uneven grid. The grid is a real word of the block; mfcs replaces loads of the
 * threadgroup's size, which has no memory behind it. */
#define MF_AIR_GRID_PARAM_OFF 0
#define MF_AIR_GROUP_PARAM_OFF 4512
/* A tile function's implicit imageblock (TBDR tile memory: the render pass's colour attachments)
 * on V3D, which has no programmable tile memory: render target n is read and written in memory as
 * texture slot MF_AIR_TILE_RT_SLOT(n), at the threadgroup's tile (threadgroup_position_in_grid x
 * the tile size, MF_AIR_IB_PARAM) plus the imageblock coordinate. The caller binds the
 * attachments there and runs one threadgroup per tile after the draws before it have landed. */
#define MF_AIR_TILE_MAX_RTS 8
#define MF_AIR_TILE_RT_SLOT(rt) (15u - (rt))

/* Metal function constants ([[function_constant(i)]]), i.e. the values a
 * client passes in MTLFunctionConstantValues. Unset constants are treated as
 * "not defined": bools read as false, other scalars as 0, and arguments
 * predicated on an undefined constant are dropped. */
#define MF_AIR_MAX_FUNCTION_CONSTANTS 128
#define MF_AIR_FC_BYTES 16
struct mf_air_constants {
    uint64_t set[MF_AIR_MAX_FUNCTION_CONSTANTS / 64]; /* bit i: index i has a value */
    /* raw little-endian bytes as MTLFunctionConstantValues holds them:
    * bool = 1 byte 0/1, (u)char/short/int/long, half/float bits, vectors packed */
    uint8_t value[MF_AIR_MAX_FUNCTION_CONSTANTS][MF_AIR_FC_BYTES];
};

static inline void mf_air_constant_set(struct mf_air_constants *c, unsigned idx, const void *bytes,
                                       unsigned size) {
    if (idx >= MF_AIR_MAX_FUNCTION_CONSTANTS) return;
    c->set[idx / 64] |= 1ull << (idx % 64);
    const unsigned char *b = (const unsigned char *)bytes;
    for (unsigned i = 0; i < MF_AIR_FC_BYTES; i++)
        c->value[idx][i] = i < size ? b[i] : 0;
}
static inline int mf_air_constant_is_set(const struct mf_air_constants *c, unsigned idx) {
    return c && idx < MF_AIR_MAX_FUNCTION_CONSTANTS && (c->set[idx / 64] >> (idx % 64) & 1);
}

enum {
    MF_AIR_TEX_2D = 0,
    MF_AIR_TEX_1D = 1,
    MF_AIR_TEX_1D_ARRAY = 2,
    MF_AIR_TEX_CUBE = 3,
    MF_AIR_TEX_2D_ARRAY = 4,
    MF_AIR_TEX_3D = 5,
    MF_AIR_TEX_CUBE_ARRAY = 6,
    MF_AIR_TEX_2D_DEPTH = 7,
    MF_AIR_TEX_2D_ARRAY_DEPTH = 8,
    MF_AIR_TEX_CUBE_DEPTH = 9,
    MF_AIR_TEX_2D_MS = 10,            /* texture2d_ms: read(coord, sample) -> nir_texop_txf_ms */
    MF_AIR_TEX_2D_MS_DEPTH = 11,      /* depth2d_ms */
    MF_AIR_TEX_CUBE_ARRAY_DEPTH = 12, /* depthcube_array */
    MF_AIR_TEX_BUFFER = 13,           /* texture_buffer: a linear 2D texture, 4096 texels a row */
};

struct mf_air_varyings {
    /* in: the buffer numbers the vertex descriptor fetches from. What a vertex function reads through
     * argument buffers gets other ones (struct mf_air_indirect). */
    uint32_t vertex_buffers;
    uint32_t count;
    char names[MF_AIR_MAX_VARYINGS][128];
};

/* The argument type through which QuartzCore's unspecialised ("generic") fragment shader learns, for
 * each draw, what its specialised versions have compiled in: small enumerations and flags, each
 * read once at a constant offset. */
#define MF_AIR_CONFIG_TYPE "CA::OGL::Metal::FragmentShaderConfig"

/* A buffer a vertex or fragment function reaches through an argument buffer: the pointer with
 * [[id(id)]] in the argument buffer at [[buffer(buffer)]]. V3D binds buffers by number, so the
 * translated function reads it as buffer 'slot', a number the function does not use itself; whoever
 * draws binds there what the argument buffer points to. Textures the same way, with texture numbers. */
#define MF_AIR_MAX_INDIRECT 16
struct mf_air_indirect {
    uint8_t slot, buffer;
    uint16_t id;
};

struct mf_air_info {
    int stage;                  /* MESA_SHADER_VERTEX / _FRAGMENT */
    uint32_t vertex_input_mask; /* by [[attribute(n)]] */
    uint8_t vertex_input_components[16];
    uint32_t buffer_mask; /* constant buffers, by [[buffer(n)]] */
    uint32_t buffer_size[31];
    uint32_t texture_mask;
    uint32_t sampler_mask;
    uint32_t render_target_mask;
    /* Metal constexpr samplers (@__air_sampler_state globals): bound at
    * sampler slot MF_AIR_INLINE_SAMPLER_BASE + i; 'bits' is AIR's packed
    * descriptor, still to be decoded into a V3D sampler state. */
    uint32_t inline_sampler_count;
    uint64_t inline_sampler_bits[MF_AIR_MAX_INLINE_SAMPLERS];
    uint32_t instructions; /* LLVM instructions translated */
    uint32_t blocks;       /* basic blocks (0 = straight-line) */
    uint32_t phis;         /* LLVM phis lowered through temporaries */
    uint64_t function_constants[MF_AIR_MAX_FUNCTION_CONSTANTS / 64]; /* indices the module declares */
    uint32_t fb_fetch_mask;          /* [[color(n)]] inputs: render targets read via the TLB */
    uint8_t texture_dim[16];         /* per texture slot: MF_AIR_TEX_* */
    uint32_t imageblock_pixel_bytes; /* compute explicit imageblock bytes per pixel (0 = none) */
    uint32_t imageblock_shared_base; /* shared-memory byte offset where the imageblock starts */
    uint32_t imageblock_min_w;       /* max constant imageblock slice width seen in AIR (0 = wg) */
    uint32_t imageblock_min_h;       /* max constant imageblock slice height seen in AIR (0 = wg) */
    uint32_t tile_rt_mask;           /* tile function: render targets of its implicit imageblock */
    uint32_t tg_buffer_mask;         /* [[threadgroup(n)]] buffer arguments (MF_AIR_TG_PARAM_OFF) */
    uint32_t tg_buffer_size[MF_AIR_MAX_TG_BUFFERS]; /* bytes its type needs (air.buffer_size; 0 = any) */
    /* [[render_target_array_index]] (2r2): a vertex function's output (VARYING_SLOT_LAYER: the
    * layer of a layered render pass; V3D takes it from a geometry shader, mfv3d adds one), a
    * fragment function's input (flat, the primitive's layer) */
    bool writes_layer, reads_layer;
    /* vertex: writes [[point_size]]; fragment: reads [[point_coord]] (2t) */
    bool writes_point_size, reads_point_coord;
    /* fragment: 1 + the [[buffer(n)]] of QuartzCore's shader configuration (MF_AIR_CONFIG_TYPE),
     * 0: none. Its size is buffer_size[n]. */
    uint8_t config_buffer;
    bool writes_stencil;     /* fragment: has a [[stencil]] output (FRAG_RESULT_STENCIL) */
    uint32_t vs_output_mask; /* vertex function without a result: the device buffers it may write */
    uint8_t indirect_count;  /* argument buffer entries read (vertex, fragment) */
    struct mf_air_indirect indirect[MF_AIR_MAX_INDIRECT];
    uint8_t indirect_texture_count;
    struct mf_air_indirect indirect_texture[MF_AIR_MAX_INDIRECT];
};

/* Translate function 'name' of one AIR bitcode module. Returns NULL and a
 * message in 'err' when the function uses something the prototype does not
 * handle yet. */
struct nir_shader *mf_air_to_nir(struct mf_device *dev, const void *bitcode, size_t size, const char *name,
                                 const struct mf_air_constants *constants, struct mf_air_varyings *varyings,
                                 struct mf_air_info *info, char *err, size_t err_size);

/* A visible function a pipeline links statically (MTLLinkedFunctions
 * .functions / .privateFunctions): a call to an extern [[visible]] function
 * is a call to the declaration '<name>.MTL_VISIBLE_FN_REF', and the module's
 * !air.visible_function_references entry names the function it stands for.
 * 'name' is the MTLFunction's name (a specialized function carries its
 * specializedName); 'bitcode' is its AIR module. V3D has no indirect calls:
 * each referenced function is linked into the module and inlined into its
 * callers. Calls through function pointers or visible function tables, and
 * references the pipeline does not supply, fail translation with a reason. */
struct mf_air_linked_function {
    const char *name;
    const void *bitcode;
    size_t size;
};

struct nir_shader *mf_air_to_nir_linked(struct mf_device *dev, const void *bitcode, size_t size,
                                        const char *name, const struct mf_air_constants *constants,
                                        const struct mf_air_linked_function *linked, unsigned linked_count,
                                        struct mf_air_varyings *varyings, struct mf_air_info *info, char *err,
                                        size_t err_size);

#endif
