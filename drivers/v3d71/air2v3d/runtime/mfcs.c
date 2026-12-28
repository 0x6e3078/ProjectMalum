/* mfcs.c - Metal compute pipelines from AIR on V3D 7.1 (CSD). See mfcs.h.
 *
 * One translation unit: the parts at the end are not compiled on their own. They share static state and
 * functions, and tests include this file to reach those. The order matters. */
#include "mfcs.h"
#include "texture_access.h"

#include <pthread.h>
#include <pthread/qos.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <time.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air2nir.h"
#include "mfv3d.h"
#include "mfv3d_iokit.h"
#include "mfws.h"

#include "compiler/nir/nir.h"
#include "texel_fetch.h"
#include "compiler/nir/nir_serialize.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"
#include "compiler/nir/nir_control_flow.h"
#include "compiler/nir/nir_format_convert.h"
#include "util/hash_table.h"
#include "util/mesa-blake3.h"
#include "util/blend.h"
#include "broadcom/common/v3d_tiling.h"
#include "util/box.h"
#include "util/half_float.h"

#define MFCS_PARAM_UBO 31     /* NIR UBO index of mfcs' parameter block */
#define MFCS_TEX_SSBO_BASE 32 /* NIR SSBO index of texture slot 0's memory */
#define PARAM_GRID 0          /* uvec3 thread count */
#define PARAM_TEX 16          /* per texture slot: width, height, pitch, max_level */
#define PARAM_BYTES (PARAM_TEX + 16 * MFCS_MAX_TEXTURES)
#define CS_PARAM_IB PARAM_BYTES             /* uvec2(imageblock_w, imageblock_h), = MF_AIR_IB_PARAM_OFF */
#define CS_PARAM_TEX_MIP (CS_PARAM_IB + 16) /* per slot t, level l: w, h, pitch, rel_off */
#define CS_PARAM_TEX_LAYERS                                                                                  \
    (CS_PARAM_TEX_MIP + 16 * MFCS_MAX_TEXTURES * MFCS_MAX_LEVELS)  /* per slot: images */
#define CS_PARAM_TG (CS_PARAM_TEX_LAYERS + 16 * MFCS_MAX_TEXTURES) /* per [[threadgroup(n)]]: offset */
#define CS_PARAM_BYTES (CS_PARAM_TG + 4 * MFCS_MAX_TG_BUFFERS + 4)
/* render stages: images per level in the 4th word of the PARAM_TEX slot (level 0 only) */
#define CS_ZERO_BYTES (4u << 10) /* zeroes for declared buffers that are not bound */
#define SCRATCH_SIZE (64u << 10) /* parameter block + setBytes data, per dispatch */
#define V3D_MAX_WG 256u
#define MFCS_MAX_COARSEN_WG 1024u

_Static_assert(CS_PARAM_TG == MF_AIR_TG_PARAM_OFF && MFCS_MAX_TG_BUFFERS == MF_AIR_MAX_TG_BUFFERS,
               "threadgroup buffer offsets: air2nir and mfcs disagree");
_Static_assert(MFCS_PARAM_UBO == MF_AIR_IB_PARAM_UBO && CS_PARAM_IB == MF_AIR_IB_PARAM_OFF,
               "imageblock param UBO layout must match air2nir.h");
_Static_assert(PARAM_GRID == MF_AIR_GRID_PARAM_OFF && CS_PARAM_BYTES <= MF_AIR_GROUP_PARAM_OFF,
               "dispatch size parameters must match air2nir.h");

#include "mfcs/state.inc"
#include "mfcs/formats.inc"
#include "mfcs/compute_pipelines.inc"
#include "mfcs/texture_memory.inc"
#include "mfcs/texture_tmu.inc"
#include "mfcs/coarsen.inc"
#include "mfcs/imageblock.inc"
#include "mfcs/compute_dispatch.inc"
#include "mfcs/render_state.inc"
#include "mfcs/render_pipelines.inc"
#include "mfcs/render_variants.inc"
#include "mfcs/render_background.inc"
#include "mfcs/render_pass.inc"
#include "mfcs/shadow_cache.inc"
#include "mfcs/frame_log.inc"
#include "mfcs/render_jobs.inc"
#include "mfcs/render_draw.inc"
