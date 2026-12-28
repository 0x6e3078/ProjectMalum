#pragma once

#include "nir_builder.h"

/* Apple's GPUs draw into layer 0 for every number the pass has no layer for, up to 2^32 - 1 (measured on the M1).
 * The V3D compiler does the same, but compares with a sign, so the upper half becomes 0 here. */
static inline nir_def *mf_layer_number(nir_builder *b, nir_def *layer) {
    if (layer->bit_size != 32) layer = nir_u2u32(b, layer);
    return nir_imax(b, layer, nir_imm_int(b, 0));
}
