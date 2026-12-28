/* mfcs.h - Metal compute pipelines from AIR on V3D 7.1 (CSD).
 *
 * A pipeline is created from a kernel's AIR bitcode (what Apple's Metal front
 * end hands out as -[_MTLFunction bitcodeData], including stitched kernels):
 * air2nir translates it once; a variant is compiled to QPU code per dispatch
 * shape (threadgroup size, texture formats, sampler states) and cached.
 *
 * Textures are accessed as raw memory (linear rows of 'pitch' bytes), the
 * same way the WindowServer back end (mfws) reads them: texture slot t is
 * SSBO MFCS_TEX_SSBO_BASE + t, and sampling, address modes, filtering and
 * format conversion are done in the shader. This works on IOSurface memory
 * imported into the GPU address space as-is (no copies, no tiling), so the
 * result is in the IOSurface when the job completes.
 *
 * mfcs_dispatch returns after the job finished and the BO caches were
 * synchronised, unless the caller lets it queue the job (see mfcs_bindings). */
#ifndef MFCS_H
#define MFCS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mf_backend_ops;
struct mf_air_constants;

#define MFCS_MAX_BUFFERS 31    /* Metal [[buffer(n)]] */
#define MFCS_MAX_TEXTURES 16   /* Metal [[texture(n)]] */
#define MFCS_MAX_SAMPLERS 16   /* Metal [[sampler(n)]] */
#define MFCS_MAX_LEVELS 15     /* mip levels of a texture (16384 x 16384) */
#define MFCS_MAX_TG_BUFFERS 31 /* Metal [[threadgroup(n)]] buffer arguments */
/* threadgroup memory a dispatch may use in all (the kernel's own + its [[threadgroup(n)]] buffers:
 * -[MTLDevice maxThreadgroupMemoryLength]); it lives in a GPU buffer, not on-chip */
#define MFCS_MAX_THREADGROUP_MEMORY 32768u

/* MTLSamplerAddressMode */
enum {
    MFCS_ADDR_CLAMP_EDGE = 0,
    MFCS_ADDR_MIRROR_CLAMP_EDGE = 1,
    MFCS_ADDR_REPEAT = 2,
    MFCS_ADDR_MIRROR_REPEAT = 3,
    MFCS_ADDR_CLAMP_ZERO = 4,
    MFCS_ADDR_CLAMP_BORDER = 5
};
/* MTLSamplerBorderColor */
enum { MFCS_BORDER_TRANSPARENT_BLACK = 0, MFCS_BORDER_OPAQUE_BLACK = 1, MFCS_BORDER_OPAQUE_WHITE = 2 };

struct mfcs_buffer {
    uint32_t handle;   /* kernel BO handle (0 = unbound) */
    uint32_t va;       /* GPU address of BO byte 0 */
    uint32_t offset;   /* byte offset of the binding in the BO */
    uint32_t size;     /* bytes from offset (0 = rest of the BO) */
    const void *bytes; /* setBytes: data copied into mfcs' own BO (handle ignored) */
    uint32_t bytes_len;
    uint64_t bytes_gen; /* monotonic generation bumped by rvSetBytes for arena reuse */
    /* the attributeStride: of the binding: the vertex stride where the pipeline's layout
    * for this buffer is MTLBufferLayoutStrideDynamic. 0 where none was given
    * (MTLAttributeStrideStatic): Apple's GPU then reads every vertex at the same place */
    uint32_t attr_stride;
    uint32_t surface_id; /* nonzero for IOSurface-backed storage */
    uint32_t alias;      /* its IOSurface in any process, 0: none. Textures of one can have several handles */
    uint8_t owned_bo;    /* direct allocation with one handle, no heap, mirror or import */
    /* a dispatch that uses no more than this many bytes from 'offset' on: cache maintenance is for those only.
     * 0: not known */
    uint32_t touch_bytes;
    /* what the CPU has written at 'offset' ('size' bytes), NULL: it may not be read. See fs_values */
    const void *contents;
};

struct mfcs_texture {
    uint32_t handle; /* 0 = unbound */
    uint32_t va;
    uint32_t offset; /* byte offset of pixel (0,0) in the BO */
    uint32_t width, height, pitch;
    uint32_t pixel_format; /* MTLPixelFormat */
    /* MTLTextureSwizzleChannels of the texture (red | green << 8 | blue << 16 | alpha << 24, each
    * MTLTextureSwizzle: 0 zero, 1 one, 2..5 red..alpha); 0 or MFCS_SWIZZLE_IDENTITY: none. Applied
    * to what reads and samples return (as Metal does, border colours included), never to writes
    * or to render pass attachments. */
    uint32_t swizzle;
    /* texture type (MFCS_TEX_*; 0 = 2D) and its images per mip level: the array length, 6 per cube,
    * the depth of a 3D texture at level 0 (halved per level); 0 or 1 = one. The images of a level
    * follow each other: image k of level l starts k * level_pitch[l] * (level height) bytes after
    * the level (level 0: offset / pitch / height) - as if the level were one image k times as tall.
    * MFCS_TEX_2D_MS: a 4x multisample texture in V3D's sample layout (struct mf_rt_target in
    * mfv3d.h): width / height are its pixels', its rows (pitch) twice as wide and twice as many. */
    uint8_t kind;
    uint32_t layers;
    /* mip levels 1..levels-1 (0 or 1: level 0 only), raster in the same BO: byte offset of
    * pixel (0,0) and bytes per row of each level; level 0 is offset/pitch above */
    uint32_t levels;
    uint32_t level_offset[MFCS_MAX_LEVELS], level_pitch[MFCS_MAX_LEVELS];
    /* Persistent UIF shadow cache key & GPU-to-GPU dirty tracking (0 = conservative default) */
    uint64_t gen;         /* content generation counter (0 = uncacheable) */
    uint8_t gpu_clean;    /* 1 = no CPU writes since last V3D write/sync (skip pre-sync) */
    uint8_t no_post_sync; /* 1 = caller won't read on CPU next (skip post-sync on write) */
    uint8_t owned_bo;     /* texture or view backed by one owned allocation */
    uint32_t surface_id;  /* includes views of imported storage */
    uint32_t alias;       /* as in struct mfcs_buffer */
};

#define MFCS_SWIZZLE_IDENTITY 0x05040302u
enum {
    MFCS_TEX_2D = 0,
    MFCS_TEX_1D = 1,
    MFCS_TEX_1D_ARRAY = 2,
    MFCS_TEX_2D_ARRAY = 3,
    MFCS_TEX_3D = 4,
    MFCS_TEX_CUBE = 5,
    MFCS_TEX_2D_MS = 6,
    MFCS_TEX_CUBE_ARRAY = 7 /* layers: 6 per cube */
};

struct mfcs_sampler {
    uint8_t valid;
    uint8_t min_linear, mag_linear;
    uint8_t addr_s, addr_t; /* MFCS_ADDR_* */
    uint8_t normalized;
    uint8_t border;  /* MFCS_BORDER_* */
    uint8_t mip;     /* MTLSamplerMipFilter: 0 not mipmapped, 1 nearest, 2 linear */
    uint8_t addr_r;  /* MFCS_ADDR_* of the third (3D) coordinate */
    uint8_t compare; /* MTLCompareFunction of sample_compare / gather_compare (0 never) */
    /* lodMinClamp / lodMaxClamp (the sampler's, or the encoder's lodMinClamp:lodMaxClamp:
    * override), applied when lod_clamp is 1 - else 0 .. no limit, Metal's default */
    uint8_t lod_clamp;
    uint8_t max_aniso; /* maxAnisotropy (0 or 1: none) */
    float lod_min, lod_max;
};

struct mfrp_ticket;
struct mfcs_bindings {
    struct mfcs_buffer buffers[MFCS_MAX_BUFFERS];
    struct mfcs_texture textures[MFCS_MAX_TEXTURES];
    struct mfcs_sampler samplers[MFCS_MAX_SAMPLERS];
    uint32_t imageblock_width, imageblock_height;     /* setImageblockWidth:height: (0 = tg/min) */
    uint32_t threadgroup_length[MFCS_MAX_TG_BUFFERS]; /* setThreadgroupMemoryLength:atIndex: (bytes) */
    /* With mfrp_set_async on: the dispatch's texture copies join the kernel queue and its job runs
     * behind them and every earlier job (CSD2), so the caller needs no barrier before it. The
     * dispatch still returns once its job is done. Ignored when passes are not ordered. */
    uint8_t queue_behind;
    /* With queue_behind: a dispatch that writes no buffers, and whose time is known to be short, may return
     * while its job is queued ('queued' is set then). It counts as a pass of this command buffer
     * (mfrp_finish), and mfrp_wait_resource and the others wait for it like for a pass. NULL: never. */
    struct mfrp_ticket *ticket;
    uint8_t queued;
};

struct mfcs_pipeline;

/* Attach to the user client the Metal plug-in opened (BO handles are shared). */
int mfcs_init(uint32_t conn);
/* Tests: any libmfv3d backend. */
int mfcs_init_backend(const struct mf_backend_ops *ops, void *backend);
/* Keep compiled shaders in 'dir' (mfcs_init() uses the process's Darwin user
 * cache directory). Returns 0 if the directory cannot be used. */
int mfcs_set_shader_cache_dir(const char *dir);

/* Translate kernel 'name' of an AIR module. NULL + message on failure. */
struct mfcs_pipeline *mfcs_pipeline_create(const void *bitcode, size_t size, const char *name,
                                           const struct mf_air_constants *constants, char *err,
                                           size_t err_size);
struct mfcs_pipeline *mfcs_pipeline_create_fc(const void *bitcode, size_t size, const char *name,
                                              const uint64_t fc_set[2], const uint32_t fc_val[128], char *err,
                                              size_t err_size);
/* Function constants as raw bytes per index (bit i of fc_set: index i has a value; fc_bytes[i]:
 * its little-endian bytes as MTLFunctionConstantValues holds them, vectors packed, zero padded). */
struct mfcs_pipeline *mfcs_pipeline_create_raw(const void *bitcode, size_t size, const char *name,
                                               const uint64_t fc_set[2], const uint8_t fc_bytes[128][16],
                                               char *err, size_t err_size);
void mfcs_pipeline_destroy(struct mfcs_pipeline *p);

/* Largest threadgroup the pipeline runs: 1024 when the kernel only uses
 * thread_position_in_grid (any threadgroup shape can be re-tiled into V3D
 * workgroups of <= 256), else 256 (V3D's workgroup limit). */
uint32_t mfcs_pipeline_most_threads(const struct mfcs_pipeline *p); /* the largest threadgroup that runs */
uint32_t mfcs_pipeline_max_threads(const struct mfcs_pipeline *p);
uint32_t mfcs_pipeline_static_shared(const struct mfcs_pipeline *p);
/* [[threadgroup(n)]] buffer arguments of the kernel (bit n), and the bytes argument n's type needs
 * (0: a pointer, any length) - the length bound with setThreadgroupMemoryLength:atIndex: is used,
 * at least that many bytes. */
uint32_t mfcs_pipeline_tg_buffer_mask(const struct mfcs_pipeline *p);
uint32_t mfcs_pipeline_tg_buffer_size(const struct mfcs_pipeline *p, unsigned n);
uint32_t mfcs_pipeline_imageblock_pixel_bytes(const struct mfcs_pipeline *p);
/* A tile function (implicit imageblock): the render targets it reads and writes, bound as
 * texture slot MF_AIR_TILE_RT_SLOT(n) = 15 - n; bindings' imageblock_width/height = the tile size,
 * one threadgroup per tile (threadgroup_position_in_grid x tile size = the tile's origin). */
uint32_t mfcs_pipeline_tile_rt_mask(const struct mfcs_pipeline *p);
#define MFCS_TILE_RT_SLOT(n) (15u - (n)) /* = air2nir.h MF_AIR_TILE_RT_SLOT */
uint32_t mfcs_pipeline_tex_write_mask(const struct mfcs_pipeline *p);
/* Texture slots (bit t = texture(t)) this pipeline must read at full precision: a sampled
 * format whose TMU result is not exact - RGB10A2 and the 16-bit float formats come back as fp16
 * values, filtered in fp16 - is read and filtered in the shader in fp32 instead (the path
 * written textures and 3D textures take). For results that feed further passes, such as the
 * built-in mip kernel (each level made from the one above). Call before the first dispatch. */
void mfcs_pipeline_set_exact_sampling(struct mfcs_pipeline *p, uint32_t tex_mask);

/* dispatchThreadgroups (grid = NULL) or dispatchThreads (grid = thread
 * count; threads past it do not run). Returns 0 and a message on failure. */
void mfcs_log_failure(const char *what); /* to the MFCS_LOG file */
int mfcs_dispatch(struct mfcs_pipeline *p, struct mfcs_bindings *bind, const uint32_t threadgroups[3],
                  const uint32_t threads_per_group[3], const uint32_t *grid, char *err, size_t err_size);

/* ------------------------------------------------------------------------ *
 * Render pipelines (mfrp): application vertex/fragment functions from AIR.
 *
 * A pipeline is created from the vertex and fragment functions' AIR (Apple's
 * front end has already specialised their function constants) and the
 * descriptor state; a variant is compiled per texture-format / sampler
 * combination and cached. Buffers are read as UBOs (TMU loads), textures as
 * raw memory like in compute kernels, render targets go through the tile
 * buffer (TLB) with framebuffer fetch, hardware blending and stencil.
 *
 * A pass records draws into one V3D render job and runs it (synchronously)
 * at mfrp_pass_end.
 * ------------------------------------------------------------------------ */
/* Ported from Pectin (github.com/Cosmo/pectin, 7423058c) by Cosmo; MIT license. */
#define MFRP_MAX_RTS 8
#define MFRP_MAX_ATTRS 16

struct mfrp_color_desc {
    uint32_t pixel_format;                                /* MTLPixelFormat, 0 = no attachment */
    uint8_t blend;                                        /* blendingEnabled */
    uint8_t src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a; /* MTLBlendFactor / MTLBlendOperation */
    uint8_t write_mask; /* MTLColorWriteMask (8 red, 4 green, 2 blue, 1 alpha) */
};

struct mfrp_vertex_attr {
    uint8_t format; /* MTLVertexFormat, 0 = unused */
    uint8_t buffer; /* buffer index */
    uint32_t offset;
};

/* mfrp_vertex_layout.stride of a MTLBufferLayoutStrideDynamic layout: each draw takes the
 * stride from the binding's attributeStride: (mfcs_buffer.attr_stride) */
#define MFRP_STRIDE_DYNAMIC 0xffffffffu

struct mfrp_vertex_layout {
    uint32_t stride;
    uint8_t step_function; /* MTLVertexStepFunction: 0 constant, 1 per vertex, 2 per instance */
    uint32_t step_rate;
};

/* A visible function the pipeline links statically (MTLLinkedFunctions
 * .functions / .privateFunctions): its MTLFunction name and AIR. Calls to it
 * are inlined (air2nir.h, struct mf_air_linked_function). */
struct mfrp_linked_function {
    const char *name;
    const void *bitcode;
    size_t size;
};
/* A kernel with the visible functions its pipeline links statically (MTLComputePipelineDescriptor
 * linkedFunctions .functions / .privateFunctions): each is linked into the module and inlined
 * into its callers, as for render pipelines. mfcs_pipeline_create is this with none. */
struct mfcs_pipeline *mfcs_pipeline_create_linked(const void *bitcode, size_t size, const char *name,
                                                  const struct mf_air_constants *constants,
                                                  const struct mfrp_linked_function *linked,
                                                  unsigned linked_count, char *err, size_t err_size);

/* Function constant values by index (bit i of set: index i has a value; bytes[i]: its
 * little-endian bytes as MTLFunctionConstantValues holds them, vectors packed, zero padded) -
 * mfcs_pipeline_create_raw's fc_set / fc_bytes, and what mf_air_resolve_constants produces. */
struct mfcs_constants {
    uint64_t set[2];
    uint8_t bytes[128][16];
};

struct mfrp_pipeline_desc {
    const void *vs_bitcode;
    size_t vs_size;
    const char *vs_name;
    /* NULL (fs_size 0): no fragment function - depth and stencil only, no colour written */
    const void *fs_bitcode;
    size_t fs_size;
    const char *fs_name;
    const struct mfrp_linked_function *vs_linked, *fs_linked; /* vertex/fragmentLinkedFunctions */
    unsigned vs_linked_count, fs_linked_count;
    struct mfrp_color_desc color[MFRP_MAX_RTS];
    uint32_t depth_format, stencil_format; /* MTLPixelFormat, 0 = none */
    uint32_t sample_count; /* rasterSampleCount: 1, or 4 for 4x multisampled passes (V3D has no other) */
    uint8_t alpha_to_coverage, alpha_to_one; /* alphaToCoverageEnabled, alphaToOneEnabled */
    /* rasterizationEnabled; 0: the vertex function runs for its stores, the fragment function is ignored */
    uint8_t rasterization_enabled;
    uint8_t has_vertex_desc;
    struct mfrp_vertex_attr attr[MFRP_MAX_ATTRS];
    struct mfrp_vertex_layout layout[MFCS_MAX_BUFFERS];
    /* function constants of the vertex / fragment function (NULL: none), for AIR that is not
    * specialised yet - QuartzCore's library functions as WindowServer specialises them (the
    * values resolved against the function's own declarations: air_stitch.h
    * mf_air_resolve_constants). Application functions come specialised from Apple's front end. */
    const struct mfcs_constants *vs_constants, *fs_constants;
    /* inputPrimitiveTopology (MTLPrimitiveTopologyClass: 0 unspecified, 1 point, 2 line, 3 triangle):
    * which variant to compile before the first draw (functions writing [[point_size]] or reading
    * [[point_coord]] are drawn as triangles too - QuartzCore's are) */
    uint8_t topology_class;
    /* translate the AIR on a compile thread instead of in mfrp_pipeline_create (WindowServer,
    * whose frame must not wait for it: QuartzCore's fixed_frag_lph_cpf takes seconds per
    * specialisation on the Pi). The pipeline is returned at once; mfrp_draw_ready answers 0 until
    * it is translated and its variant compiled, -1 with the reason if the AIR does not translate.
    * Pipelines made this way with the same description are one pipeline (translated and compiled
    * once). The bitcode must stay valid for the pipeline's lifetime (WindowServer's comes from the
    * mapped metallibs); linked functions are not taken. */
    uint8_t defer_translation;
};

struct mfrp_pipeline;
struct mfrp_pipeline *mfrp_pipeline_create(const struct mfrp_pipeline_desc *d, char *err, size_t err_size);
void mfrp_pipeline_destroy(struct mfrp_pipeline *p);
/* at most n compile threads for queued (background) translations and compiles; 0 = the
 * default (one per CPU, at most 4). MFRP_COMPILE_THREADS overrides. Threads already running are
 * not stopped: set it before the first pipeline. Each compile also uses up to two helper threads
 * (coordinate and vertex shader) at the compile thread's QoS. */
void mfrp_set_compile_threads(unsigned n);
/* Called after every compile of a render pipeline's shaders, on the thread that did it: when, what, how large,
 * how long, whether a draw waited for it, and the configuration in hex digits. NULL: no more. */
void mfrp_set_compile_note(void (*note)(const char *line));
/* drop every translation and compile still waiting in the background queue (not those
 * already running: at most one per compile thread finishes). Their pipelines stay usable: a later
 * mfrp_draw_ready queues them again, mfrp_draw translates / compiles on the spot. Returns how many
 * were dropped. */
unsigned mfrp_cancel_background(void);
/* 2z5, for tests and logs: AIR translations and variant compiles started so far, background jobs
 * (translations + compiles) waiting in the queue now, and compile threads started. */
void mfrp_debug_counts(uint64_t *translations, uint64_t *compiles, uint32_t *queued, uint32_t *threads);
/* 2z5, for tests: variants of p compiled (done) so far, and whether p is translated (1), not yet
 * (0) or failed to translate (-1). */
uint32_t mfrp_debug_pipeline_state(struct mfrp_pipeline *p, int *translated);

/* Depth32Float_Stencil8 allocation pitch in bytes, given sample dimensions. */
uint32_t mfrp_zs_pitch(uint32_t width, uint32_t height);
/* Stencil8 allocation pitch in bytes (the image is UIF S8), given sample dimensions. */
uint32_t mfrp_s8_pitch(uint32_t width, uint32_t height);
/* Copy the w x h samples at (x, y) of a width x height stencil image, UIF S8, to (load) or from
 * linear rows 'pitch' bytes apart. */
void mfrp_s8_move(void *image, uint32_t width, uint32_t height, uint32_t x, uint32_t y, uint32_t w,
                  uint32_t h, void *rows, uint32_t pitch, int load);
/* Select the depth plane of a native Depth32Float_Stencil8 shader binding. */
void mfcs_bind_depth_plane(struct mfcs_texture *tex);
/* The stencil plane of one, or a Stencil8 texture, for a shader to read: becomes format 261
 * (X32_Stencil8). False, and nothing changed, for arrays. */
int mfcs_bind_stencil_plane(struct mfcs_texture *tex);

struct mfrp_attachment {
    uint32_t pixel_format; /* MTLPixelFormat, 0 = no attachment */
    /* memory (handle 0 = none); in a 4x pass (mfrp_pass_desc.samples) a multisample texture in
    * V3D's sample layout (MFCS_TEX_2D_MS): width / height the pixels', pitch of rows twice as wide,
    * twice as many rows */
    uint32_t handle, va, offset, width, height, pitch;
    uint8_t load;  /* MTLLoadAction: 0 don't care, 1 load, 2 clear */
    uint8_t store; /* 0 = don't care, else the contents are kept (4x: the samples) */
    /* colour attachments of a 4x pass: the resolve texture (resolve_handle 0 = none; same pixel
    * format, the pass's pixel size) and whether the pass stores the resolve
    * (MultisampleResolve / StoreAndMultisampleResolve) */
    uint32_t resolve_handle, resolve_va, resolve_offset, resolve_pitch;
    uint32_t resolve_alias;
    uint8_t resolve;
    uint8_t resolve_gpu_clean, resolve_no_post_sync;
    double clear[4];      /* colour; depth in [0], stencil in [1] for the depth/stencil attachment */
    uint8_t gpu_clean;    /* 1 = no CPU writes since last V3D write/sync (skip pre-sync) */
    uint8_t no_post_sync; /* 1 = caller won't read on CPU next (skip post-sync) */
    uint32_t alias;       /* as in struct mfcs_buffer */
    /* colour attachments of a layered pass (mfrp_pass_desc.layers > 1): bytes from one slice to
    * the next (layer k of the pass at offset + k * layer_stride) */
    uint32_t layer_stride;
};

struct mfrp_pass_desc {
    struct mfrp_attachment color[MFRP_MAX_RTS];
    struct mfrp_attachment depth, stencil;
    uint32_t width, height;
    uint32_t samples; /* the attachments' sample count: 0 or 1, or 4 (4x tile buffer) */
    /* renderTargetArrayLength: 0 or 1, or the layers a vertex function's
    * [[render_target_array_index]] picks from (single-sampled; layers past it render to layer 0) */
    uint32_t layers;
};

struct mfrp_stage_bindings {
    struct mfcs_buffer buffers[MFCS_MAX_BUFFERS];
    struct mfcs_texture textures[MFCS_MAX_TEXTURES];
    struct mfcs_sampler samplers[MFCS_MAX_SAMPLERS];
    uint64_t tex_gen; /* bumped on texture binding changes for MFCS_PARAM_UBO reuse */
};

struct mfrp_stencil_face {
    uint8_t compare;                /* MTLCompareFunction */
    uint8_t fail, depth_fail, pass; /* MTLStencilOperation */
    uint8_t read_mask, write_mask;
};

struct mfrp_draw_state {
    struct mfrp_pipeline *pipeline;
    struct mfrp_stage_bindings vs, fs;
    double viewport[6]; /* originX, originY, width, height, znear, zfar */
    uint8_t has_scissor;
    uint32_t scissor[4];   /* x, y, width, height */
    uint8_t cull_mode;     /* MTLCullMode */
    uint8_t winding;       /* MTLWinding: 0 clockwise, 1 counter-clockwise */
    uint8_t depth_compare; /* MTLCompareFunction (7 = always) */
    uint8_t depth_write;
    uint8_t stencil_enabled;
    struct mfrp_stencil_face stencil_front, stencil_back;
    uint32_t stencil_ref_front, stencil_ref_back;
    uint8_t has_blend_color;
    float blend_color[4];
    float depth_bias, depth_slope;
    uint8_t depth_clamp;
    uint8_t fill_lines; /* MTLTriangleFillModeLines */
    /* setDepthBias:slopeScale:clamp:'s clamp: the offset is limited to [0, clamp] for a positive
    * clamp, [clamp, 0] for a negative one; 0 does not clamp */
    float depth_bias_clamp;
    /* setDepthTestMinBound:maxBound: a fragment is kept only where the depth already in the
    * depth attachment is in [min, max] (both inclusive; the incoming depth does not matter - as
    * this Mac's GPU does, dbt_capture). 0: no depth bounds test (the encoder never set bounds). */
    uint8_t depth_bounds;
    float depth_bounds_min, depth_bounds_max;
    uint32_t raster_fragment_mask; /* bit t: FS samples slot t directly from linear GPU storage */
    /* 1: a texture that is also a colour attachment of the pass is copied for the TMU before the
    * job, as other textures are, instead of being read from the target (mfrp_self_read_mask) */
    uint8_t copy_self_reads;
    /* the bytes at the binding of mfrp_pipeline_config's buffer, as the CPU wrote them (NULL: not
     * readable, or none), config_size of them */
    const void *config;
    uint32_t config_size;
    /* 1: a large fragment function may use a version of itself with the values that are 0 or 1 in this
     * draw's buffers compiled in. It draws the same. Until that version is ready the draw uses the
     * general one. Deferred pipelines only. A configuration (mfrp_pipeline_config) that 'config' does not
     * give is then taken from the buffer at its binding, if the CPU can read it. */
    uint8_t fs_values;
    /* 1: the buffers and textures in the pipeline's argument buffers are bound (mfrp_pipeline_indirect,
     * mfrp_pipeline_indirect_texture) */
    uint8_t indirect_bound;
};

struct mfrp_draw {
    uint8_t primitive;                   /* MTLPrimitiveType */
    uint32_t vertex_start, vertex_count; /* indexed: index start / count */
    uint32_t instance_count, base_instance;
    uint8_t indexed;
    uint8_t index_type;       /* MTLIndexType: 0 uint16, 1 uint32 */
    struct mfcs_buffer index; /* index buffer (handle/va/offset) */
    int32_t base_vertex;
};

struct mfrp_pass;
struct mfrp_pass *mfrp_pass_begin(const struct mfrp_pass_desc *d, char *err, size_t err_size);
/* Optional damage sink for an entire raster surface. Called under the compiler
 * lock before submission and at completion. Empty bounds invalidate prior contents. */
struct mfrp_output {
    uint32_t sid, handle, width, height, pitch;
    void (*mark)(uint32_t sid, uint32_t width, uint32_t height, uint32_t x0, uint32_t y0, uint32_t x1,
                 uint32_t y1);
};
void mfrp_track_output(struct mfrp_pass *pass, struct mfrp_output output);

/* Set on the owning encoder thread before drawing. The pass calls prepare(ctx)
 * synchronously before each intermediate job's texture copies and submit, with
 * the backend mutex held. The callback must not re-enter this backend. The
 * caller owns ctx through pass end/abort and prepares the final job itself. */
void mfrp_pass_set_prepare_split(struct mfrp_pass *pass, void (*prepare)(void *), void *ctx);
/* Called after WS mirrors are uploaded, immediately before pass end. Only narrows
 * the supertile range when verified positions or a scissor bound every draw. */
typedef const void *(*mfrp_ws_lookup)(void *ctx, uint32_t handle, uint32_t va, size_t *size);
void mfrp_ws_bound_draws(struct mfrp_pass *pass, mfrp_ws_lookup lookup, void *ctx);
int mfrp_draw(struct mfrp_pass *pass, const struct mfrp_draw_state *st, const struct mfrp_draw *dr, char *err,
              size_t err_size);
/* Bit t: fragment texture t is only read at the fragment's own pixel and is a colour attachment of the pass,
 * so mfrp_draw reads it from the target's memory (0 with copy_self_reads, before the pipeline
 * is translated, and for multisampled or layered passes). Callers that set raster_fragment_mask
 * before mfrp_draw_ready add these bits. */
uint32_t mfrp_self_read_mask(const struct mfrp_pass *pass, const struct mfrp_draw_state *st);
/* 1 when the pipeline's vertex or fragment function can store to memory. Valid after a successful
 * mfrp_draw with it (the pipeline is translated by then). */
int mfrp_pipeline_writes_memory(const struct mfrp_pipeline *p);
/* QuartzCore draws with one generic fragment shader while it specialises the one it wants, and tells
 * the generic one what to do in a small configuration buffer. That shader is 41,000 instructions on
 * the V3D and takes tens of seconds to compile on a Pi, inside the draw, because Core Animation
 * takes a pipeline that exists for one that is compiled. So a draw compiles it for the
 * configuration it has: the same shader with those bytes as constants. Returns the fragment buffer
 * slot of the configuration and its size (then mfrp_draw_state.config is wanted), or -1. */
int mfrp_pipeline_config(const struct mfrp_pipeline *p, uint32_t *size);
/* The i'th buffer the vertex (0) or fragment (1) function reaches through an argument buffer: the
 * pointer with [[id(id)]] in the argument buffer bound at 'buffer', to be bound at 'slot' for the draw
 * (then mfrp_draw_state.indirect_bound: a draw without it is refused). 0: there are no more. */
int mfrp_pipeline_indirect(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                           unsigned *buffer, unsigned *id);
/* The same for its textures: 'slot' is a texture number. */
int mfrp_pipeline_indirect_texture(const struct mfrp_pipeline *p, unsigned stage, unsigned i, unsigned *slot,
                                   unsigned *buffer, unsigned *id);
/* Whether the variant a draw with this state needs is compiled: 1 yes (mfrp_draw will not
 * compile or wait), 0 not yet (its compile is queued on the compile threads now if nobody had
 * started it), -1 it cannot be (err says why). For callers that must not block on a cold
 * compile. */
int mfrp_draw_ready(const struct mfrp_draw_state *st, char *err, size_t err_size);
/* What a draw with this state can read of the buffer bound at a vertex (stage 0) or fragment
 * (stage 1) slot, in bytes from the binding's offset, for callers that copy host memory into GPU
 * memory before the pass runs (WindowServer's mirrors). 0: not known yet (the pipeline is not
 * translated); any byte from the offset on may be read. 1: the reads are
 *   - as a shader argument: [0, arg_end). 0: none; UINT64_MAX: up to the end (a pointer
 *     argument; a reference argument carries its type's size, air.buffer_size)
 *   - by the vertex fetch ([[stage_in]], fetch_hi > fetch_lo): element k reads
 *     [k * stride + fetch_lo, k * stride + fetch_hi), k the vertex index (per_instance 0) or the
 *     instance index (per_instance 1; at most base instance + instance count - 1).
 *   - a pointer argument whose loads the translation bounds (ptr_bounded; arg_end stays
 *     UINT64_MAX for callers that do not use it): [0, ceil((ptr_c + ptr_v * V + ptr_i * I) /
 *     2^ptr_shift)), V at least every vertex index of the draw, I at least every instance index
 *     and the base instance, valid while ptr_c + ptr_v * V + ptr_i * I < 2^ptr_limit. */
struct mfrp_buffer_reads {
    uint64_t arg_end;
    uint32_t stride, fetch_lo, fetch_hi;
    uint8_t per_instance;
    uint64_t ptr_c, ptr_v, ptr_i;
    uint8_t ptr_shift, ptr_limit, ptr_bounded;
};
int mfrp_buffer_reads(const struct mfrp_draw_state *st, unsigned stage, unsigned slot,
                      struct mfrp_buffer_reads *r);
/* A translated fixed-position draw with no sampled textures or shader stores. */
int mfrp_can_join(struct mfrp_pipeline *pipeline);
/* A colour attachment's store action set while the pass is encoded (setColorStoreAction:atIndex:,
 * for MTLStoreActionUnknown): store the samples / the resolve. 0 and a message if the pass does
 * not have that attachment or it has no resolve texture. */
int mfrp_pass_set_color_store(struct mfrp_pass *pass, unsigned index, uint8_t store, uint8_t resolve,
                              char *err, size_t err_size);
/* Set the final action of an attachment reserved with MTLStoreActionUnknown. */
int mfrp_pass_set_zs_store(struct mfrp_pass *pass, uint8_t stencil, uint8_t store);
/* A render pass barrier (textureBarrier, memoryBarrier... after the fragment or tile stage):
 * what the pass's draws so far wrote is in memory before its next draws read it. V3D renders a
 * job's draws tile by tile from the tile buffer, so the job ends there (every colour target
 * stored, transient depth/stencil saved to scratch) and the pass goes on in a new job that
 * loads them - as when the draws do not fit one job. Nothing to do when nothing was drawn since.
 * 0 and a message if it fails. */
int mfrp_pass_barrier(struct mfrp_pass *pass, char *err, size_t err_size);
/* For tests: jobs of the pass ended by barriers so far. */
uint32_t mfrp_debug_pass_barriers(const struct mfrp_pass *pass);
/* A command buffer owns this ticket until completion or destruction.
 * A pass with CPU-visible side effects may still require an immediate wait. */
struct mfrp_ticket {
    uint32_t outstanding, failed;
    uint32_t queued; /* passes queued with it so far: the last pass ended queued if this moved */
    uint32_t held;   /* passes folded into a job of the desktop compositor (mfrp_set_fold), not yet run */
    uint32_t kept;   /* passes kept back for a later part (mfrp_pass_resume), not yet submitted */
};
void mfrp_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket);
void mfrp_flush_kept(struct mfrp_ticket *ticket);
int mfrp_finish(struct mfrp_ticket *ticket);
void mfrp_wait_resource(uint32_t handle);
/* The CPU reads or writes memory that stays allocated. As mfrp_wait_resource, but a pass that is kept back
 * (mfrp_pass_resume) stays so where it can: what it samples was copied once its copies are done, which this
 * waits for. With 'reads_stay' it also stays when its draws read the memory itself: its command buffer is not
 * committed, and what the CPU writes until then is what they are to see. */
void mfrp_wait_cpu(uint32_t handle, int reads_stay);
/* Whether a queued pass still uses the allocation (mfrp_wait_resource would wait). */
int mfrp_resource_busy(uint32_t handle);
/* The same for the bytes [lo, hi) of the allocation: passes known to read only other bytes of it
 * (mfrp_pass_note_range) do not count. */
int mfrp_range_busy(uint32_t handle, uint64_t lo, uint64_t hi);
void mfrp_wait_range(uint32_t handle, uint64_t lo, uint64_t hi);
/* The pass's draws since it began, or since it was resumed, read no bytes of the buffer outside
 * [lo, hi). Called once they are all recorded; a buffer without a note is read whole. */
void mfrp_pass_note_range(struct mfrp_pass *pass, uint32_t handle, uint64_t lo, uint64_t hi);

/* passmerge: an application draws a page by turns into a picture and into the tile it goes on, a
 * pass each, and every pass on a tile loads and stores all it touches. A finished pass is
 * therefore kept back, with its texture copies queued, while nothing depends on it. A pass that
 * loads the same target continues it (mfrp_pass_resume), and both become one job.
 *
 * It is submitted before anything that could tell the difference:
 *   - a pass that reads or writes its target, or writes memory its draws read. What only its
 *     texture copies read may be written: they are in the kernel's queue already;
 *   - a compute dispatch, a CPU access or the end of an allocation it uses, a barrier, and the
 *     end of its command buffer (mfrp_finish).
 * Only passes with one plain colour target qualify, without depth, samples, layers, counters,
 * shader stores or draws that read the target. */
enum { MFRP_MERGE_PASSES = 1, MFRP_MERGE_STORES = 2 };
void mfrp_set_merge(int flags);
/* A kept pass of this ticket on the same target that 'desc' can go on in, or NULL
 * (mfrp_pass_begin then). Its prepare_split callback has to be set again. */
struct mfrp_pass *mfrp_pass_resume(const struct mfrp_pass_desc *desc, const struct mfrp_ticket *ticket);
enum mfrp_run_reason {                  /* what a kept pass was submitted for */
                       MFRP_RUN_FINISH, /* its command buffer ended, or waits */
                       MFRP_RUN_READ,   /* a pass reads its target */
                       MFRP_RUN_WRITE,  /* a pass writes its target, or what its draws read */
                       MFRP_RUN_CPU,    /* the CPU, or the end of the allocation */
                       MFRP_RUN_COMPUTE,
                       MFRP_RUN_BARRIER,
                       MFRP_RUN_SPLIT, /* another pass ran as several jobs */
                       MFRP_RUN_FULL, /* too many draws, buffers or copies for another part, or too many kept passes */
                       MFRP_RUN_MEMORY,
                       MFRP_RUN_REASONS
};
enum mfrp_alone_reason { /* why a pass was not kept */
                         MFRP_ALONE_OFF,
                         MFRP_ALONE_SYNC,    /* its caller waits for it */
                         MFRP_ALONE_TARGETS, /* several targets, depth, samples, layers, a resolve or no store */
                         MFRP_ALONE_WRITES,  /* its shaders write memory */
                         MFRP_ALONE_SELF,    /* it reads its target */
                         MFRP_ALONE_COUNTED, /* it counts samples */
                         MFRP_ALONE_SPLIT,   /* it ran as several jobs, or failed */
                         MFRP_ALONE_MIPS,    /* its target is a level of a mipmapped texture */
                         MFRP_ALONE_FORMAT, /* storing and loading its target would round (sRGB, 10 bits, missing channels) */
                         MFRP_ALONE_REASONS
};
struct mfrp_merge_stats {
    uint64_t passes, kept, joined; /* ended, kept back, and those that continued a kept one */
    uint64_t fresh, missed;        /* begun without loading the target; loading one that was not kept */
    uint64_t copies, copies_saved; /* texture copies made, and written by the pass itself */
    uint64_t jobs, px, px_loaded, compute; /* render jobs, their pixels and those loaded; dispatches */
    uint64_t run[MFRP_RUN_REASONS], alone[MFRP_ALONE_REASONS];
};
void mfrp_merge_stats(struct mfrp_merge_stats *out);
const char *mfrp_run_reason_name(unsigned reason);
const char *mfrp_alone_reason_name(unsigned reason);

/* GPU-ordered passes (off by default): texture copies for sampling are queued
 * behind the jobs that write their sources instead of running at once after a
 * wait, and a pass is queued behind earlier passes on the same resources
 * without a wait when the kernel does its cache maintenance. CPU access
 * (mfrp_wait_resource, mfrp_finish) still waits. 2: so are the passes that become
 * part of the compositor's jobs (mfrp_set_fold). */
void mfrp_set_async(int on);
/* How many submitted passes may wait to be retired (3 by default, at most RP_MAX_QUEUED). */
void mfrp_set_depth(unsigned n);
/* Cross from tracked desktop passes to an engine without resource bindings. */
void mfrp_desktop_barrier(void);
/* airfold: the desktop compositor (mfws.h) takes a pass on its target into its own open job. The pass
 * then keeps its memory until that job has run, and stays in order with the compositor's draws:
 *   before  ahead of a pass's texture copies: what the pass uses is written or queued (mfws_flush_air)
 *   fold    the pass's draws go into the open job (mfws_fold); 0: it runs as its own job, behind it
 *   finish  runs that job if it has not run yet; 0 if it failed (mfws_fold_finish)
 *   flush   runs everything the compositor has queued
 * They are called with the back end locked and must not call it. */
struct mfws_use;
struct mf_job;
struct mfrp_fold_ops {
    void (*before)(const struct mfws_use *target, const struct mfws_use *uses, unsigned n, int how);
    uint64_t (*fold)(const struct mf_job *job, const struct mfws_use *uses, unsigned n);
    int (*finish)(uint64_t id);
    void (*flush)(void);
};
void mfrp_set_fold(const struct mfrp_fold_ops *ops);
/* mfrp_desktop_barrier and mfrp_wait_resource for the compositor itself, whose draws are in order with
 * the folded passes: only for the passes that run as their own jobs */
void mfrp_draw_barrier(void);
void mfrp_wait_draw(uint32_t handle);
/* A pass's job is binned for the part of a large target it draws to (airwin; off by default). */
void mfrp_set_bin_window(int on);
/* CPU cache maintenance, on by default: "ranges" for the bytes a copy uses instead of the whole buffers; "reads" none
 * after a job for the buffers it cannot write. */
void mfcs_set_cleaning(int ranges, int reads);
/* For the plug-in's own copies ('app' 0) and didModifyRange: (1): the lines with 'bytes' bytes at GPU address 'va',
 * 0 bytes: all of the buffer. */
void mfcs_clean(uint32_t conn, uint32_t handle, uint32_t va, uint32_t bytes, int app);
/* For a job that will be queued behind the passes in flight and uses the allocation 'handle'
 * (or any import of IOSurface 'sid'): the kernel runs it after them, so this waits only where
 * cache maintenance could race them - the job syncs the BO from user space before it is queued
 * ('presync'), or a pass still owes the BO its post-job sync. */
void mfrp_wait_queued_access(uint32_t handle, uint32_t sid, int presync);
/* Another user of the kernel queue (WindowServer's compositor, mfws_wait_queued) is asked to
 * retire its queued jobs before a synchronous mfrp job (next == NULL), which overtakes the
 * queue, and before a queued one that syncs caches from user space. Called with mfrp's lock
 * held: 'fn' must not call back into mfrp. NULL: no such user. */
struct mf_submit_cl;
void mfrp_set_foreign_wait(void (*fn)(const struct mf_submit_cl *next));
/* Out of GPU memory: retire finished passes and free this process's cached GPU memory (shadow
 * copies, pooled upload / scratch buffers, idle job pools) so a refused allocation can be retried.
 * Skips (0) when the lock is held; 1 if anything was given back. */
int mfrp_reclaim(void);
/* reclaims so far and the pooled bytes they gave back */
void mfrp_reclaim_stats(uint64_t *reclaims, uint64_t *bytes);
/* Finish encoding. A queued pass owns all its scratch until retirement. */
int mfrp_pass_end(struct mfrp_pass *pass, uint64_t *gpu_us, char *err, size_t err_size);
/* As above, for a single image of a private 2D mip chain. The caller publishes
 * next_gen on the root texture only if the pass succeeds. */
int mfrp_pass_end_mip(struct mfrp_pass *pass, const struct mfcs_texture *root, uint64_t next_gen,
                      uint64_t *gpu_us, char *err, size_t err_size);
/* Occlusion counting: the samples of the pass's next draws that pass depth and stencil count for
 * 'entry' (0, 1, ...; MFRP_NOT_COUNTED: for none, as when the pass begins). An entry can be taken up
 * again. 0 when out of memory. */
#define MFRP_NOT_COUNTED UINT32_MAX
int mfrp_pass_count(struct mfrp_pass *pass, uint32_t entry);
/* Where mfrp_pass_end puts the counts of entries 0 to n - 1, if it succeeds. A pass that counts is
 * never queued: the counts are there when mfrp_pass_end returns. */
void mfrp_pass_counts(struct mfrp_pass *pass, uint64_t *counts, uint32_t n);
/* Drop a pass without running it. */
void mfrp_pass_abort(struct mfrp_pass *pass);
/* For tests: the vertex stride the last mfrp_draw put in its first vertex buffer's
 * attribute records. */
uint32_t mfrp_debug_last_vb_stride(void);

/* Evict any cached UIF shadow copies referencing 'handle' (call before freeing a BO
 * or when external writes modify a BO whose generation isn't updated). */
void mfcs_invalidate_bo(uint32_t handle);
/* The CPU wrote to this IOSurface: every texture of it makes a new copy before it is sampled again. */
void mfcs_surface_written(uint32_t surface);

/* Per-frame phase timing snapshot (accumulated since the previous mfcs_perf_take). */
struct mfcs_perf_frame {
    uint64_t csd_us;
    uint32_t csd_count;
    uint64_t csd_top_us;
    char csd_top_name[64];

    uint64_t shadow_tfu_us;
    uint32_t shadow_hits;
    uint32_t shadow_misses;

    uint64_t mfrp_us;
    uint32_t mfrp_passes;

    uint64_t mfws_us;
    uint32_t mfws_flushes;

    uint64_t sync_us;
    uint64_t sync_bytes;
    uint64_t sync_skipped_bytes;
    uint32_t sync_calls;
    uint32_t sync_skipped;
};

void mfcs_perf_take(struct mfcs_perf_frame *out);
void mfcs_perf_scanout(uint64_t acquire_ns, int slot, int fresh, int full, int fused, int same_source,
                       int other_slot, int lost, int remapped);
void mfcs_perf_add_sync(uint64_t ns, uint64_t synced_bytes, uint64_t skipped_bytes, uint32_t calls,
                        uint32_t skipped);

#ifdef __cplusplus
}
#endif

#endif
