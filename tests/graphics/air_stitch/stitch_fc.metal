// Function constants of every type a constant can have, named and indexed, required (used
// directly) and optional (behind is_function_constant_defined), for tests/test_air_stitch.c.
#include <metal_stdlib>
using namespace metal;

constant bool c_b [[function_constant(0)]];
constant bool c_b_opt [[function_constant(1)]];
constant bool c_b_has = is_function_constant_defined(c_b_opt) ? c_b_opt : false;
constant char c_c [[function_constant(2)]];
constant uchar c_uc [[function_constant(3)]];
constant uchar2 c_uc2 [[function_constant(4)]];
constant uchar3 c_uc3 [[function_constant(5)]];
constant uchar4 c_uc4 [[function_constant(6)]];
constant short c_s [[function_constant(7)]];
constant ushort2 c_us2 [[function_constant(8)]];
constant half c_h [[function_constant(9)]];
constant half4 c_h4 [[function_constant(10)]];
constant int c_i [[function_constant(11)]];
constant int3 c_i3 [[function_constant(12)]];
constant uint c_u [[function_constant(13)]];
constant float c_f [[function_constant(14)]];
constant float2 c_f2 [[function_constant(15)]];
constant float4 c_f4 [[function_constant(16)]];
constant long c_l [[function_constant(17)]];
constant ulong c_ul [[function_constant(18)]];
constant bool2 c_b2 [[function_constant(19)]];
constant float c_far [[function_constant(97)]];
constant uint c_u_opt [[function_constant(98)]];
constant uint c_u_val = is_function_constant_defined(c_u_opt) ? c_u_opt : 7u;

kernel void fc_all(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {
  float4 v = float4(c_b ? 1 : 0, c_b_has ? 2 : 0, float(c_c) + float(c_uc), float(c_uc2.y) + float(c_uc3.z) + float(c_uc4.w));
  v += float4(float(c_s), float(c_us2.x), float(c_h), float(c_h4.z));
  v += float4(float(c_i), float(c_i3.y), float(c_u), c_f) + float4(c_f2, c_f4.zw);
  v += float4(float(c_l), float(c_ul), c_b2.y ? 1 : 0, c_far + float(c_u_val));
  o[i] = v;
}

kernel void fc_some(device uint *o [[buffer(0)]], texture2d<float> t [[texture(0), function_constant(c_b)]],
                    uint i [[thread_position_in_grid]]) {
  o[i] = c_b ? uint(t.read(uint2(i, 0)).x) : c_u_val + uint(c_uc4.x);
}
