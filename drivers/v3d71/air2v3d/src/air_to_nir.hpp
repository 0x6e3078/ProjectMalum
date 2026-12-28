#pragma once

#include "air2v3d/air2v3d.h"
#include "air_module.hpp"

#include <string>
#include <vector>

struct nir_shader;
struct nir_shader_compiler_options;

namespace air2v3d {

struct TranslatedNir {
    nir_shader *shader = nullptr;
    std::vector<Air2V3DBinding> bindings;
    std::vector<uint32_t> vs_output_locations;
    uint32_t num_inputs = 0;
    uint32_t sampler_32b_mask = 0;
};

/* Translate a single Apple Metal AIR entry point (LLVM IR + !air.* metadata)
 * into a validated Mesa NIR shader ready for Broadcom V3D 7.1.7 compilation. */
Air2V3DStatus translate_air_to_nir(const AirEntryPoint &entry, const Air2V3DCompileOptions &opts,
                                   const nir_shader_compiler_options *nir_opts, TranslatedNir &out,
                                   std::string &error_out);

} // namespace air2v3d
