/*
 * Project Malum — airspec: translate one function of a .metallib with the function constants a
 * pipeline specialized it with, as CoreAnimation does for its uber-shaders (fixed_vert_*, fixed_frag_*).
 * SPDX-License-Identifier: MIT
 *
 *   airspec FILE.metallib FUNCTION [INDEX=HEX ...]   print the specialized NIR
 *   airspec --decl FILE.metallib FUNCTION            list the constants the module declares
 *
 * HEX is the constant's bytes as the capture plug-in logs them (little-endian, first byte first).
 * Uses the AIR front end of HakiOS (MIT, via DarwinTV's port in src/compiler/air).
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nir.h"
#include "nir_air.h"
#include "util/ralloc.h"

static const nir_shader_compiler_options opts = {.lower_fdiv = false};

static uint64_t hex_le(const char *h, uint64_t more[3]) {
    uint8_t b[32] = {0};
    size_t n = strlen(h) / 2;
    if (n > sizeof(b)) n = sizeof(b);
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(h + 2 * i, "%2x", &v);
        b[i] = (uint8_t)v;
    }
    uint64_t w[4] = {0};
    memcpy(w, b, sizeof(w));
    more[0] = w[1];
    more[1] = w[2];
    more[2] = w[3];
    return w[0];
}

int main(int argc, char **argv) {
    int decl = argc > 1 && !strcmp(argv[1], "--decl");
    int a = decl ? 2 : 1;
    if (argc < a + 2) {
        fprintf(stderr, "usage: airspec [--decl] FILE.metallib FUNCTION [INDEX=HEX ...]\n");
        return 2;
    }
    int fd = open(argv[a], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        perror(argv[a]);
        return 1;
    }
    void *data = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    glsl_type_singleton_init_or_ref();
    void *ctx = ralloc_context(NULL);
    struct air_metallib lib;
    const char *err = NULL;
    if (!air_metallib_parse(ctx, data, (size_t)st.st_size, &lib, &err)) {
        fprintf(stderr, "airspec: %s\n", err ? err : "not a metallib");
        return 1;
    }
    const struct air_metallib_function *f = NULL;
    for (unsigned i = 0; i < lib.num_functions; i++)
        if (!strcmp(lib.functions[i].name, argv[a + 1])) f = &lib.functions[i];
    if (!f) {
        fprintf(stderr, "airspec: no function %s\n", argv[a + 1]);
        return 1;
    }
    struct air_constant_value *declared = NULL;
    unsigned nd = air_module_function_constants(ctx, f->bitcode, f->bitcode_size, &declared);
    if (decl) {
        for (unsigned i = 0; i < nd; i++)
            printf("constant index=%u\n", declared[i].index);
        printf("declared=%u\n", nd);
        return 0;
    }
    unsigned ng = (unsigned)(argc - (a + 2));
    struct air_constant_value *cv = rzalloc_array(ctx, struct air_constant_value, ng + nd + 1);
    unsigned n = 0;
    for (unsigned i = 0; i < ng; i++) {
        const char *arg = argv[a + 2 + i];
        const char *eq = strchr(arg, '=');
        if (!eq) continue;
        cv[n].index = (unsigned)strtoul(arg, NULL, 10);
        cv[n].bits = hex_le(eq + 1, cv[n].more);
        n++;
    }
    /* every declared constant the pipeline did not set reads as zero and "not defined" */
    for (unsigned i = 0; i < nd; i++) {
        int given = 0;
        for (unsigned k = 0; k < ng; k++)
            given |= cv[k].index == declared[i].index;
        if (!given) {
            cv[n] = declared[i];
            cv[n].undefined = true;
            n++;
        }
    }
    struct air_to_nir_options o = {.constants = cv, .num_constants = n};
    struct air_shader_info info;
    nir_shader *s = air_to_nir(ctx, f->bitcode, f->bitcode_size, f->name, &o, &opts, &info, &err);
    if (!s) {
        fprintf(stderr, "airspec: %s: %s\n", f->name, err ? err : "translate failed");
        return 1;
    }
    unsigned instrs = 0;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) instrs++;
        }
    }
    nir_print_shader(s, stdout);
    fprintf(stderr, "airspec: %s stage=%s constants_given=%u declared=%u nir_instrs=%u\n", f->name,
            mesa_shader_stage_name(s->info.stage), ng, nd, instrs);
    return 0;
}
