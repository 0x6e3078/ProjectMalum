#pragma once
#include "compiler/nir/nir.h"

// A sampler can select other levels even when its explicit input is zero.
// Only texel fetches with a known scalar LOD can use a base-only shadow.
static inline bool fetches_base_level(const nir_tex_instr *t) {
    if (t->op != nir_texop_txf) return false;
    const int i = nir_tex_instr_src_index(t, nir_tex_src_lod);
    if (i < 0) return false;
    const nir_src lod = t->src[i].src;
    return lod.ssa->num_components == 1 && lod.ssa->bit_size == 32 && nir_src_is_const(lod) &&
           nir_src_as_uint(lod) == 0;
}
