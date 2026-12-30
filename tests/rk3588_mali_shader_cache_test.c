/* SPDX-License-Identifier: MIT */
/* What comes back from the disk is what the translator made, and only for the same input.
 *
 * Usage: rk3588_mali_shader_cache_test <vs.air> <fs_tex.air> [others are ignored]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_serialize.h"
#include "mali_shader_cache.h"
#include "util/blob.h"
#include "util/disk_cache.h"

#include "rk3588_mali_test.h"

/* CHECK returns from main(). */
#define MUST(cond)                                                                                           \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

struct result {
    struct mf_air_info info;
    struct mf_air_varyings vary;
    struct blob nir;
};

static struct result translate(const void *air, size_t size, const char *name,
                               const struct mf_air_constants *constants, const struct mf_air_varyings *in) {
    struct result r;
    memset(&r, 0, sizeof(r));
    if (in) r.vary = *in;
    char err[256] = "";
    struct nir_shader *nir =
        mali_air_to_nir_cached(air, size, name, constants, NULL, 0u, &r.vary, &r.info, err, sizeof(err));
    if (!nir) fprintf(stderr, "%s: %s\n", name, err);
    MUST(nir);
    nir_validate_shader(nir, "after the cache");
    blob_init(&r.nir);
    nir_serialize(&r.nir, nir, false);
    ralloc_free(nir);
    return r;
}

static bool same(const struct result *a, const struct result *b) {
    return a->nir.size == b->nir.size && !memcmp(a->nir.data, b->nir.data, a->nir.size) &&
           !memcmp(&a->info, &b->info, sizeof(a->info)) && !memcmp(&a->vary, &b->vary, sizeof(a->vary));
}

int main(int argc, char **argv) {
    MUST(argc >= 3);
    glsl_type_singleton_init_or_ref();
    char dir[] = "/tmp/malum-shader-cache.XXXXXX";
    char path[256];
    MUST(mkdtemp(dir));
    MUST(!mali_cache_directory(path, sizeof(path), dir, ".."));
    MUST(!mali_cache_directory(path, sizeof(path), dir, "a/b"));
    MUST(!mali_cache_directory(path, 4, dir, "extension"));
    snprintf(path, sizeof(path), "%s/link", dir);
    MUST(!symlink(dir, path) && !mali_cache_directory(path, sizeof(path), dir, "link"));
    MUST(mali_cache_directory(path, sizeof(path), dir, "extension"));
    MUST(mali_cache_directory(path, sizeof(path), dir, "extension"));
    MUST(!setenv("MESA_SHADER_CACHE_DIR", path, 1));
    struct disk_cache *cache = disk_cache_create("Mali-G610", "test", 0u);
    MUST(cache);
    size_t vs_size, fs_size;
    void *vs = read_file_all(argv[1], &vs_size), *fs = read_file_all(argv[2], &fs_size);
    MUST(vs && fs);

    struct result plain_vs = translate(vs, vs_size, "vs_main", NULL, NULL);
    struct result plain_fs = translate(fs, fs_size, "fs_tex", NULL, &plain_vs.vary);

    /* The first time fills the cache, the second reads it. */
    mali_shader_cache_use(cache);
    for (int i = 0; i < 2; ++i) {
        struct result v = translate(vs, vs_size, "vs_main", NULL, NULL);
        struct result f = translate(fs, fs_size, "fs_tex", NULL, &v.vary);
        MUST(same(&v, &plain_vs) && same(&f, &plain_fs));
        blob_finish(&v.nir);
        blob_finish(&f.nir);
        disk_cache_wait_for_idle(cache);
        MUST(mali_shader_cache_hits() == 2u * (unsigned)i);
    }

    /* Another bitcode is another shader. This one doesn't translate, so an answer would be the wrong one. */
    char err[256];
    struct mf_air_info info;
    struct mf_air_varyings vary;
    char *broken = malloc(vs_size);
    memcpy(broken, vs, vs_size);
    memset(broken, 0, vs_size < 64u ? vs_size : 64u);
    memset(&vary, 0, sizeof(vary));
    MUST(!mali_air_to_nir_cached(broken, vs_size, "vs_main", NULL, NULL, 0u, &vary, &info, err, sizeof(err)));
    /* Another name, other constants and other varyings are other shaders. */
    MUST(!mali_air_to_nir_cached(vs, vs_size, "vs_mail", NULL, NULL, 0u, &vary, &info, err, sizeof(err)));
    struct mf_air_constants constants;
    memset(&constants, 0, sizeof(constants));
    struct result c = translate(vs, vs_size, "vs_main", &constants, NULL);
    blob_finish(&c.nir);
    MUST(mali_shader_cache_hits() == 2u);

    blob_finish(&plain_vs.nir);
    blob_finish(&plain_fs.nir);
    mali_shader_cache_use(NULL);
    disk_cache_destroy(cache);
    free(broken);
    free(vs);
    free(fs);
    char command[128];
    snprintf(command, sizeof(command), "rm -rf %s", dir);
    MUST(!system(command));
    glsl_type_singleton_decref();
    puts("ALL PASS: shader cache");
    return 0;
}
