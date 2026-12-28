#pragma once
#include <stdbool.h>
#include "mfcs.h"

// A single-level image needs a full tiled copy before filtered hardware
// sampling. For a small number of invocations that copy can cost more than
// the entire dispatch. Base the decision on the unpadded source footprint.
// This is a cost estimate, not a bound on the shader's memory accesses.
static inline bool prefer_raster_reads(const struct mfcs_texture *src, const uint32_t groups[3],
                                       const uint32_t local[3], const uint32_t *threads) {
    if (src->kind != MFCS_TEX_2D || src->layers > 1 || src->levels > 1) return false;
    const uint64_t pixels = (uint64_t)src->width * src->height;
    if (pixels < (1u << 20)) return false;

    const uint64_t x = threads ? threads[0] : (uint64_t)groups[0] * local[0];
    const uint64_t y = threads ? threads[1] : (uint64_t)groups[1] * local[1];
    const uint64_t z = threads ? threads[2] : (uint64_t)groups[2] * local[2];
    // Leave headroom for four-tap filtering and repeated reads. Use
    // division so the product of very large group counts cannot wrap.
    return z == 1 && x && y && x <= pixels / 16 / y;
}

// A texture slot can appear in more than one instruction, including
// sampled and unfiltered uses. Once a fetch is unknown it remains so for
// the entire compiled variant, irrespective of lowering order.
struct compute_fetches {
    uint32_t base, other;
};

static inline void record_fetch(struct compute_fetches *uses, unsigned slot, bool constant_zero) {
    if (constant_zero)
        uses->base |= 1u << slot;
    else
        uses->other |= 1u << slot;
}

// Keep backing memory shared with another active binding on its existing
// path. In particular a sampler may need a full copy of the same view.
static inline bool base_copy_only(struct compute_fetches uses, unsigned slot,
                                  const struct mfcs_bindings *bind, uint32_t active_textures,
                                  uint32_t written_buffers) {
    const struct mfcs_texture *src = &bind->textures[slot];
    const uint32_t bit = 1u << slot;
    if (!(uses.base & ~uses.other & bit) || src->kind != MFCS_TEX_2D || src->layers > 1 || src->levels <= 1 ||
        src->levels > MFCS_MAX_LEVELS || !src->handle)
        return false;
    for (unsigned i = 0; i < MFCS_MAX_TEXTURES; ++i)
        if (i != slot && (active_textures & (1u << i)) && bind->textures[i].handle == src->handle)
            return false;
    for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i)
        if ((written_buffers & (1u << i)) && bind->buffers[i].handle == src->handle) return false;
    return true;
}
