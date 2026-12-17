/* Texture swizzle cases shared by tests/mfcs/swz_capture.m (Apple's output) and test_mfcs
 * test_swizzle (V3D). */
#ifndef SWZ_CASES_H
#define SWZ_CASES_H
#include <stdint.h>
#define SWZ_W 8
#define SWZ_H 6
#define SWZ_OW 14   /* sample / frag output: partly outside the texture */
#define SWZ_OH 11
static const struct { unsigned pf, bpp, nc; const char *name; } kSwzFmt[] = {
   { 70, 4, 4, "rgba8" }, { 80, 4, 4, "bgra8" }, { 1, 1, 1, "a8" }, { 10, 1, 1, "r8" }, { 30, 2, 2, "rg8" },
   { 115, 8, 4, "rgba16f" }, { 125, 16, 4, "rgba32f" }, { 110, 8, 4, "rgba16" },
};
#define SWZ_NFMT (sizeof(kSwzFmt) / sizeof(kSwzFmt[0]))
/* MTLTextureSwizzleChannels: red | green << 8 | blue << 16 | alpha << 24 (0 zero, 1 one, 2..5 R..A) */
static const uint32_t kSwz[] = { 0x05040302u, 0x05020304u, 0x01020202u, 0x03050100u, 0x02030405u };
#define SWZ_NSWZ (sizeof(kSwz) / sizeof(kSwz[0]))
/* linear, MTLSamplerAddressMode, MTLSamplerBorderColor */
static const struct { unsigned linear, addr, border; } kSwzSmp[] = {
   { 0, 4, 0 }, { 1, 0, 0 }, { 1, 5, 2 }, { 0, 2, 0 },
};
#define SWZ_NSMP (sizeof(kSwzSmp) / sizeof(kSwzSmp[0]))
#endif
