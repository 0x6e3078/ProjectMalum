/* SPDX-License-Identifier: MIT */
#ifndef MALI_SHADER_CACHE_H
#define MALI_SHADER_CACHE_H

#include "air2nir.h"

struct disk_cache;

/* Where translations are kept from now on, NULL for nowhere. The cache must outlive every translation. */
void mali_shader_cache_use(struct disk_cache *cache);
bool mali_cache_directory(char *path, size_t size, const char *base, const char *id);
/* Translations that came from there. */
uint64_t mali_shader_cache_hits(void);

/* A name for everything the translation of a shader depends on. */
void mali_air_key(unsigned char out[32], const void *bitcode, size_t size, const char *name,
                  const struct mf_air_constants *constants, const struct mf_air_linked_function *linked,
                  unsigned linked_count, const struct mf_air_varyings *varyings);

/* mf_air_to_nir_linked(), or what it returned the last time for the same input. Mesa's own cache holds only what comes
 * after: machine code for a NIR shader. Translating AIR to NIR takes longer than that, and WindowServer waits for it. */
struct nir_shader *mali_air_to_nir_cached(const void *bitcode, size_t size, const char *name,
                                          const struct mf_air_constants *constants,
                                          const struct mf_air_linked_function *linked, unsigned linked_count,
                                          struct mf_air_varyings *varyings, struct mf_air_info *info,
                                          char *err, size_t err_size);

#endif
