// Test kernels for tests/test_mfcs.c (compiled to AIR with `xcrun metal -c`).
#include <metal_stdlib>
using namespace metal;

struct Params { float4 scale; float2 origin; uint2 size; };

// texel read -> write, format conversion only (in: any float format, out: any)
kernel void k_copy(texture2d<float, access::read> src [[texture(1)]],
                   texture2d<float, access::write> dst [[texture(0)]],
                   uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;
    dst.write(src.read(gid), gid);
}

// sampled read with an argument sampler, pixel or normalized coordinates from p
kernel void k_sample(texture2d<float> src [[texture(1)]], sampler s [[sampler(0)]],
                     texture2d<float, access::write> dst [[texture(0)]],
                     constant Params &p [[buffer(0)]],
                     uint2 gid [[thread_position_in_grid]])
{
    float2 c = p.origin + float2(gid) * p.scale.xy + p.scale.zw;
    dst.write(src.sample(s, c), gid);
}

// buffers: device read/write + constant uniforms, 1D grid
kernel void k_saxpy(device const float *x [[buffer(1)]], device float *y [[buffer(2)]],
                    constant float &a [[buffer(0)]], uint i [[thread_position_in_grid]])
{
    y[i] = a * x[i] + y[i];
}

// threadgroup memory + barrier: reverse within each threadgroup of 64
kernel void k_tgrev(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],
                    uint lid [[thread_position_in_threadgroup]], uint gid [[thread_position_in_grid]],
                    uint tg [[threadgroup_position_in_grid]])
{
    threadgroup uint tmp[64];
    tmp[lid] = in[gid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[gid] = tmp[63 - lid] + tg * 1000u;
}

// constexpr sampler: bilinear, clamp_to_zero, pixel coordinates
kernel void k_csample(texture2d<float> src [[texture(1)]], texture2d<float, access::write> dst [[texture(0)]],
                      uint2 gid [[thread_position_in_grid]])
{
    constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_zero);
    dst.write(src.sample(s, float2(gid) * 0.75f + 0.3f), gid);
}

/* function constants: specialised from MTLFunctionConstantValues */
constant float fc_scale [[function_constant(0)]];
constant bool fc_neg [[function_constant(1)]];
constant int fc_off [[function_constant(2)]];
constant bool fc_has_off = is_function_constant_defined(fc_off);
kernel void k_fc(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]])
{
   float v = float(i) * fc_scale;
   if (fc_neg)
      v = -v;
   if (fc_has_off)
      v += float(fc_off);
   o[i] = v;
}
