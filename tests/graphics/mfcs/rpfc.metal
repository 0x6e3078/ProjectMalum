// A render pipeline with function constants (test_mfcs test_rp_fc, tests/mfcs/rpfc_capture.m):
// required ones of several types, by name and by index, and an optional one left unset.
#include <metal_stdlib>
using namespace metal;
constant bool fc_flip [[function_constant(3)]];
constant float4 fc_tint [[function_constant(7)]];
constant uchar4 fc_ops [[function_constant(20)]];
constant int fc_mode [[function_constant(31)]];
constant half fc_gain [[function_constant(64)]];
constant ushort2 fc_shift [[function_constant(97)]];
constant bool fc_opt_on [[function_constant(90)]];
constant bool has_opt = is_function_constant_defined(fc_opt_on);
struct VO { float4 pos [[position]]; float2 uv; };
vertex VO rpfc_vert(uint vid [[vertex_id]]) {
    const float2 p = float2((vid & 1u) ? 1.0f : -1.0f, (vid & 2u) ? 1.0f : -1.0f);
    VO o;
    o.pos = float4(fc_flip ? -p.x : p.x, p.y, 0.0f, 1.0f);
    o.uv = p * 0.5f + 0.5f;
    return o;
}
fragment float4 rpfc_frag(VO in [[stage_in]]) {
    float4 c = float4(in.uv, 0.25f, 1.0f) * fc_tint;
    if (fc_mode == 2) c.rgb = c.bgr;
    else if (fc_mode == 3) c.rgb = 1.0f - c.rgb;
    c.rgb *= float(fc_gain);
    c += float4(fc_ops) / 1024.0f + float4(float(fc_shift.x), float(fc_shift.y), 0.0f, 0.0f) / 4096.0f;
    if (has_opt && fc_opt_on) c = float4(0.0f);
    return c;
}
