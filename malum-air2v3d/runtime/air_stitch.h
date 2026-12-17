/* air_stitch.h - reflection from AIR: [[stitchable]] functions, function constants.
 *
 * Metal asks the device's compiler for the argument and return-type reflection of a
 * stitchable function (-[MTLCompiler reflectionWithFunction:options:sync:completionHandler:]
 * with option 0x20000000, used by -[_MTLFunction arguments] / -returnType). Apple's GPU
 * compilers answer with a serialised "MTLPSBIN" record inside a compiler-reply header, which
 * Metal.framework's MTLStitchingReflectionDeserializer turns into MTLBinding / MTLType objects.
 *
 * mf_air_stitching_reflection builds that record from what the record describes: the
 * function's own AIR metadata (!air.visible -> !"air.stitching_info", whose stitching types
 * carry every argument's name, size, alignment, element types, struct members, texture
 * kinds and address spaces). The format and the mapping were derived from Metal.framework's
 * deserializer (macOS 27.2) and are checked byte for byte against Apple's compiler output in
 * tests/test_air_stitch.c. AIR types the mapping does not know are an error (with the
 * reason), never a guess. */
#ifndef AIR_STITCH_H
#define AIR_STITCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* function: the stitchable function's name (NULL: the module's only stitchable function).
 * On success returns 0 and a malloc'ed blob in *out / *out_size (free() it). On failure
 * returns -1 with a reason in err. */
int mf_air_stitching_reflection(const void *bitcode, size_t size, const char *function, void **out,
                                size_t *out_size, char *err, size_t err_size);

/* The function constants a module declares (!air.function_constants), as Metal reports them
 * in -[MTLFunction functionConstantsDictionary]: name, index, MTLDataType, required. */
#define MF_AIR_FC_NAME_MAX 64
struct mf_air_fc_decl {
    char name[MF_AIR_FC_NAME_MAX];
    unsigned index;
    unsigned data_type; /* MTLDataType */
    unsigned size;      /* bytes of the value (vectors packed) */
    int required;
};
/* Returns the number of declarations (at most max are stored in out), or -1 with a reason. */
int mf_air_function_constant_decls(const void *bitcode, size_t size, struct mf_air_fc_decl *out, int max,
                                   char *err, size_t err_size);
/* MTLDataType and value size of an AIR function-constant type name ("uchar4", "float", ...);
 * 0 if the type is not one Metal's function constants have. */
unsigned mf_air_fc_type(const char *type_name, unsigned *size);
/* Value size of a MTLDataType a function constant can have; 0 for other types. */
unsigned mf_air_fc_dt_size(unsigned data_type);
/* One MTLFunctionConstantValues entry: by name (name non-NULL and non-empty) or by index. */
struct mf_air_fc_value {
    const char *name;
    int index;
    unsigned data_type; /* MTLDataType it was given as */
    unsigned size;      /* bytes at 'bytes' */
    const void *bytes;
};
/* The values of a MTLFunctionConstantValues for the function constants a module declares, as
 * Metal specialises a function: each value goes to the index the AIR declares for its name (or
 * its index); values for constants the module does not declare are ignored; a value whose type
 * differs from the declaration, or a required constant without a value, is an error. Fills
 * set[2] (bit i: index i has a value) and bytes[i] (raw, zero padded). count 0: nothing is set
 * (an unspecialised function). Returns 0, or -1 with a reason. */
int mf_air_resolve_constants(const void *bitcode, size_t size, const struct mf_air_fc_value *values,
                             int count, uint64_t set[2], unsigned char bytes[128][16], char *err,
                             size_t err_size);

#ifdef __cplusplus
}
#endif

#endif
