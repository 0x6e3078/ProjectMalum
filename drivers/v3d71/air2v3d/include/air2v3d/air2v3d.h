/*
 * air2v3d.h — Clean-Room Apple Metal AIR -> Mesa NIR -> Broadcom VideoCore VII (V3D 7.1.7) Compiler
 *
 * Part of Project Malum (macOS 27 on Raspberry Pi 5, BCM2712).
 * Targets VideoCore VII V3D 7.1.7 (12 QPUs, unified 64-entry register file, 16-wide SIMD).
 */
#ifndef AIR2V3D_AIR2V3D_H
#define AIR2V3D_AIR2V3D_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AIR2V3D_ABI_VERSION 1u

typedef enum Air2V3DStatus {
    AIR2V3D_OK = 0,
    AIR2V3D_ERR_INVALID_ARG = 1,
    AIR2V3D_ERR_PARSE_FAILED = 2,
    AIR2V3D_ERR_ENTRY_NOT_FOUND = 3,
    AIR2V3D_ERR_UNSUPPORTED_IR = 4,
    AIR2V3D_ERR_NIR_VALIDATION = 5,
    AIR2V3D_ERR_V3D_COMPILE = 6,
    AIR2V3D_ERR_OUT_OF_MEMORY = 7,
} Air2V3DStatus;

typedef enum Air2V3DStage {
    AIR2V3D_STAGE_AUTO = 0,
    AIR2V3D_STAGE_VERTEX = 1,
    AIR2V3D_STAGE_FRAGMENT = 2,
    AIR2V3D_STAGE_COMPUTE = 3,
} Air2V3DStage;

typedef enum Air2V3DBindingKind {
    AIR2V3D_BIND_BUFFER_CONSTANT = 1, /* Metal addrspace(2) -> UBO */
    AIR2V3D_BIND_BUFFER_DEVICE = 2,   /* Metal addrspace(1) -> SSBO */
    AIR2V3D_BIND_TEXTURE_2D = 3,      /* Metal texture2d -> V3D TMU */
    AIR2V3D_BIND_SAMPLER = 4,         /* Metal sampler -> V3D sampler state */
    AIR2V3D_BIND_STAGE_IN = 5,        /* Vertex attribute / fragment varying */
    AIR2V3D_BIND_STAGE_OUT = 6,       /* Vertex output / render target */
} Air2V3DBindingKind;

typedef struct Air2V3DBinding {
    Air2V3DBindingKind kind;
    uint32_t metal_index; /* [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] / [[color(n)]] */
    uint32_t v3d_slot;    /* Mapped V3D UBO / SSBO / TMU / varying slot */
    uint32_t components;  /* 1..4 */
    char name[64];
} Air2V3DBinding;

typedef struct Air2V3DUniformEntry {
    uint32_t contents; /* Mesa enum quniform_contents */
    uint32_t data;     /* Uniform payload word (constant value or binding offset) */
} Air2V3DUniformEntry;

typedef struct Air2V3DDeviceTarget {
    uint8_t ver;        /* 71 for Raspberry Pi 5 VideoCore VII (V3D 7.1) */
    uint8_t rev;        /* 7 for BCM2712 C1/D0 (V3D 7.1.7) */
    uint8_t compat_rev; /* 7 */
    uint8_t qpu_count;  /* 12 QPUs (3 slices x 4 QPUs) */
    uint32_t page_size; /* 16384 for macOS ARM64 16 KiB pages */
} Air2V3DDeviceTarget;

typedef struct Air2V3DFunctionConstant {
    uint32_t index;   /* Metal [[function_constant(index)]] */
    const void *data; /* Pointer to constant bytes (bool/int/float) */
    size_t size;      /* Byte size (1, 2, 4, or 8) */
} Air2V3DFunctionConstant;

typedef struct Air2V3DCompileOptions {
    Air2V3DStage stage;                                /* AIR2V3D_STAGE_AUTO detects from !air.* metadata */
    const char *entry_name;                            /* NULL selects first matching entry point */
    uint32_t workgroup_size[3];                        /* Compute local workgroup size (0 = default 16x1x1) */
    uint8_t color_rt_mask;                             /* Fragment RT bitmask (default 0x1 = RT0) */
    bool swap_color_rb;                                /* BGRA8Unorm -> RGBA swap */
    bool f32_color_rt;                                 /* Float32 render target */
    bool emit_disassembly;                             /* Populate program->disassembly */
    bool emit_nir_text;                                /* Populate program->nir_text */
    const Air2V3DFunctionConstant *function_constants; /* Optional Metal function constants */
    uint32_t function_constant_count;
} Air2V3DCompileOptions;

typedef struct Air2V3DProgram {
    Air2V3DStage stage;
    char entry_name[128];

    /* Broadcom V3D 7.1.7 QPU binary instructions (64-bit words, includes V3D_QPU_PREFETCH_PAD) */
    uint64_t *qpu_code;
    uint32_t qpu_inst_count;
    uint32_t qpu_code_bytes;

    /* V3D hardware shader state parameters (for Shader State Record / CSD) */
    uint8_t threads;     /* 1, 2, or 4 QPU hardware threads */
    bool single_seg;     /* Dispatch in after-final-THRSW state */
    bool tmu_dirty_rcl;  /* Shader wrote memory via TMU */
    uint32_t spill_size; /* Per-thread spill BO requirement (bytes) */
    uint32_t tmu_count;  /* TMU operations scheduled */
    uint32_t num_inputs; /* Fragment varying inputs / vertex attributes */

    /* V3D uniform stream specification */
    Air2V3DUniformEntry *uniforms;
    uint32_t uniform_count;

    /* Metal <-> V3D resource binding reflection table */
    Air2V3DBinding *bindings;
    uint32_t binding_count;

    /* Optional diagnostics (NULL unless requested in Air2V3DCompileOptions) */
    char *disassembly;
    char *nir_text;
} Air2V3DProgram;

typedef struct Air2V3DContext Air2V3DContext;

/* Returns default Raspberry Pi 5 (BCM2712) VideoCore VII V3D 7.1.7 target descriptor. */
Air2V3DDeviceTarget air2v3d_default_pi5_target(void);

/* Returns default compile options (auto stage, RT0 enabled, BGRA=false). */
Air2V3DCompileOptions air2v3d_default_options(void);

/* Lifecycle */
Air2V3DContext *air2v3d_context_create(const Air2V3DDeviceTarget *target);
void air2v3d_context_destroy(Air2V3DContext *ctx);

/* Compile Apple Metal AIR bitcode, LLVM IR text (.ll), or .metallib container bytes
 * directly into Broadcom VideoCore VII V3D 7.1.7 QPU binary code. */
Air2V3DStatus air2v3d_compile(Air2V3DContext *ctx, const void *air_bytes, size_t air_size,
                              const Air2V3DCompileOptions *opts, Air2V3DProgram **out_program, char *err_buf,
                              size_t err_buf_size);

void air2v3d_program_destroy(Air2V3DProgram *program);

const char *air2v3d_status_string(Air2V3DStatus status);

#ifdef __cplusplus
}
#endif

#endif /* AIR2V3D_AIR2V3D_H */
