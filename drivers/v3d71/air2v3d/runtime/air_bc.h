/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */
/* BC block compression: one texel out of its block of 4 x 4, for the texture reads that V3D's texture unit
 * does not make (it has BC1 to BC3, in 2D textures). */
#ifndef MF_AIR_BC_H
#define MF_AIR_BC_H

#include "compiler/nir/nir_builder.h"

/* 'kind': 1 to 5 for BC1 to BC5. 'is_signed': the snorm forms of BC4 and BC5. 'block': its 2 (BC1, BC4) or 4 words.
 * 'x', 'y': the texel in the block, 0 to 3. The result has 4 channels; sRGB values stay encoded. */
nir_def *mf_bc_texel(nir_builder *b, unsigned kind, bool is_signed, nir_def *block, nir_def *x, nir_def *y);

#endif
