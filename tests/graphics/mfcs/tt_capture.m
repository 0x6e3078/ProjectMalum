// tt_capture: what reads, samples, gathers, comparisons, writes and size queries of 1D, 1D array,
// 2D array, 3D, cube and cube-array textures and of depth textures (Depth32Float, Depth16Unorm) return on this
// Mac's GPU - the reference for the Metal plug-in's texture types (METAL-GAPS 2o; test_mfcs
// test_texture_types runs the same functions on V3D). Compute kernels write one float4 per thread
// (or write the texture: then the reference is the whole texture after the dispatch); fragment
// functions draw a full-target triangle into an RGBA32Float target. Writes into the current directory:
//   <function>.bc       the functions' AIR (-[MTLFunction bitcodeData]); tt_vs.bc the vertex function
//   cases.txt           one case name per line
//   <case>.txt          "<function> <MTLTextureType> <MTLPixelFormat> <bpp> <w> <h> <n> <levels> <sampler>
//                        <a> <b> <out w> <section h> <out h> <frag> <write>"
//                       n: array length (1D / 2D / cube arrays), depth (3D), 1 (cube: 6 faces); sampler: index
//                       into kTtSmp (tt_cases.h) or -1; a, b: the kernel's two float parameters
//   <case>.tex          the texels: level by level, image by image (array index, face, depth slice), tight rows
//   <case>.ref          float4 per output pixel, or (write cases) the texture after the kernel, as .tex
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "tt_cases.h"

static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct P { uint ow, oh0; float a, b; };\n"
  "static float2 uvat(uint2 g, constant P &p, float2 sz) { return (float2(g.x, g.y % p.oh0) * 0.71f - 1.3f) / sz; }\n"
  "static float3 dirat(uint2 g, uint ow) { uint i = g.y * ow + g.x; uint h = i * 2654435761u + 12345u; h ^= h >> 15; h *= 2246822519u;\n"
  "  h ^= h >> 13; uint h2 = h * 3266489917u; h2 ^= h2 >> 16; uint h3 = h2 * 668265263u; h3 ^= h3 >> 15;\n"
  "  return float3(float(h & 65535u), float(h2 & 65535u), float(h3 & 65535u)) / 32767.5f - 1.0f; }\n"
  "static float4 wv(uint x, uint y, uint z) { return float4(float((x * 37u + y * 11u + z * 5u) % 256u), float((x * 3u + y * 53u + z * 101u) % 256u),\n"
  "  float((x * 71u + y * 7u + z * 29u) % 256u), float((x + y + z) * 17u % 256u)) / 255.0f; }\n"
  "#define OUT device float4 *o [[buffer(0)]], constant P &p [[buffer(1)]], uint2 g [[thread_position_in_grid]]\n"
  "#define O o[g.y * p.ow + g.x]\n"
  "#define T [[texture(0)]]\n"
  "#define S sampler s [[sampler(0)]]\n"
  "#define SZ float2(t.get_width(), t.get_height())\n"
  /* 2D arrays */
  "kernel void tt_read_2da(texture2d_array<float, access::read> t T, OUT) { uint lv = uint(p.b), h = t.get_height(lv);\n"
  "  O = t.read(uint2(g.x, g.y % h), g.y / h, lv); }\n"
  "kernel void tt_samp_2da(texture2d_array<float> t T, S, OUT) { O = t.sample(s, uvat(g, p, SZ), g.y / p.oh0, level(p.a)); }\n"
  "kernel void tt_gather_2da(texture2d_array<float> t T, S, OUT) { float2 uv = uvat(g, p, SZ); uint l = uint(p.b);\n"
  "  switch (g.y / p.oh0) { case 0: O = t.gather(s, uv, l, int2(0), component::x); break;\n"
  "  case 1: O = t.gather(s, uv, l, int2(0), component::y); break; case 2: O = t.gather(s, uv, l, int2(0), component::z); break;\n"
  "  default: O = t.gather(s, uv, l, int2(0), component::w); break; } }\n"
  "kernel void tt_write_2da(texture2d_array<float, access::write> t T, OUT) { uint lv = uint(p.b), h = t.get_height(lv);\n"
  "  t.write(wv(g.x, g.y % h, g.y / h), uint2(g.x, g.y % h), g.y / h, lv); }\n"
  "kernel void tt_size_2da(texture2d_array<float> t T, OUT) {\n"
  "  O = float4(t.get_width(g.x), t.get_height(g.x), t.get_array_size(), t.get_num_mip_levels()); }\n"
  /* 3D */
  "kernel void tt_read_3d(texture3d<float, access::read> t T, OUT) { uint lv = uint(p.b), h = t.get_height(lv);\n"
  "  O = t.read(uint3(g.x, g.y % h, g.y / h), lv); }\n"
  "kernel void tt_samp_3d(texture3d<float> t T, S, OUT) {\n"
  "  O = t.sample(s, float3(uvat(g, p, SZ), float(g.y / p.oh0) * 0.37f - 0.3f), level(p.a)); }\n"
  "kernel void tt_write_3d(texture3d<float, access::write> t T, OUT) { uint lv = uint(p.b), h = t.get_height(lv);\n"
  "  t.write(wv(g.x, g.y % h, g.y / h), uint3(g.x, g.y % h, g.y / h), lv); }\n"
  "kernel void tt_size_3d(texture3d<float> t T, OUT) {\n"
  "  O = float4(t.get_width(g.x), t.get_height(g.x), t.get_depth(g.x), t.get_num_mip_levels()); }\n"
  /* cube */
  "kernel void tt_read_cube(texturecube<float, access::read> t T, OUT) { uint lv = uint(p.b), n = t.get_width(lv);\n"
  "  O = t.read(uint2(g.x, g.y % n), g.y / n, lv); }\n"
  "kernel void tt_samp_cube(texturecube<float> t T, S, OUT) { O = t.sample(s, dirat(g, p.ow), level(p.a)); }\n"
  "kernel void tt_write_cube(texturecube<float, access::write> t T, OUT) { uint lv = uint(p.b), n = t.get_width(lv);\n"
  "  t.write(wv(g.x, g.y % n, g.y / n), uint2(g.x, g.y % n), g.y / n, lv); }\n"
  "kernel void tt_size_cube(texturecube<float> t T, OUT) {\n"
  "  O = float4(t.get_width(g.x), t.get_height(g.x), 0.0f, t.get_num_mip_levels()); }\n"
  /* cube arrays (2r): image 6 * index + face; sections of the output: array index (the last one
   * past the end: clamped) or gather component; cube gathers */
  "kernel void tt_read_ca(texturecube_array<float, access::read> t T, OUT) { uint lv = uint(p.b), n = t.get_width(lv), k = g.y / n;\n"
  "  O = t.read(uint2(g.x, g.y % n), k % 6u, k / 6u, lv); }\n"
  "kernel void tt_samp_ca(texturecube_array<float> t T, S, OUT) { O = t.sample(s, dirat(g, p.ow), g.y / p.oh0, level(p.a)); }\n"
  "kernel void tt_gather_ca(texturecube_array<float> t T, S, OUT) { float3 d = dirat(g, p.ow); uint l = uint(p.b);\n"
  "  switch (g.y / p.oh0) { case 0: O = t.gather(s, d, l, component::x); break;\n"
  "  case 1: O = t.gather(s, d, l, component::y); break; case 2: O = t.gather(s, d, l, component::z); break;\n"
  "  default: O = t.gather(s, d, l, component::w); break; } }\n"
  "kernel void tt_write_ca(texturecube_array<float, access::write> t T, OUT) { uint lv = uint(p.b), n = t.get_width(lv), k = g.y / n;\n"
  "  t.write(wv(g.x, g.y % n, k), uint2(g.x, g.y % n), k % 6u, k / 6u, lv); }\n"
  "kernel void tt_size_ca(texturecube_array<float> t T, OUT) {\n"
  "  O = float4(t.get_width(g.x), t.get_height(g.x), t.get_array_size(), t.get_num_mip_levels()); }\n"
  "kernel void tt_gather_cube(texturecube<float> t T, S, OUT) { float3 d = dirat(g, p.ow);\n"
  "  switch (g.y / p.oh0) { case 0: O = t.gather(s, d, component::x); break;\n"
  "  case 1: O = t.gather(s, d, component::y); break; case 2: O = t.gather(s, d, component::z); break;\n"
  "  default: O = t.gather(s, d, component::w); break; } }\n"
  "kernel void tt_gcmp_cube(depthcube<float> t T, S, OUT) { O = t.gather_compare(s, dirat(g, p.ow), p.b); }\n"
  "kernel void tt_dgather_cube(depthcube<float> t T, S, OUT) { O = t.gather(s, dirat(g, p.ow)); }\n"
  "kernel void tt_cmp_ca(depthcube_array<float> t T, S, OUT) {\n"
  "  O = float4(t.sample_compare(s, dirat(g, p.ow), g.y / p.oh0, p.b, level(0)), 0.0f, 0.0f, 0.0f); }\n"
  "kernel void tt_gcmp_ca(depthcube_array<float> t T, S, OUT) { O = t.gather_compare(s, dirat(g, p.ow), g.y / p.oh0, p.b); }\n"
  /* 1D, 1D arrays */
  "kernel void tt_read_1d(texture1d<float, access::read> t T, OUT) { O = t.read(g.x); }\n"
  "kernel void tt_samp_1d(texture1d<float> t T, S, OUT) { O = t.sample(s, (float(g.x) * 0.71f - 1.3f) / float(t.get_width())); }\n"
  "kernel void tt_read_1da(texture1d_array<float, access::read> t T, OUT) { O = t.read(g.x, g.y); }\n"
  "kernel void tt_samp_1da(texture1d_array<float> t T, S, OUT) {\n"
  "  O = t.sample(s, (float(g.x) * 0.71f - 1.3f) / float(t.get_width()), g.y); }\n"
  "kernel void tt_write_1da(texture1d_array<float, access::write> t T, OUT) { t.write(wv(g.x, 0, g.y), g.x, g.y); }\n"
  "kernel void tt_size_1da(texture1d_array<float> t T, OUT) { O = float4(t.get_width(), 0.0f, t.get_array_size(), 0.0f); }\n"
  /* depth */
  "kernel void tt_dread(depth2d<float, access::read> t T, OUT) { O = float4(t.read(g), 0.0f, 0.0f, 0.0f); }\n"
  "kernel void tt_dsamp(depth2d<float> t T, S, OUT) { O = float4(t.sample(s, uvat(g, p, SZ), level(0)), 0.0f, 0.0f, 0.0f); }\n"
  "kernel void tt_dcolor(texture2d<float> t T, S, OUT) { O = t.sample(s, uvat(g, p, SZ), level(0)); }\n"
  "kernel void tt_cmp_2d(depth2d<float> t T, S, OUT) { O = float4(t.sample_compare(s, uvat(g, p, SZ), p.b, level(0)), 0.0f, 0.0f, 0.0f); }\n"
  "kernel void tt_gcmp_2d(depth2d<float> t T, S, OUT) { O = t.gather_compare(s, uvat(g, p, SZ), p.b); }\n"
  "kernel void tt_cmp_2da(depth2d_array<float> t T, S, OUT) {\n"
  "  O = float4(t.sample_compare(s, uvat(g, p, SZ), g.y / p.oh0, p.b, level(0)), 0.0f, 0.0f, 0.0f); }\n"
  "kernel void tt_cmp_cube(depthcube<float> t T, S, OUT) { O = float4(t.sample_compare(s, dirat(g, p.ow), p.b, level(0)), 0.0f, 0.0f, 0.0f); }\n"
  /* gather (2D) */
  "kernel void tt_gather_2d(texture2d<float> t T, S, OUT) { float2 uv = uvat(g, p, SZ);\n"
  "  switch (g.y / p.oh0) { case 0: O = t.gather(s, uv, int2(0), component::x); break;\n"
  "  case 1: O = t.gather(s, uv, int2(0), component::y); break; case 2: O = t.gather(s, uv, int2(0), component::z); break;\n"
  "  default: O = t.gather(s, uv, int2(0), component::w); break; } }\n"
  "kernel void tt_gather_off(texture2d<float> t T, S, OUT) { O = t.gather(s, uvat(g, p, SZ), int2(1, -1), component::y); }\n"
  /* nearest samples on texel edges (2z16): the coordinate (g + 0.5) * a + b texels lands on an edge
   * for every thread (a = 2, b = 0; a = 1, b = +-0.5), where the pick is decided by the rounding of
   * the coordinate */
  "kernel void tt_edge_2d(texture2d<float> t T, S, OUT) { O = t.sample(s, ((float2(g.x, g.y % p.oh0) + 0.5f) * p.a + p.b) / SZ); }\n"
  /* fragment functions (level 0) */
  "struct VO { float4 p [[position]]; float2 uv; };\n"
  "vertex VO tt_vs(uint v [[vertex_id]]) { VO o; float2 q = float2((v << 1) & 2, v & 2);\n"
  "  o.p = float4(q * 2.0f - 1.0f, 0.0f, 1.0f); o.uv = float2(q.x, 1.0f - q.y) * 1.37f - 0.213f; return o; }\n"
  "#define FIN VO i [[stage_in]], constant P &p [[buffer(0)]]\n"
  "fragment float4 tt_fs_2da(FIN, texture2d_array<float> t T, S) { return t.sample(s, i.uv, uint(p.b)); }\n"
  "fragment float4 tt_fs_3d(FIN, texture3d<float> t T, S) { return t.sample(s, float3(i.uv, p.b)); }\n"
  /* the same from the pixel position (2z16). Not from an interpolated coordinate: on an exact edge
   * the pick then follows the last bits of the interpolation, where the GPUs differ (Pi, hw-edge:
   * V3D took the texel of the exact coordinate at 88 % of the pixels, Apple's GPU the one below it
   * in y at 90 %; uv a few ulps apart either way) */
  "fragment float4 tt_fs_edge_2d(FIN, texture2d<float> t T, S) { return t.sample(s, (i.p.xy * p.a + p.b) / SZ); }\n"
  "fragment float4 tt_fs_cube(FIN, texturecube<float> t T, S) { return t.sample(s, float3(i.uv * 2.0f - 1.0f, p.b)); }\n"
  "fragment float4 tt_fs_ca(FIN, texturecube_array<float> t T, S) { return t.sample(s, float3(i.uv * 2.0f - 1.0f, p.b), uint(p.a)); }\n"
  "fragment float4 tt_fs_gcube(FIN, texturecube<float> t T, S) { return t.gather(s, float3(i.uv * 2.0f - 1.0f, p.b), component::y); }\n"
  "fragment float4 tt_fs_cmp(FIN, depth2d<float> t T, S) { return float4(t.sample_compare(s, i.uv, p.b)); }\n"
  "fragment float4 tt_fs_gather(FIN, texture2d<float> t T, S) { return t.gather(s, i.uv, int2(0), component::z); }\n"
  /* LODs (2v): kernels sample 13 LODs a + x * b (x = 0..12) at three coordinates (rows); fragment
   * functions scale the coordinates by a (implicit LOD log2(2.74 a) on a 16x16 target of a 32x32
   * texture), b is the bias / min_lod_clamp / the y stretch of the anisotropic footprint */
  "#define LUV float2(0.31f + g.y * 0.137f, 0.27f + g.y * 0.211f)\n"
  "#define LL (p.a + float(g.x) * p.b)\n"
  "kernel void tt_lod_2d(texture2d<float> t T, S, OUT) { O = t.sample(s, LUV, level(LL)); }\n"
  "kernel void tt_bias_2d(texture2d<float> t T, S, OUT) { O = t.sample(s, LUV, bias(LL)); }\n"
  "kernel void tt_imp_2d(texture2d<float> t T, S, OUT) { O = t.sample(s, LUV); }\n"
  "kernel void tt_lod_2da(texture2d_array<float> t T, S, OUT) { O = t.sample(s, LUV, 1, level(LL)); }\n"
  "kernel void tt_bias_2da(texture2d_array<float> t T, S, OUT) { O = t.sample(s, LUV, 1, bias(LL)); }\n"
  "kernel void tt_imp_2da(texture2d_array<float> t T, S, OUT) { O = t.sample(s, LUV, 1); }\n"
  "kernel void tt_lodc_2d(texture2d<float> t T, OUT) {\n"
  "  constexpr sampler cs(filter::linear, mip_filter::linear, address::repeat, lod_clamp(1.5f, 2.5f)); O = t.sample(cs, LUV, level(LL)); }\n"
  "fragment float4 tt_fs_imp_2d(FIN, texture2d<float> t T, S) { return t.sample(s, i.uv * p.a); }\n"
  "fragment float4 tt_fs_bias_2d(FIN, texture2d<float> t T, S) { return t.sample(s, i.uv * p.a, bias(p.b)); }\n"
  "fragment float4 tt_fs_mlc_2d(FIN, texture2d<float> t T, S) { return t.sample(s, i.uv * p.a, min_lod_clamp(p.b)); }\n"
  "fragment float4 tt_fs_imp_2da(FIN, texture2d_array<float> t T, S) { return t.sample(s, i.uv * p.a, 1); }\n"
  "fragment float4 tt_fs_bias_2da(FIN, texture2d_array<float> t T, S) { return t.sample(s, i.uv * p.a, 1, bias(p.b)); }\n"
  "fragment float4 tt_fs_mlc_2da(FIN, texture2d_array<float> t T, S) { return t.sample(s, i.uv * p.a, 1, min_lod_clamp(p.b)); }\n"
  "fragment float4 tt_fs_aniso_2d(FIN, texture2d<float> t T, S) { return t.sample(s, float2(i.uv.x * p.a, i.uv.y * p.a * p.b)); }\n"
  "fragment float4 tt_fs_anisoc_2d(FIN, texture2d<float> t T) {\n"
  "  constexpr sampler cs(filter::linear, mip_filter::linear, address::repeat, max_anisotropy(16));\n"
  "  return t.sample(cs, float2(i.uv.x * p.a, i.uv.y * p.a * p.b)); }\n";

struct tc {
  const char *fn;
  int type, pf, w, h, n, levels, smp;
  float a, b;
  int ow, oh0, oh;
};
/* MTLTextureType: 0 1D, 1 1D array, 2 2D, 3 2D array, 5 cube, 6 cube array (n cubes), 7 3D */
static const struct tc kCases[] = {
  /* 2D arrays: 7x5, 3 images; 8x8, 2 images, 4 levels */
  { "tt_read_2da", 3, 70, 7, 5, 3, 1, -1, 0, 0, 7, 0, 15 },
  { "tt_read_2da", 3, 70, 8, 8, 2, 4, -1, 0, 1, 4, 0, 8 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 0, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 1, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 2, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 3, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 4, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 7, 5, 3, 1, 5, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 115, 7, 5, 3, 1, 1, 0, 0, 11, 9, 36 },
  { "tt_samp_2da", 3, 70, 8, 8, 2, 4, 6, 1.4f, 0, 11, 9, 27 },
  { "tt_samp_2da", 3, 70, 8, 8, 2, 4, 7, 2.2f, 0, 11, 9, 27 },
  { "tt_gather_2da", 3, 70, 7, 5, 3, 1, 1, 0, 1, 11, 9, 36 },
  { "tt_gather_2da", 3, 70, 7, 5, 3, 1, 3, 0, 2, 11, 9, 36 },
  { "tt_write_2da", 3, 70, 7, 5, 3, 1, -1, 0, 0, 7, 0, 15 },
  { "tt_write_2da", 3, 125, 7, 5, 3, 1, -1, 0, 0, 7, 0, 15 },
  { "tt_write_2da", 3, 70, 8, 8, 2, 4, -1, 0, 1, 4, 0, 8 },
  { "tt_size_2da", 3, 70, 8, 8, 2, 4, -1, 0, 0, 4, 0, 1 },
  /* 3D: 6x5x4, 3 levels (6x5x4, 3x2x2, 1x1x1) */
  { "tt_read_3d", 7, 70, 6, 5, 4, 3, -1, 0, 0, 6, 0, 20 },
  { "tt_read_3d", 7, 70, 6, 5, 4, 3, -1, 0, 1, 3, 0, 4 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 0, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 1, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 2, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 3, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 4, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 5, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 1, 11, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 115, 6, 5, 4, 1, 1, 0, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 3, 6, 0.6f, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 3, 6, 1.5f, 0, 9, 7, 42 },
  { "tt_samp_3d", 7, 70, 6, 5, 4, 3, 7, 1.2f, 0, 9, 7, 42 },
  { "tt_write_3d", 7, 70, 6, 5, 4, 3, -1, 0, 0, 6, 0, 20 },
  { "tt_write_3d", 7, 70, 6, 5, 4, 3, -1, 0, 1, 3, 0, 4 },
  { "tt_write_3d", 7, 125, 6, 5, 4, 1, -1, 0, 0, 6, 0, 20 },
  { "tt_size_3d", 7, 70, 6, 5, 4, 3, -1, 0, 0, 3, 0, 1 },
  /* cube: 5x5; 8x8 with 4 levels */
  { "tt_read_cube", 5, 70, 5, 5, 1, 1, -1, 0, 0, 5, 0, 30 },
  { "tt_read_cube", 5, 70, 8, 8, 1, 4, -1, 0, 1, 4, 0, 24 },
  { "tt_samp_cube", 5, 70, 5, 5, 1, 1, 0, 0, 0, 16, 16, 16 },
  { "tt_samp_cube", 5, 70, 5, 5, 1, 1, 1, 0, 0, 16, 16, 16 },
  { "tt_samp_cube", 5, 115, 5, 5, 1, 1, 1, 0, 0, 16, 16, 16 },
  { "tt_samp_cube", 5, 70, 8, 8, 1, 4, 1, 0, 0, 16, 16, 16 },
  { "tt_samp_cube", 5, 70, 8, 8, 1, 4, 6, 1.3f, 0, 16, 16, 16 },
  { "tt_samp_cube", 5, 70, 8, 8, 1, 4, 7, 0.6f, 0, 16, 16, 16 },
  { "tt_write_cube", 5, 70, 5, 5, 1, 1, -1, 0, 0, 5, 0, 30 },
  { "tt_write_cube", 5, 125, 8, 8, 1, 4, -1, 0, 1, 4, 0, 24 },
  { "tt_size_cube", 5, 70, 8, 8, 1, 4, -1, 0, 0, 4, 0, 1 },
  /* cube arrays (2r): 5x5, 2 cubes; 8x8, 3 cubes, 4 levels */
  { "tt_read_ca", 6, 70, 5, 5, 2, 1, -1, 0, 0, 5, 0, 60 },
  { "tt_read_ca", 6, 70, 8, 8, 3, 4, -1, 0, 1, 4, 0, 72 },
  { "tt_samp_ca", 6, 70, 5, 5, 2, 1, 0, 0, 0, 16, 16, 48 },
  { "tt_samp_ca", 6, 70, 5, 5, 2, 1, 1, 0, 0, 16, 16, 48 },
  { "tt_samp_ca", 6, 115, 5, 5, 2, 1, 1, 0, 0, 16, 16, 48 },
  { "tt_samp_ca", 6, 70, 8, 8, 3, 4, 6, 1.3f, 0, 16, 16, 64 },
  { "tt_samp_ca", 6, 70, 8, 8, 3, 4, 7, 0.6f, 0, 16, 16, 64 },
  { "tt_gather_ca", 6, 70, 5, 5, 2, 1, 1, 0, 1, 16, 16, 64 },
  { "tt_gather_ca", 6, 70, 5, 5, 2, 1, 0, 0, 0, 16, 16, 64 },
  { "tt_write_ca", 6, 70, 5, 5, 2, 1, -1, 0, 0, 5, 0, 60 },
  { "tt_write_ca", 6, 125, 8, 8, 2, 4, -1, 0, 1, 4, 0, 48 },
  { "tt_size_ca", 6, 70, 8, 8, 3, 4, -1, 0, 0, 4, 0, 1 },
  { "tt_cmp_ca", 6, 252, 5, 5, 2, 1, 8, 0, 0.5f, 16, 16, 48 },
  { "tt_gcmp_ca", 6, 252, 5, 5, 2, 1, 9, 0, 0.5f, 16, 16, 32 },
  /* cube gathers (2r) */
  { "tt_gather_cube", 5, 70, 5, 5, 1, 1, 1, 0, 0, 16, 16, 64 },
  { "tt_gather_cube", 5, 70, 8, 8, 1, 1, 3, 0, 0, 16, 16, 64 },
  { "tt_gather_cube", 5, 115, 2, 2, 1, 1, 1, 0, 0, 16, 16, 64 },
  { "tt_gcmp_cube", 5, 252, 5, 5, 1, 1, 8, 0, 0.5f, 16, 16, 16 },
  { "tt_dgather_cube", 5, 252, 4, 4, 1, 1, 1, 0, 0, 16, 16, 16 },
  /* 1D, 1D arrays */
  { "tt_read_1d", 0, 70, 9, 1, 1, 1, -1, 0, 0, 9, 0, 1 },
  { "tt_samp_1d", 0, 70, 9, 1, 1, 1, 0, 0, 0, 13, 1, 1 },
  { "tt_samp_1d", 0, 70, 9, 1, 1, 1, 1, 0, 0, 13, 1, 1 },
  { "tt_samp_1d", 0, 70, 9, 1, 1, 1, 2, 0, 0, 13, 1, 1 },
  { "tt_samp_1d", 0, 70, 9, 1, 1, 1, 5, 0, 0, 13, 1, 1 },
  { "tt_read_1da", 1, 70, 9, 1, 3, 1, -1, 0, 0, 9, 0, 3 },
  { "tt_samp_1da", 1, 70, 9, 1, 3, 1, 1, 0, 0, 13, 1, 4 },
  { "tt_write_1da", 1, 70, 9, 1, 3, 1, -1, 0, 0, 9, 0, 3 },
  { "tt_size_1da", 1, 70, 9, 1, 3, 1, -1, 0, 0, 1, 0, 1 },
  /* depth */
  { "tt_dread", 2, 252, 8, 6, 1, 1, -1, 0, 0, 8, 0, 6 },
  { "tt_dread", 2, 250, 7, 6, 1, 1, -1, 0, 0, 7, 0, 6 },
  { "tt_dsamp", 2, 252, 8, 6, 1, 1, 0, 0, 0, 11, 9, 9 },
  { "tt_dcolor", 2, 252, 8, 6, 1, 1, 0, 0, 0, 11, 9, 9 },
  { "tt_dcolor", 2, 250, 7, 6, 1, 1, 0, 0, 0, 11, 9, 9 },
  { "tt_cmp_2d", 2, 252, 8, 6, 1, 1, 8, 0, 0.5f, 11, 9, 9 },
  { "tt_cmp_2d", 2, 252, 8, 6, 1, 1, 9, 0, 0.5f, 11, 9, 9 },
  { "tt_cmp_2d", 2, 252, 8, 6, 1, 1, 10, 0, 0.3f, 11, 9, 9 },
  { "tt_cmp_2d", 2, 250, 7, 6, 1, 1, 8, 0, 0.5f, 11, 9, 9 },
  { "tt_gcmp_2d", 2, 252, 8, 6, 1, 1, 8, 0, 0.5f, 11, 9, 9 },
  { "tt_gcmp_2d", 2, 252, 8, 6, 1, 1, 10, 0, 0.6f, 11, 9, 9 },
  { "tt_cmp_2da", 3, 252, 8, 6, 2, 1, 8, 0, 0.5f, 11, 9, 27 },
  { "tt_cmp_cube", 5, 252, 5, 5, 1, 1, 8, 0, 0.5f, 16, 16, 16 },
  { "tt_cmp_cube", 5, 252, 5, 5, 1, 1, 9, 0, 0.5f, 16, 16, 16 },
  /* gather */
  { "tt_gather_2d", 2, 70, 8, 6, 1, 1, 1, 0, 0, 11, 9, 36 },
  { "tt_gather_2d", 2, 70, 8, 6, 1, 1, 3, 0, 0, 11, 9, 36 },
  { "tt_gather_2d", 2, 115, 8, 6, 1, 1, 5, 0, 0, 11, 9, 36 },
  { "tt_gather_off", 2, 70, 8, 6, 1, 1, 1, 0, 0, 11, 9, 9 },
  /* fragment functions (out 13x11) */
  { "tt_fs_2da", 3, 70, 7, 5, 3, 1, 0, 0, 2, 13, 0, 11 },
  { "tt_fs_2da", 3, 70, 7, 5, 3, 1, 1, 0, 1, 13, 0, 11 },
  { "tt_fs_2da", 3, 70, 7, 5, 3, 1, 1, 0, 7, 13, 0, 11 },
  { "tt_fs_3d", 7, 70, 6, 5, 4, 1, 1, 0, 0.4f, 13, 0, 11 },
  { "tt_fs_3d", 7, 70, 6, 5, 4, 1, 2, 0, 1.2f, 13, 0, 11 },
  { "tt_fs_3d", 7, 70, 6, 5, 4, 1, 3, 0, -0.1f, 13, 0, 11 },
  { "tt_fs_cube", 5, 70, 5, 5, 1, 1, 1, 0, 1.0f, 13, 0, 11 },
  { "tt_fs_cube", 5, 70, 5, 5, 1, 1, 1, 0, -1.0f, 13, 0, 11 },
  { "tt_fs_cube", 5, 70, 5, 5, 1, 1, 1, 0, 0.35f, 13, 0, 11 },
  { "tt_fs_cube", 5, 70, 5, 5, 1, 1, 0, 0, 0.6f, 13, 0, 11 },
  { "tt_fs_cmp", 2, 252, 8, 6, 1, 1, 8, 0, 0.5f, 13, 0, 11 },
  { "tt_fs_cmp", 2, 252, 8, 6, 1, 1, 10, 0, 0.4f, 13, 0, 11 },
  { "tt_fs_gather", 2, 70, 8, 6, 1, 1, 1, 0, 0, 13, 0, 11 },
  { "tt_fs_ca", 6, 70, 5, 5, 2, 1, 1, 1, 0.35f, 13, 0, 11 },
  { "tt_fs_ca", 6, 70, 5, 5, 2, 1, 0, 0, -1.0f, 13, 0, 11 },
  { "tt_fs_gcube", 5, 70, 5, 5, 1, 1, 1, 0, 0.6f, 13, 0, 11 },
  /* LOD clamps, bias, min_lod_clamp, anisotropy (2v): 32x32 RGBA8 with 6 levels (2D: TMU; 2D
   * array of 2: the shader-side path). Kernels: LODs -1.25 .. 4.75 */
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 19, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 12, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 13, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 14, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 15, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 16, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 17, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2d", 2, 70, 32, 32, 1, 6, 18, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_bias_2d", 2, 70, 32, 32, 1, 6, 19, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_bias_2d", 2, 70, 32, 32, 1, 6, 12, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_imp_2d", 2, 70, 32, 32, 1, 6, 12, 0, 0, 13, 0, 3 },
  { "tt_imp_2d", 2, 70, 32, 32, 1, 6, 15, 0, 0, 13, 0, 3 },
  { "tt_imp_2d", 2, 70, 32, 32, 1, 6, 16, 0, 0, 13, 0, 3 },
  { "tt_lodc_2d", 2, 70, 32, 32, 1, 6, -1, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 19, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 12, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 13, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 14, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 15, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 16, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_lod_2da", 3, 70, 32, 32, 2, 6, 17, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_bias_2da", 3, 70, 32, 32, 2, 6, 19, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_bias_2da", 3, 70, 32, 32, 2, 6, 13, -1.25f, 0.5f, 13, 0, 3 },
  { "tt_imp_2da", 3, 70, 32, 32, 2, 6, 12, 0, 0, 13, 0, 3 },
  { "tt_imp_2da", 3, 70, 32, 32, 2, 6, 16, 0, 0, 13, 0, 3 },
  /* fragment functions, 16x16 target: a 0.25 / 0.55 / 1.6 / 3.1 -> implicit LOD -0.54 / 0.59 / 2.13 / 3.09 */
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 19, 0.55f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 19, 1.6f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 12, 0.55f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 13, 3.1f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 14, 0.55f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 15, 0.25f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 16, 0.25f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 17, 3.1f, 0, 16, 0, 16 },
  { "tt_fs_imp_2d", 2, 70, 32, 32, 1, 6, 18, 3.1f, 0, 16, 0, 16 },
  { "tt_fs_bias_2d", 2, 70, 32, 32, 1, 6, 19, 0.55f, 1.0f, 16, 0, 16 },
  { "tt_fs_bias_2d", 2, 70, 32, 32, 1, 6, 13, 0.55f, 3.0f, 16, 0, 16 },
  { "tt_fs_mlc_2d", 2, 70, 32, 32, 1, 6, 19, 0.55f, 2.25f, 16, 0, 16 },
  { "tt_fs_mlc_2d", 2, 70, 32, 32, 1, 6, 13, 0.55f, 3.0f, 16, 0, 16 },
  { "tt_fs_imp_2da", 3, 70, 32, 32, 2, 6, 19, 0.55f, 0, 16, 0, 16 },
  { "tt_fs_imp_2da", 3, 70, 32, 32, 2, 6, 19, 3.1f, 0, 16, 0, 16 },
  { "tt_fs_imp_2da", 3, 70, 32, 32, 2, 6, 12, 0.55f, 0, 16, 0, 16 },
  { "tt_fs_imp_2da", 3, 70, 32, 32, 2, 6, 13, 3.1f, 0, 16, 0, 16 },
  { "tt_fs_imp_2da", 3, 70, 32, 32, 2, 6, 15, 0.25f, 0, 16, 0, 16 },
  { "tt_fs_bias_2da", 3, 70, 32, 32, 2, 6, 19, 0.55f, 1.0f, 16, 0, 16 },
  { "tt_fs_mlc_2da", 3, 70, 32, 32, 2, 6, 19, 0.55f, 2.25f, 16, 0, 16 },
  /* anisotropic footprint 8:1 (y); <case>.iso: the same with miplinear_repeat */
  { "tt_fs_aniso_2d", 2, 70, 32, 32, 1, 6, 20, 0.5f, 8.0f, 16, 0, 16 },
  { "tt_fs_aniso_2d", 2, 70, 32, 32, 1, 6, 21, 0.5f, 8.0f, 16, 0, 16 },
  { "tt_fs_aniso_2d", 2, 70, 32, 32, 1, 6, 19, 0.5f, 8.0f, 16, 0, 16 },
  { "tt_fs_anisoc_2d", 2, 70, 32, 32, 1, 6, -1, 0.5f, 8.0f, 16, 0, 16 },
  /* nearest samples on texel edges (2z16; last, so the earlier cases keep their texture seeds) */
  { "tt_edge_2d", 2, 70, 32, 32, 1, 1, 0, 2.0f, 0.0f, 16, 16, 16 },
  { "tt_edge_2d", 2, 70, 32, 32, 1, 1, 0, 1.0f, 0.5f, 32, 32, 32 },
  { "tt_edge_2d", 2, 70, 32, 32, 1, 1, 0, 1.0f, -0.5f, 32, 32, 32 },
  { "tt_edge_2d", 2, 115, 32, 32, 1, 1, 0, 2.0f, 0.0f, 16, 16, 16 },
  { "tt_fs_edge_2d", 2, 70, 32, 32, 1, 1, 0, 2.0f, 0.0f, 16, 16, 16 },
  { "tt_fs_edge_2d", 2, 70, 32, 32, 1, 1, 0, 1.0f, 0.5f, 32, 32, 32 },
};

static unsigned bpp_of(int pf) { return pf == 70 ? 4 : pf == 115 ? 8 : pf == 125 ? 16 : pf == 252 ? 4 : pf == 250 ? 2 : 0; }
static unsigned lv(unsigned v, int l) { return v >> l ? v >> l : 1; }
/* images of level l: array length, 6 faces, the depth of a 3D texture at that level */
static unsigned images(const struct tc *c, int l) {
  return c->type == 7 ? lv((unsigned)c->n, l) : c->type == 5 ? 6 : c->type == 6 ? 6 * (unsigned)c->n : (unsigned)c->n;
}
static void fill(uint8_t *p, size_t n, int pf, unsigned seed) {
  uint32_t h = 2166136261u ^ seed * 16777619u;
  for (size_t i = 0; i < n; ++i) { h = (h ^ (uint32_t)i) * 16777619u; h ^= h >> 13; p[i] = (uint8_t)(h >> 5); }
  if (pf == 115) for (size_t i = 0; i < n / 2; ++i) ((__fp16 *)p)[i] = (__fp16)(((const uint16_t *)p)[i] % 1000 / 1000.0f);
  if (pf == 125 || pf == 252) for (size_t i = 0; i < n / 4; ++i) ((float *)p)[i] = ((const uint32_t *)p)[i] % 10000 / 10000.0f;
}
static MTLRegion level_region(const struct tc *c, int l) {
  const NSUInteger w = lv((unsigned)c->w, l), h = c->type <= 1 ? 1 : lv((unsigned)c->h, l);
  return MTLRegionMake3D(0, 0, 0, w, h, c->type == 7 ? lv((unsigned)c->n, l) : 1);
}
/* whole texture <-> tight bytes (level, image, row) */
static void tex_io(id<MTLTexture> t, const struct tc *c, uint8_t *bytes, int upload) {
  const unsigned bpp = bpp_of(c->pf);
  size_t off = 0;
  for (int l = 0; l < c->levels; ++l) {
    MTLRegion r = level_region(c, l);
    const NSUInteger row = r.size.width * bpp, img = row * r.size.height;
    if (c->type == 7) {
      if (upload) [t replaceRegion:r mipmapLevel:l slice:0 withBytes:bytes + off bytesPerRow:row bytesPerImage:img];
      else [t getBytes:bytes + off bytesPerRow:row bytesPerImage:img fromRegion:r mipmapLevel:l slice:0];
      off += img * r.size.depth;
      continue;
    }
    for (unsigned k = 0; k < images(c, l); ++k) {
      if (upload) [t replaceRegion:r mipmapLevel:l slice:k withBytes:bytes + off bytesPerRow:row bytesPerImage:img];
      else [t getBytes:bytes + off bytesPerRow:row bytesPerImage:img fromRegion:r mipmapLevel:l slice:k];
      off += img;
    }
  }
}
static size_t tex_size(const struct tc *c) {
  size_t n = 0;
  for (int l = 0; l < c->levels; ++l) {
    MTLRegion r = level_region(c, l);
    n += r.size.width * r.size.height * bpp_of(c->pf) * images(c, l);
  }
  return n;
}
static id<MTLSamplerState> sampler(id<MTLDevice> d, int i) {
  const struct tt_sampler *s = &kTtSmp[i];
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = (MTLSamplerMinMagFilter)s->min; sd.magFilter = (MTLSamplerMinMagFilter)s->mag;
  sd.mipFilter = (MTLSamplerMipFilter)s->mip;
  sd.sAddressMode = (MTLSamplerAddressMode)s->s; sd.tAddressMode = (MTLSamplerAddressMode)s->t;
  sd.rAddressMode = (MTLSamplerAddressMode)s->r;
  sd.borderColor = (MTLSamplerBorderColor)s->border;
  if (s->compare) sd.compareFunction = (MTLCompareFunction)s->compare;
  if (s->lod) { sd.lodMinClamp = s->lmin; sd.lodMaxClamp = s->lmax; }
  if (s->aniso) sd.maxAnisotropy = s->aniso;
  return [d newSamplerStateWithDescriptor:sd];
}

int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "tt_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *fns = [NSMutableDictionary dictionary];
  for (NSString *name in L.functionNames) {
    id<MTLFunction> f = [L newFunctionWithName:name];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "tt_capture: no AIR for %s\n", name.UTF8String); return 1; }
    [bc writeToFile:[name stringByAppendingString:@".bc"] atomically:NO];
    fns[name] = f;
  }
  NSMutableString *cases = [NSMutableString string];
  int n = 0;
  NSMutableDictionary *seen = [NSMutableDictionary dictionary];
  for (unsigned ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct tc *c = &kCases[ci];
    const int frag = !strncmp(c->fn, "tt_fs_", 6), write = strstr(c->fn, "_write_") != NULL;
    id<MTLFunction> F = fns[@(c->fn)];
    if (!F) { fprintf(stderr, "tt_capture: no function %s\n", c->fn); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = (MTLTextureType)c->type; td.pixelFormat = (MTLPixelFormat)c->pf;
    td.width = c->w; td.height = c->h;
    if (c->type == 7) td.depth = c->n;
    if (c->type == 1 || c->type == 3 || c->type == 6) td.arrayLength = c->n;
    td.mipmapLevelCount = c->levels;
    td.usage = MTLTextureUsageShaderRead | (write ? MTLTextureUsageShaderWrite : 0);
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    if (!t) { fprintf(stderr, "tt_capture: %s: no texture\n", c->fn); return 1; }
    NSMutableData *px = [NSMutableData dataWithLength:tex_size(c)];
    fill(px.mutableBytes, px.length, c->pf, ci * 7 + 3);
    tex_io(t, c, px.mutableBytes, 1);
    struct { uint32_t ow, oh0; float a, b; } prm = { (uint32_t)c->ow, (uint32_t)(c->oh0 ? c->oh0 : 1), c->a, c->b };
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBuffer> o = [d newBufferWithLength:c->ow * c->oh * 16 options:MTLResourceStorageModeShared];
    id<MTLTexture> rt = nil;
    if (frag) {
      MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
      rd.vertexFunction = fns[@"tt_vs"]; rd.fragmentFunction = F;
      rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
      id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
      if (!ps) { fprintf(stderr, "tt_capture: %s: %s\n", c->fn, e.description.UTF8String); return 1; }
      MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                      width:c->ow height:c->oh mipmapped:NO];
      rtd.usage = MTLTextureUsageRenderTarget; rtd.storageMode = MTLStorageModeShared;
      rt = [d newTextureWithDescriptor:rtd];
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      [re setFragmentTexture:t atIndex:0];
      if (c->smp >= 0) [re setFragmentSamplerState:sampler(d, c->smp) atIndex:0];
      [re setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
    } else {
      id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:F error:&e];
      if (!ps) { fprintf(stderr, "tt_capture: %s: %s\n", c->fn, e.description.UTF8String); return 1; }
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:ps];
      [ce setTexture:t atIndex:0];
      [ce setBuffer:o offset:0 atIndex:0];
      [ce setBytes:&prm length:sizeof(prm) atIndex:1];
      if (c->smp >= 0) [ce setSamplerState:sampler(d, c->smp) atIndex:0];
      [ce dispatchThreads:MTLSizeMake(c->ow, c->oh, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
      [ce endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) { fprintf(stderr, "tt_capture: %s: %s\n", c->fn, cb.error.description.UTF8String); return 1; }
    NSData *ref;
    if (write) {
      NSMutableData *after = [NSMutableData dataWithLength:px.length];
      tex_io(t, c, after.mutableBytes, 0);
      ref = after;
    } else {
      if (rt) [rt getBytes:o.contents bytesPerRow:c->ow * 16 fromRegion:MTLRegionMake2D(0, 0, c->ow, c->oh) mipmapLevel:0];
      ref = [NSData dataWithBytes:o.contents length:c->ow * c->oh * 16];
    }
    NSString *base = [NSString stringWithFormat:@"%s_t%d_pf%d_%s", c->fn, c->type, c->pf, c->smp >= 0 ? kTtSmp[c->smp].name : "nosmp"];
    const int dup = [seen[base] intValue];
    seen[base] = @(dup + 1);
    NSString *cn = dup ? [NSString stringWithFormat:@"%@_%d", base, dup] : base;
    [[NSString stringWithFormat:@"%s %d %d %u %d %d %d %d %d %.9g %.9g %d %d %d %d %d\n", c->fn, c->type, c->pf, bpp_of(c->pf),
                                c->w, c->h, c->n, c->levels, c->smp, c->a, c->b, c->ow, c->oh0, c->oh, frag, write]
        writeToFile:[cn stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [px writeToFile:[cn stringByAppendingString:@".tex"] atomically:NO];
    [ref writeToFile:[cn stringByAppendingString:@".ref"] atomically:NO];
    if (frag && (strstr(c->fn, "anisoc") || (c->smp >= 0 && kTtSmp[c->smp].aniso > 1))) {
      /* the isotropic twin (2v): the same footprint through miplinear_repeat */
      MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
      rd.vertexFunction = fns[@"tt_vs"]; rd.fragmentFunction = fns[@"tt_fs_aniso_2d"];
      rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
      id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLCommandBuffer> cb2 = [q commandBuffer];
      id<MTLRenderCommandEncoder> re = [cb2 renderCommandEncoderWithDescriptor:rp];
      [re setRenderPipelineState:ps];
      [re setFragmentTexture:t atIndex:0];
      [re setFragmentSamplerState:sampler(d, TT_SMP_ISO) atIndex:0];
      [re setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
      [cb2 commit];
      [cb2 waitUntilCompleted];
      NSMutableData *iso = [NSMutableData dataWithLength:c->ow * c->oh * 16];
      [rt getBytes:iso.mutableBytes bytesPerRow:c->ow * 16 fromRegion:MTLRegionMake2D(0, 0, c->ow, c->oh) mipmapLevel:0];
      [iso writeToFile:[cn stringByAppendingString:@".iso"] atomically:NO];
    }
    [cases appendFormat:@"%@\n", cn];
    ++n;
  }
  [cases writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("tt_capture: %d cases written (1D, 1D array, 2D array, 3D, cube, cube array, depth; reads, samples, gathers, comparisons, writes, sizes)\n", n);
  return 0;
}}
