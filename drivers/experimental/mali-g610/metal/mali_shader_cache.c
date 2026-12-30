/* SPDX-License-Identifier: MIT */
/* AIR -> NIR translations kept on disk between starts of a program, in the cache that Mesa opened. Mesa puts the UUID
 * of this plug-in into every key, so another build never sees them. */
#include "mali_shader_cache.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_serialize.h"
#include "util/blob.h"
#include "util/disk_cache.h"
#include "util/mesa-blake3.h"

static struct disk_cache *_Atomic g_cache = NULL;
static _Atomic uint64_t g_hits = 0u;

/* Where Metal keeps its own shaders: a program in a sandbox, WindowServer too, may write there, and not in Mesa's
 * ~/.cache. Mesa ties what it stores to the UUID of this plug-in. False: no such folder, or the user has chosen one. */
bool mali_cache_directory(char *path, size_t size, const char *base, const char *id) {
    if (!base || base[0] != '/' || !id || !*id || strchr(id, '/') || !strcmp(id, ".") || !strcmp(id, ".."))
        return false;
    const char *const parts[] = {id, "com.apple.metal", "malum"};
    int used = snprintf(path, size, "%s", base);
    for (unsigned i = 0u; i < 3u; ++i) {
        if (used < 0 || (size_t)used >= size) return false;
        const int more =
            snprintf(path + used, size - (size_t)used, "%s%s", path[used - 1] == '/' ? "" : "/", parts[i]);
        if (more < 0 || (size_t)more >= size - (size_t)used) return false;
        used += more;
        if (mkdir(path, 0700) && errno != EEXIST) return false;
        struct stat st;
        if (lstat(path, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022))
            return false;
    }
    return !access(path, W_OK | X_OK);
}

void mali_shader_cache_use(struct disk_cache *cache) {
    atomic_store(&g_cache, cache);
}
uint64_t mali_shader_cache_hits(void) {
    return atomic_load(&g_hits);
}

static void add(struct mesa_blake3 *h, const void *data, size_t size) {
    const uint64_t length = data ? size : UINT64_MAX; /* nothing and an empty input are two things */
    _mesa_blake3_update(h, &length, sizeof(length));
    if (data && size) _mesa_blake3_update(h, data, size);
}

static struct nir_shader *load(struct disk_cache *cache, const cache_key key,
                               struct mf_air_varyings *varyings, struct mf_air_info *info) {
    size_t size = 0u;
    void *data = disk_cache_get(cache, key, &size);
    if (!data) return NULL;
    struct blob_reader r;
    blob_reader_init(&r, data, size);
    struct mf_air_info kept_info;
    struct mf_air_varyings *kept = varyings ? malloc(sizeof(*kept)) : NULL;
    struct nir_shader *nir = NULL;
    if (kept || !varyings) {
        blob_copy_bytes(&r, &kept_info, sizeof(kept_info));
        if (kept) blob_copy_bytes(&r, kept, sizeof(*kept));
        if (!r.overrun) nir = nir_deserialize(NULL, mf_nir_options(NULL), &r);
        if (nir && (r.overrun || r.current != r.end)) {
            ralloc_free(nir);
            nir = NULL;
        }
    }
    if (nir) {
        *info = kept_info;
        if (kept) *varyings = *kept;
    }
    free(kept);
    free(data);
    return nir;
}

static void store(struct disk_cache *cache, const cache_key key, const struct nir_shader *nir,
                  const struct mf_air_varyings *varyings, const struct mf_air_info *info) {
    struct blob b;
    blob_init(&b);
    blob_write_bytes(&b, info, sizeof(*info));
    if (varyings) blob_write_bytes(&b, varyings, sizeof(*varyings));
    nir_serialize(&b, nir, false);
    if (!b.out_of_memory) disk_cache_put(cache, key, b.data, b.size, NULL);
    blob_finish(&b);
}

void mali_air_key(unsigned char out[32], const void *bitcode, size_t size, const char *name,
                  const struct mf_air_constants *constants, const struct mf_air_linked_function *linked,
                  unsigned linked_count, const struct mf_air_varyings *varyings) {
    struct mesa_blake3 h;
    blake3_hash digest;
    _mesa_blake3_init(&h);
    add(&h, "malum air", 9u);
    add(&h, bitcode, size);
    add(&h, name, strlen(name));
    add(&h, constants, sizeof(*constants));
    add(&h, varyings, sizeof(*varyings));
    for (unsigned i = 0u; i < linked_count; ++i) {
        add(&h, linked[i].name, strlen(linked[i].name));
        add(&h, linked[i].bitcode, linked[i].size);
    }
    _mesa_blake3_final(&h, digest);
    _Static_assert(sizeof(digest) == 32, "the size of a BLAKE3 digest");
    memcpy(out, digest, sizeof(digest));
}

struct nir_shader *mali_air_to_nir_cached(const void *bitcode, size_t size, const char *name,
                                          const struct mf_air_constants *constants,
                                          const struct mf_air_linked_function *linked, unsigned linked_count,
                                          struct mf_air_varyings *varyings, struct mf_air_info *info,
                                          char *err, size_t err_size) {
    struct disk_cache *const cache = atomic_load(&g_cache);
    cache_key key;
    if (cache) {
        unsigned char digest[32];
        mali_air_key(digest, bitcode, size, name, constants, linked, linked_count, varyings);
        disk_cache_compute_key(cache, digest, sizeof(digest), key);
        struct nir_shader *kept = load(cache, key, varyings, info);
        if (kept) {
            atomic_fetch_add(&g_hits, 1u);
            return kept;
        }
    }
    struct nir_shader *nir = mf_air_to_nir_linked(NULL, bitcode, size, name, constants, linked, linked_count,
                                                  varyings, info, err, err_size);
    if (nir && cache) store(cache, key, nir, varyings, info);
    return nir;
}
