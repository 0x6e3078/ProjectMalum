// SPDX-License-Identifier: MIT
#include <metal_stdlib>
using namespace metal;
struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };
struct VOut { float4 pos [[position]]; float2 uv; };
vertex VOut vs_main(VIn in [[stage_in]]) {
    VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;
}
fragment float4 fs_tex(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]],
                       texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    constexpr sampler cs(address::clamp_to_edge, filter::linear);
    return t.sample(s, in.uv) * 0.5 + t.sample(cs, in.uv) * tint * 0.5;
}
vertex VOut vs_the_shaders_of_cxx_templates_have_mangled_names_that_are_longer_than_any_fixed_buffer_would_be_so_the_whole_name_is_needed_to_find_the_function(
    VIn in [[stage_in]]) { return VOut{float4(in.pos, 0.0, 1.0), in.uv}; }
fragment float4 fs_the_shaders_of_cxx_templates_have_mangled_names_that_are_longer_than_any_fixed_buffer_would_be_so_the_whole_name_is_needed_to_find_the_function(
    VOut in [[stage_in]]) { return in.uv.xyxy; }
fragment float4 fs_fbfetch(VOut in [[stage_in]], float4 dst [[color(0)]]) {
    return dst * 0.5 + float4(in.uv, 0.0, 1.0) * 0.5;
}
fragment float4 fs_builtins(VOut in [[stage_in]], float2 pc [[point_coord]], bool front [[front_facing]]) {
    return float4(in.pos.xy * in.pos.w + in.uv, front ? pc : float2(in.pos.z));
}
struct TwoSources { float4 color [[color(0), index(0)]]; float4 factor [[color(0), index(1)]]; };
fragment TwoSources fs_two_sources(VOut in [[stage_in]]) { return {in.uv.xyxy, in.uv.yxyx}; }
vertex VOut vs_ids(ushort vid [[vertex_id]], ushort inst [[instance_id]], ushort bv [[base_vertex]],
                   ushort bi [[base_instance]]) {
    VOut o; float x;
    switch (vid & 3) { case 0: case 2: x = -1.0; break; default: x = 1.0; }
    o.pos = float4(x, inst == 2 ? 1.0 : -1.0, bv == 3 ? 0.5 : 0.0, 1.0); o.uv = bi == 5 ? 1.0 : 0.0; return o;
}
kernel void cs_levels(texture2d<float, access::write> t [[texture(3)]], constant uint &level [[buffer(0)]],
                      uint2 at [[thread_position_in_grid]]) {
    t.write(float4(0.25), at, 0); t.write(float4(0.5), at, 1); t.write(float4(1.0), at, level);
}
struct Tile { half4 color [[color(0)]]; };
kernel void cs_tile(imageblock<Tile, imageblock_layout_implicit> tile, ushort2 at [[thread_position_in_threadgroup]]) {
    tile.write(Tile{half4(uint(simd_vote::vote_t(simd_active_threads_mask())) == ~0u)}, at);
}
struct Pixel { half4 color; };
kernel void cs_block(imageblock<Pixel> block, texture2d<half, access::write> t [[texture(2)]],
                     ushort2 at [[thread_position_in_threadgroup]], ushort i [[thread_index_in_threadgroup]],
                     uint2 group [[threadgroup_position_in_grid]]) {
    threadgroup_imageblock Pixel *p = block.data(at);
    p->color = half4(at.x, at.y, 0, 1);
    threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
    if (i == 0) t.write(block.slice(p->color), group * 16, 1);
}
