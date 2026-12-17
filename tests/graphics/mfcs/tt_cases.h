/* Samplers of tt_capture.m / test_mfcs test_texture_types (MTL enum values) */
#ifndef TT_CASES_H
#define TT_CASES_H
struct tt_sampler {
   unsigned char min, mag, mip, s, t, r, border, compare;   /* compare: MTLCompareFunction, 0 = none */
   const char *name;
   /* 2v: lod 1 = lodMinClamp / lodMaxClamp are lmin / lmax (else 0 / FLT_MAX); maxAnisotropy */
   unsigned char lod;
   float lmin, lmax;
   unsigned char aniso;
};
static const struct tt_sampler kTtSmp[] = {
   { 0, 0, 0, 0, 0, 0, 0, 0, "nearest_edge" },
   { 1, 1, 0, 0, 0, 0, 0, 0, "linear_edge" },
   { 1, 1, 0, 2, 2, 2, 0, 0, "linear_repeat" },
   { 1, 1, 0, 4, 4, 4, 0, 0, "linear_zero" },
   { 0, 0, 0, 3, 3, 3, 0, 0, "nearest_mirror" },
   { 1, 1, 0, 5, 5, 5, 2, 0, "linear_white" },
   { 1, 1, 2, 0, 0, 0, 0, 0, "linear_miplinear" },
   { 0, 0, 1, 2, 2, 2, 0, 0, "nearest_mipnearest_repeat" },
   { 1, 1, 0, 0, 0, 0, 0, 1, "linear_less" },
   { 0, 0, 0, 0, 0, 0, 0, 6, "nearest_gequal" },
   { 1, 1, 0, 4, 4, 4, 0, 3, "linear_zero_lequal" },
   { 1, 1, 0, 0, 0, 2, 0, 0, "linear_edge_rrepeat" },
   /* 12.. (2v): LOD clamps and anisotropy, repeat addressing */
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_min1_5", 1, 1.5f, 3.40282347e38f, 0 },
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_max2_5", 1, 0.0f, 2.5f, 0 },
   { 1, 1, 1, 2, 2, 2, 0, 0, "mipnearest_1_5to2_5", 1, 1.5f, 2.5f, 0 },
   { 0, 1, 2, 2, 2, 2, 0, 0, "minnear_maglin_min1_5", 1, 1.5f, 3.40282347e38f, 0 },
   { 0, 1, 0, 2, 2, 2, 0, 0, "notmip_minnear_maglin_min1_5", 1, 1.5f, 3.40282347e38f, 0 },
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_min3_max1", 1, 3.0f, 1.0f, 0 },
   { 1, 0, 2, 2, 2, 2, 0, 0, "minlin_magnear_max0", 1, 0.0f, 0.0f, 0 },
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_repeat", 0, 0, 0, 0 },
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_aniso16", 0, 0, 0, 16 },
   { 1, 1, 2, 2, 2, 2, 0, 0, "miplinear_aniso4", 0, 0, 0, 4 },
};
#define TT_SMP_ISO 19   /* the anisotropic samplers' isotropic twin (tt_capture writes <case>.iso with it) */
#define TT_NSMP (sizeof(kTtSmp) / sizeof(kTtSmp[0]))
#endif
