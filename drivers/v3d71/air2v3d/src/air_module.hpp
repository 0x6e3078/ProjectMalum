#pragma once

#include "air2v3d/air2v3d.h"

#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace air2v3d {

enum class ArgSemantic {
    Unknown,
    StageIn,
    VertexId,
    InstanceId,
    Position,
    FrontFacing,
    SampleId,
    ThreadPosInGrid,
    ThreadPosInThreadgroup,
    ThreadgroupPosInGrid,
    ThreadIndexInThreadgroup,
    BufferConstant,
    BufferDevice,
    Texture2D,
    Sampler,
};

struct AirParamBinding {
    uint32_t arg_index = 0;
    ArgSemantic semantic = ArgSemantic::Unknown;
    uint32_t metal_index = 0; /* [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] / [[attribute(n)]] */
    uint32_t location = 0;    /* Varying/attribute location */
    uint32_t components = 4;
    std::string name;
};

struct AirOutputBinding {
    bool is_position = false;
    bool is_point_size = false;
    bool is_render_target = false;
    bool is_depth = false;
    uint32_t index = 0; /* [[color(n)]] or varying index */
    uint32_t location = 0;
    uint32_t components = 4;
    std::string name;
};

struct AirEntryPoint {
    Air2V3DStage stage = AIR2V3D_STAGE_AUTO;
    llvm::Function *function = nullptr;
    std::string name;
    std::vector<AirParamBinding> params;
    std::vector<AirOutputBinding> outputs;
};

struct ParsedAirModule {
    std::unique_ptr<llvm::LLVMContext> llvm_ctx;
    std::unique_ptr<llvm::Module> module;
    std::vector<AirEntryPoint> entries;
};

/* Parse LLVM bitcode, LLVM IR text (.ll), or an Apple .metallib ("MTLB") container
 * and extract Apple Metal AIR entry points and binding metadata. */
Air2V3DStatus parse_air_module(const void *bytes, size_t size, const char *requested_name,
                               ParsedAirModule &out, std::string &error_out);

/* Specialize Metal function constants (air.fc_init / air.static_init), inline internal
 * helper functions reachable from entry.function, and run LLVM cleanup passes. */
void specialize_air_module(llvm::Module &mod, llvm::Function &entry_fn, const Air2V3DCompileOptions &opts);

/* Select an entry point matching the requested stage and optional function name. */
const AirEntryPoint *select_entry_point(const ParsedAirModule &parsed, Air2V3DStage requested_stage,
                                        const char *requested_name);

} // namespace air2v3d
