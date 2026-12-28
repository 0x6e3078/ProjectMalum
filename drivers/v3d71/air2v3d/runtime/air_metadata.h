/* air_metadata.h - access to the metadata of an AIR module, and Metal's numbers for its types. */
#ifndef AIR_METADATA_H
#define AIR_METADATA_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/Core.h>

/* MTLDataType */
enum {
    DT_NONE = 0,
    DT_STRUCT = 1,
    DT_ARRAY = 2,
    DT_FLOAT = 3,
    DT_FLOAT2X2 = 7,
    DT_HALF = 16,
    DT_HALF2X2 = 20,
    DT_INT = 29,
    DT_UINT = 33,
    DT_SHORT = 37,
    DT_USHORT = 41,
    DT_CHAR = 45,
    DT_UCHAR = 49,
    DT_BOOL = 53,
    DT_TEXTURE = 58,
    DT_SAMPLER = 59,
    DT_POINTER = 60,
    DT_VOID = 61,
    DT_LONG = 81,
    DT_ULONG = 85,
    DT_BFLOAT = 121,
};

#define MAX_OPS 64

static inline unsigned md_ops(LLVMValueRef node, LLVMValueRef *ops) {
    if (!node || !LLVMIsAMDNode(node)) return 0;
    const unsigned total = LLVMGetMDNodeNumOperands(node);
    if (total > MAX_OPS) {
        LLVMValueRef *tmp = malloc(total * sizeof(*tmp));
        if (!tmp) return 0;
        LLVMGetMDNodeOperands(node, tmp);
        memcpy(ops, tmp, MAX_OPS * sizeof(*ops));
        free(tmp);
        return MAX_OPS;
    }
    LLVMGetMDNodeOperands(node, ops);
    return total;
}

static inline const char *md_str(LLVMValueRef v) {
    unsigned len;
    return v && LLVMIsAMDString(v) ? LLVMGetMDString(v, &len) : NULL;
}

static inline int md_is(LLVMValueRef v, const char *s) {
    const char *t = md_str(v);
    return t && !strcmp(t, s);
}

static inline int64_t md_int(LLVMValueRef v, int64_t dflt) {
    return v && LLVMIsAConstantInt(v) ? LLVMConstIntGetSExtValue(v) : dflt;
}

/* the name of a metadata node's function operand */
static inline const char *function_name(LLVMValueRef v, size_t *len) {
    while (v && LLVMIsAConstantExpr(v))
        v = LLVMGetOperand(v, 0);
    if (!v || !LLVMIsAFunction(v)) return NULL;
    return LLVMGetValueName2(v, len);
}

#endif
