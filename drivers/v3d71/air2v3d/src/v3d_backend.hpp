#pragma once

#include "air2v3d/air2v3d.h"
#include "air_to_nir.hpp"

#include <string>

struct v3d_compiler;
struct v3d_device_info;
struct nir_shader_compiler_options;

namespace air2v3d {

class V3DBackend {
  public:
    explicit V3DBackend(const Air2V3DDeviceTarget &target);
    ~V3DBackend();

    V3DBackend(const V3DBackend &) = delete;
    V3DBackend &operator=(const V3DBackend &) = delete;

    bool valid() const { return compiler_ != nullptr; }
    const nir_shader_compiler_options *nir_options() const;

    Air2V3DStatus compile(const AirEntryPoint &entry, TranslatedNir &translated,
                          const Air2V3DCompileOptions &opts, Air2V3DProgram **out_program,
                          std::string &error_out);

  private:
    v3d_device_info *devinfo_ = nullptr;
    const v3d_compiler *compiler_ = nullptr;
};

} // namespace air2v3d
