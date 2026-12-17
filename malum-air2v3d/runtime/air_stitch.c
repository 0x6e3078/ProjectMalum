/* air_stitch.c - reflection of [[stitchable]] functions from their AIR (see air_stitch.h).
 *
 * Record layout (all integers little-endian u32 unless noted, strings NUL-terminated):
 *
 *   compiler-reply header, 0x50 bytes:
 *     u64 0x8ef13c710 (magic Metal's _MTLNewReflectionData checks), u64 0x134b112,
 *     u64 offset 0x50, u64 length of the MTLPSBIN section,
 *     3 x (u64 offset, u64 length 0) for the sections a stitching reply does not have
 *   MTLPSBIN section (padded to 8 bytes at the end of the blob):
 *     "MTLPSBIN", version 0x20001, "" (version > 0x20000: a string),
 *     0, offset just past the argument table, argument count (arguments + 1 for the return),
 *     per argument and then the return value (name ""):
 *       name, flags 0x14, 0, 0, type info (8 x u32), [struct body]
 *     one zero u32 per entry, 0xffffffff, 0 (no extra data), 5 x 0,
 *     global bindings: offset of the section end, count 0
 *   type info: { MTLDataType, size, alignment, element MTLDataType, texture type
 *                (MTLTextureType | 0x10000 for depth textures), 0, access / address space,
 *                array length }
 *   struct body: name ("" below the top level), member count, per member:
 *     name, offset, 0xffffffff, type info, [struct body]
 *
 * The values per AIR type are those of Apple's compiler (tests/test_air_stitch.c). */
#include "air_stitch.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>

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
#define DEPTH_TEXTURE 0x10000u

struct wr {
    uint8_t *b;
    size_t n, cap;
    int oom;
    char *err;
    size_t err_size;
    int failed;
};

static void fail(struct wr *w, const char *fmt, ...) {
    if (w->failed) return;
    w->failed = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(w->err, w->err_size, fmt, ap);
    va_end(ap);
}

static void put(struct wr *w, const void *p, size_t len) {
    if (w->n + len > w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 1024;
        while (cap < w->n + len)
            cap *= 2;
        uint8_t *nb = realloc(w->b, cap);
        if (!nb) {
            w->oom = 1;
            fail(w, "out of memory");
            return;
        }
        w->b = nb;
        w->cap = cap;
    }
    memcpy(w->b + w->n, p, len);
    w->n += len;
}

static void put32(struct wr *w, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    put(w, b, 4);
}

static void put64(struct wr *w, uint64_t v) {
    put32(w, (uint32_t)v);
    put32(w, (uint32_t)(v >> 32));
}

static void putstr(struct wr *w, const char *s) {
    put(w, s ? s : "", strlen(s ? s : "") + 1);
}

static void set32(struct wr *w, size_t at, uint32_t v) {
    if (w->failed || at + 4 > w->n) return;
    w->b[at] = (uint8_t)v;
    w->b[at + 1] = (uint8_t)(v >> 8);
    w->b[at + 2] = (uint8_t)(v >> 16);
    w->b[at + 3] = (uint8_t)(v >> 24);
}

/* ---- metadata access ---- */

#define MAX_OPS 64

static unsigned md_ops(LLVMValueRef node, LLVMValueRef *ops) {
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

static const char *md_str(LLVMValueRef v) {
    unsigned len;
    return v && LLVMIsAMDString(v) ? LLVMGetMDString(v, &len) : NULL;
}

static int md_is(LLVMValueRef v, const char *s) {
    const char *t = md_str(v);
    return t && !strcmp(t, s);
}

static int64_t md_int(LLVMValueRef v, int64_t dflt) {
    return v && LLVMIsAConstantInt(v) ? LLVMConstIntGetSExtValue(v) : dflt;
}

/* the type node's tag ("air.float_type", ...) */
static const char *type_tag(LLVMValueRef t) {
    LLVMValueRef ops[MAX_OPS];
    return md_ops(t, ops) ? md_str(ops[0]) : NULL;
}

/* "air.address_space" in a type node's attribute list (operand 3); 0 (thread) if absent */
static uint32_t type_address_space(LLVMValueRef t) {
    LLVMValueRef ops[MAX_OPS], attrs[MAX_OPS], a[MAX_OPS];
    if (md_ops(t, ops) < 4) return 0;
    const unsigned na = md_ops(ops[3], attrs);
    for (unsigned i = 0; i < na; i++) {
        if (md_ops(attrs[i], a) >= 2 && md_is(a[0], "air.address_space")) return (uint32_t)md_int(a[1], 0);
    }
    return 0;
}

/* ---- types ---- */

struct scalar {
    const char *tag;
    uint32_t dt;
};
static const struct scalar kScalars[] = {
    {"air.float_type", DT_FLOAT}, {"air.half_type", DT_HALF},   {"air.int_type", DT_INT},
    {"air.uint_type", DT_UINT},   {"air.short_type", DT_SHORT}, {"air.ushort_type", DT_USHORT},
    {"air.char_type", DT_CHAR},   {"air.uchar_type", DT_UCHAR}, {"air.bool_type", DT_BOOL},
    {"air.long_type", DT_LONG},   {"air.ulong_type", DT_ULONG}, {"air.bfloat_type", DT_BFLOAT},
};

struct texkind {
    const char *tag;
    uint32_t type;
};
static const struct texkind kTextures[] = {
    {"air.texture_1d_type", 0},
    {"air.texture_1d_array_type", 1},
    {"air.texture_2d_type", 2},
    {"air.texture_2d_array_type", 3},
    {"air.texture_2d_ms_type", 4},
    {"air.texture_cube_type", 5},
    {"air.texture_cube_array_type", 6},
    {"air.texture_3d_type", 7},
    {"air.texture_2d_ms_array_type", 8},
    {"air.texture_buffer_1d_type", 9},
    {"air.depth_2d_type", 2 | DEPTH_TEXTURE},
    {"air.depth_2d_array_type", 3 | DEPTH_TEXTURE},
    {"air.depth_2d_ms_type", 4 | DEPTH_TEXTURE},
    {"air.depth_cube_type", 5 | DEPTH_TEXTURE},
    {"air.depth_cube_array_type", 6 | DEPTH_TEXTURE},
    {"air.depth_2d_ms_array_type", 8 | DEPTH_TEXTURE},
};

static uint32_t scalar_dt(const char *tag) {
    for (unsigned i = 0; tag && i < sizeof(kScalars) / sizeof(kScalars[0]); i++)
        if (!strcmp(tag, kScalars[i].tag)) return kScalars[i].dt;
    return DT_NONE;
}

/* MTLDataType of a scalar, vector or matrix type node; DT_NONE if it is none of these */
static uint32_t numeric_dt(struct wr *w, LLVMValueRef t) {
    LLVMValueRef ops[MAX_OPS];
    const unsigned n = md_ops(t, ops);
    const char *tag = n ? md_str(ops[0]) : NULL;
    if (!tag) return DT_NONE;
    uint32_t dt = scalar_dt(tag);
    if (dt) return dt;
    if ((!strcmp(tag, "air.vector_type") || !strcmp(tag, "air.packed_vector_type")) && n >= 6) {
        const uint32_t e = scalar_dt(type_tag(ops[4]));
        const int64_t c = md_int(ops[5], 0);
        if (!e || c < 2 || c > 4) {
            fail(w, "stitching reflection: unsupported vector type (%s x %lld)",
                 type_tag(ops[4]) ? type_tag(ops[4]) : "?", (long long)c);
            return DT_NONE;
        }
        return e + (uint32_t)(c - 1);
    }
    if (!strcmp(tag, "air.matrix_type") && n >= 7) {
        const uint32_t e = scalar_dt(type_tag(ops[4]));
        const int64_t cols = md_int(ops[5], 0), rows = md_int(ops[6], 0);
        if ((e != DT_FLOAT && e != DT_HALF) || cols < 2 || cols > 4 || rows < 2 || rows > 4) {
            fail(w, "stitching reflection: unsupported matrix type (%s %lldx%lld)",
                 type_tag(ops[4]) ? type_tag(ops[4]) : "?", (long long)cols, (long long)rows);
            return DT_NONE;
        }
        return (e == DT_FLOAT ? DT_FLOAT2X2 : DT_HALF2X2) + (uint32_t)((cols - 2) * 3 + (rows - 2));
    }
    return DT_NONE;
}

static int texture_info(LLVMValueRef t, uint32_t *type, LLVMValueRef *elem, const char **access) {
    LLVMValueRef ops[MAX_OPS];
    const unsigned n = md_ops(t, ops);
    const char *tag = n ? md_str(ops[0]) : NULL;
    for (unsigned i = 0; tag && i < sizeof(kTextures) / sizeof(kTextures[0]); i++) {
        if (!strcmp(tag, kTextures[i].tag)) {
            *type = kTextures[i].type;
            *elem = n > 4 ? ops[4] : NULL;
            *access = n > 5 ? md_str(ops[5]) : NULL;
            return 1;
        }
    }
    return 0;
}

static void write_struct(struct wr *w, LLVMValueRef t, int depth);

/* Type info of 't' into ti[8]; *body is set to the struct node whose body follows the type
 * info (a struct, or the struct a pointer/reference points to). */
static void type_info(struct wr *w, LLVMValueRef t, uint32_t ti[8], LLVMValueRef *body) {
    memset(ti, 0, 8 * sizeof(ti[0]));
    *body = NULL;
    LLVMValueRef ops[MAX_OPS];
    const unsigned n = md_ops(t, ops);
    const char *tag = n ? md_str(ops[0]) : NULL;
    if (!tag) {
        fail(w, "stitching reflection: malformed type metadata");
        return;
    }
    const uint32_t size = n > 1 ? (uint32_t)md_int(ops[1], 0) : 0;
    const uint32_t align = n > 2 ? (uint32_t)md_int(ops[2], 0) : 0;
    uint32_t ttype;
    LLVMValueRef telem;
    const char *taccess;

    const uint32_t num = numeric_dt(w, t);
    if (w->failed) return;
    if (num) {
        ti[0] = num;
        ti[1] = size;
        ti[2] = align;
    } else if (!strcmp(tag, "air.struct_type")) {
        ti[0] = DT_STRUCT;
        ti[1] = size;
        ti[2] = align;
        *body = t;
    } else if (!strcmp(tag, "air.sampler_type")) {
        ti[0] = DT_SAMPLER;
    } else if (texture_info(t, &ttype, &telem, &taccess)) {
        const uint32_t e = numeric_dt(w, telem);
        if (!e || !taccess) {
            fail(w, "stitching reflection: texture with unsupported element type or access");
            return;
        }
        uint32_t acc;
        if (!strcmp(taccess, "sample") || !strcmp(taccess, "read"))
            acc = 0; /* MTLBindingAccessReadOnly */
        else if (!strcmp(taccess, "read_write"))
            acc = 1; /* MTLBindingAccessReadWrite */
        else if (!strcmp(taccess, "write"))
            acc = 2; /* MTLBindingAccessWriteOnly */
        else {
            fail(w, "stitching reflection: texture access \"%s\"", taccess);
            return;
        }
        ti[0] = DT_TEXTURE;
        ti[3] = e;
        ti[4] = ttype;
        ti[6] = acc;
    } else if (!strcmp(tag, "air.pointer_type") || !strcmp(tag, "air.lvalue_reference_type")) {
        LLVMValueRef p = n > 4 ? ops[4] : NULL;
        LLVMValueRef pops[MAX_OPS];
        const unsigned pn = md_ops(p, pops);
        const char *ptag = pn ? md_str(pops[0]) : NULL;
        const uint32_t pdt = ptag ? numeric_dt(w, p) : DT_NONE;
        if (w->failed) return;
        ti[0] = DT_POINTER;
        ti[1] = pn > 1 ? (uint32_t)md_int(pops[1], 0) : 0;
        ti[2] = pn > 2 ? (uint32_t)md_int(pops[2], 0) : 0;
        ti[6] = type_address_space(p);
        if (pdt) {
            ti[3] = pdt;
        } else if (ptag && !strcmp(ptag, "air.struct_type")) {
            ti[3] = DT_STRUCT;
            *body = p;
        } else {
            fail(w, "stitching reflection: pointer to %s", ptag ? ptag : "an unknown type");
            return;
        }
    } else if (!strcmp(tag, "air.array_type")) {
        LLVMValueRef e = n > 4 ? ops[4] : NULL;
        const char *etag = type_tag(e);
        const uint32_t edt = etag ? numeric_dt(w, e) : DT_NONE;
        if (w->failed) return;
        ti[0] = DT_ARRAY;
        ti[1] = size;
        ti[2] = align;
        ti[7] = n > 5 ? (uint32_t)md_int(ops[5], 0) : 0;
        if (edt) {
            ti[3] = edt;
        } else if (etag && !strcmp(etag, "air.struct_type")) {
            ti[3] = DT_STRUCT; /* an array of structs carries no member list */
        } else if (etag && texture_info(e, &ttype, &telem, &taccess)) {
            uint32_t tti[8];
            LLVMValueRef nb;
            type_info(w, e, tti, &nb);
            ti[3] = DT_TEXTURE;
            ti[4] = tti[4];
            ti[6] = tti[6];
        } else {
            fail(w, "stitching reflection: array of %s", etag ? etag : "an unknown type");
        }
    } else if (!strcmp(tag, "air.array_of_type")) {
        /* metal::array<T, N> as an argument: Apple's compiler reflects it as MTLDataTypeNone */
    } else {
        fail(w, "stitching reflection: unsupported AIR type %s", tag);
    }
}

static void write_struct(struct wr *w, LLVMValueRef t, int depth) {
    LLVMValueRef ops[MAX_OPS], fields[MAX_OPS], f[MAX_OPS];
    const unsigned n = md_ops(t, ops);
    if (depth > 32) {
        fail(w, "stitching reflection: structs nested too deeply");
        return;
    }
    const char *name = n > 4 ? md_str(ops[4]) : NULL;
    putstr(w, depth == 0 && name ? name : "");
    const unsigned nf = n > 5 ? md_ops(ops[5], fields) : 0;
    if (n > 5 && ops[5] && LLVMGetMDNodeNumOperands(ops[5]) > MAX_OPS) {
        fail(w, "stitching reflection: struct %s has too many members", name ? name : "");
        return;
    }
    put32(w, nf);
    for (unsigned i = 0; i < nf && !w->failed; i++) {
        const unsigned fn = md_ops(fields[i], f);
        if (fn < 5 || !md_is(f[0], "air.record_field")) {
            fail(w, "stitching reflection: malformed struct member");
            return;
        }
        const char *mname = md_str(f[4]);
        putstr(w, mname ? mname : "");
        put32(w, (uint32_t)md_int(f[1], 0));
        put32(w, 0xffffffffu);
        uint32_t ti[8];
        LLVMValueRef body;
        type_info(w, f[3], ti, &body);
        for (unsigned k = 0; k < 8; k++)
            put32(w, ti[k]);
        if (body) write_struct(w, body, depth + 1);
    }
}

static void write_entry(struct wr *w, const char *name, LLVMValueRef stype) {
    /* stype: !{!"air.stitching_type", type, load, store, destroy, copy}; NULL: void */
    uint32_t ti[8] = {0};
    LLVMValueRef body = NULL;
    if (stype) {
        LLVMValueRef ops[MAX_OPS];
        if (md_ops(stype, ops) < 2 || !md_is(ops[0], "air.stitching_type")) {
            fail(w, "stitching reflection: malformed air.stitching_type");
            return;
        }
        type_info(w, ops[1], ti, &body);
    } else {
        ti[0] = DT_VOID;
    }
    putstr(w, name);
    put32(w, 0x14);
    put32(w, 0);
    put32(w, 0);
    for (unsigned k = 0; k < 8; k++)
        put32(w, ti[k]);
    if (body) write_struct(w, body, 0);
}

static const char *function_name(LLVMValueRef v, size_t *len) {
    while (v && LLVMIsAConstantExpr(v))
        v = LLVMGetOperand(v, 0);
    if (!v || !LLVMIsAFunction(v)) return NULL;
    return LLVMGetValueName2(v, len);
}

/* the "air.stitching_info" node of 'function' (or of the only stitchable function) */
static LLVMValueRef find_stitching_info(struct wr *w, LLVMModuleRef mod, const char *function) {
    const unsigned nv = LLVMGetNamedMetadataNumOperands(mod, "air.visible");
    if (!nv) {
        fail(w, "stitching reflection: no !air.visible metadata (not a stitchable function)");
        return NULL;
    }
    LLVMValueRef *vis = malloc(nv * sizeof(*vis));
    if (!vis) {
        fail(w, "out of memory");
        return NULL;
    }
    LLVMGetNamedMetadataOperands(mod, "air.visible", vis);
    LLVMValueRef found = NULL;
    unsigned matches = 0;
    for (unsigned i = 0; i < nv; i++) {
        LLVMValueRef ops[MAX_OPS];
        const unsigned n = md_ops(vis[i], ops);
        size_t len = 0;
        const char *fname = n ? function_name(ops[0], &len) : NULL;
        if (function && (!fname || strlen(function) != len || memcmp(function, fname, len))) continue;
        for (unsigned k = 1; k < n; k++) {
            LLVMValueRef s[MAX_OPS];
            if (md_ops(ops[k], s) && md_is(s[0], "air.stitching_info")) {
                found = ops[k];
                ++matches;
                break;
            }
        }
    }
    free(vis);
    if (!found)
        fail(w, "stitching reflection: no air.stitching_info for %s", function ? function : "the module");
    else if (!function && matches > 1)
        fail(w, "stitching reflection: %u stitchable functions, none named", matches);
    return w->failed ? NULL : found;
}

int mf_air_stitching_reflection(const void *bitcode, size_t size, const char *function, void **out,
                                size_t *out_size, char *err, size_t err_size) {
    char dummy[8];
    struct wr w = {0};
    w.err = err && err_size ? err : dummy;
    w.err_size = err && err_size ? err_size : sizeof(dummy);
    w.err[0] = '\0';
    *out = NULL;
    *out_size = 0;

    LLVMContextRef lctx = LLVMContextCreate();
    LLVMMemoryBufferRef mb = LLVMCreateMemoryBufferWithMemoryRangeCopy(bitcode, size, "air");
    LLVMModuleRef mod = NULL;
    if (!mb || LLVMParseBitcodeInContext2(lctx, mb, &mod)) {
        fail(&w, "stitching reflection: the function's AIR is not readable bitcode");
        if (mb) LLVMDisposeMemoryBuffer(mb);
        LLVMContextDispose(lctx);
        return -1;
    }
    LLVMDisposeMemoryBuffer(mb);

    LLVMValueRef info = find_stitching_info(&w, mod, function);
    LLVMValueRef iops[MAX_OPS];
    const unsigned ni = info ? md_ops(info, iops) : 0;
    if (info && LLVMGetMDNodeNumOperands(info) > MAX_OPS)
        fail(&w, "stitching reflection: too many arguments");

    if (!w.failed) {
        /* compiler-reply header; the section length and the end are patched below */
        put64(&w, 0x8ef13c710ull);
        put64(&w, 0x134b112ull);
        put64(&w, 0x50);
        put64(&w, 0);
        for (int s = 0; s < 3; s++) {
            put64(&w, 0);
            put64(&w, 0);
        }
        const size_t sec = w.n;
        put(&w, "MTLPSBIN", 8);
        put32(&w, 0x20001);
        putstr(&w, "");
        put32(&w, 0);
        const size_t args_end_at = w.n;
        put32(&w, 0);
        /* iops: [tag, return stitching_type (or null), stitching_argument...] */
        const unsigned nargs = ni >= 2 ? ni - 2 : 0;
        put32(&w, nargs + 1);
        for (unsigned i = 0; i < nargs && !w.failed; i++) {
            LLVMValueRef a[MAX_OPS];
            if (md_ops(iops[2 + i], a) < 3 || !md_is(a[0], "air.stitching_argument")) {
                fail(&w, "stitching reflection: malformed air.stitching_argument");
                break;
            }
            const char *an = md_str(a[2]);
            write_entry(&w, an ? an : "", a[1]);
        }
        if (!w.failed) write_entry(&w, "", ni >= 2 ? iops[1] : NULL);
        for (unsigned i = 0; i < nargs + 1; i++)
            put32(&w, 0);
        set32(&w, args_end_at, (uint32_t)(w.n - sec));
        put32(&w, 0xffffffffu);
        put32(&w, 0);
        for (int k = 0; k < 5; k++)
            put32(&w, 0);
        const size_t gb_end_at = w.n;
        put32(&w, 0);
        put32(&w, 0);
        const size_t sec_len = w.n - sec;
        set32(&w, gb_end_at, (uint32_t)sec_len);
        const uint8_t zero[8] = {0};
        put(&w, zero, (8 - (w.n & 7)) & 7);
        if (!w.failed) {
            const uint64_t end = w.n;
            uint8_t *h = w.b;
            for (int k = 0; k < 8; k++) {
                h[0x18 + k] = (uint8_t)(sec_len >> (8 * k));
                h[0x20 + k] = h[0x30 + k] = h[0x40 + k] = (uint8_t)(end >> (8 * k));
            }
        }
    }

    LLVMDisposeModule(mod);
    LLVMContextDispose(lctx);
    if (w.failed) {
        free(w.b);
        return -1;
    }
    *out = w.b;
    *out_size = w.n;
    return 0;
}

/* ---- function constants ---- */

/* MTLDataType of scalar function-constant types and their sizes */
static const struct {
    const char *name;
    unsigned dt, esz;
} kFcScalars[] = {
    {"float", DT_FLOAT, 4}, {"half", DT_HALF, 2},     {"int", DT_INT, 4},     {"uint", DT_UINT, 4},
    {"short", DT_SHORT, 2}, {"ushort", DT_USHORT, 2}, {"char", DT_CHAR, 1},   {"uchar", DT_UCHAR, 1},
    {"bool", DT_BOOL, 1},   {"long", DT_LONG, 8},     {"ulong", DT_ULONG, 8}, {"bfloat", DT_BFLOAT, 2},
};

unsigned mf_air_fc_type(const char *type_name, unsigned *size) {
    if (size) *size = 0;
    if (!type_name) return 0;
    size_t l = strlen(type_name);
    unsigned n = 1;
    if (l > 1 && type_name[l - 1] >= '2' && type_name[l - 1] <= '4') {
        n = (unsigned)(type_name[l - 1] - '0');
        l--;
    }
    for (unsigned i = 0; i < sizeof(kFcScalars) / sizeof(kFcScalars[0]); i++) {
        if (strlen(kFcScalars[i].name) == l && !strncmp(type_name, kFcScalars[i].name, l)) {
            if (size) *size = kFcScalars[i].esz * n;
            return kFcScalars[i].dt + n - 1;
        }
    }
    return 0;
}

unsigned mf_air_fc_dt_size(unsigned dt) {
    for (unsigned i = 0; i < sizeof(kFcScalars) / sizeof(kFcScalars[0]); i++)
        if (dt >= kFcScalars[i].dt && dt < kFcScalars[i].dt + 4)
            return kFcScalars[i].esz * (dt - kFcScalars[i].dt + 1);
    return 0;
}

int mf_air_function_constant_decls(const void *bitcode, size_t size, struct mf_air_fc_decl *out, int max,
                                   char *err, size_t err_size) {
    char dummy[8];
    struct wr w = {0};
    w.err = err && err_size ? err : dummy;
    w.err_size = err && err_size ? err_size : sizeof(dummy);
    w.err[0] = '\0';
    LLVMContextRef lctx = LLVMContextCreate();
    LLVMMemoryBufferRef mb = LLVMCreateMemoryBufferWithMemoryRangeCopy(bitcode, size, "air");
    LLVMModuleRef mod = NULL;
    if (!mb || LLVMParseBitcodeInContext2(lctx, mb, &mod)) {
        fail(&w, "function constants: the AIR is not readable bitcode");
        if (mb) LLVMDisposeMemoryBuffer(mb);
        LLVMContextDispose(lctx);
        return -1;
    }
    LLVMDisposeMemoryBuffer(mb);
    const char *md = "air.function_constants";
    const unsigned n = LLVMGetNamedMetadataNumOperands(mod, md);
    LLVMValueRef *nodes = n ? malloc(n * sizeof(*nodes)) : NULL;
    int count = 0;
    if (n && !nodes) {
        fail(&w, "function constants: out of memory");
    } else if (n) {
        LLVMGetNamedMetadataOperands(mod, md, nodes);
        for (unsigned i = 0; i < n && !w.failed; i++) {
            /* { global, type name, name, i32 index, i1 required } */
            LLVMValueRef ops[MAX_OPS];
            const unsigned no = md_ops(nodes[i], ops);
            const char *tn = no >= 4 ? md_str(ops[1]) : NULL, *nm = no >= 4 ? md_str(ops[2]) : NULL;
            const int64_t idx = no >= 4 ? md_int(ops[3], -1) : -1;
            unsigned sz = 0;
            const unsigned dt = mf_air_fc_type(tn, &sz);
            if (!tn || !nm || idx < 0) {
                fail(&w, "function constants: malformed !air.function_constants entry");
            } else if (!dt) {
                fail(&w, "function constants: %s has unsupported type %s", nm, tn);
            } else if (strlen(nm) >= MF_AIR_FC_NAME_MAX) {
                fail(&w, "function constants: name %.40s... too long", nm);
            } else {
                if (count < max && out) {
                    struct mf_air_fc_decl *d = &out[count];
                    snprintf(d->name, sizeof(d->name), "%s", nm);
                    d->index = (unsigned)idx;
                    d->data_type = dt;
                    d->size = sz;
                    d->required = no >= 5 ? md_int(ops[4], 0) != 0 : 0;
                }
                count++;
            }
        }
    }
    free(nodes);
    LLVMDisposeModule(mod);
    LLVMContextDispose(lctx);
    return w.failed ? -1 : count;
}

int mf_air_resolve_constants(const void *bitcode, size_t size, const struct mf_air_fc_value *values,
                             int count, uint64_t set[2], unsigned char bytes[128][16], char *err,
                             size_t err_size) {
    set[0] = set[1] = 0;
    if (count <= 0) return 0;
    struct mf_air_fc_decl *d = malloc(128 * sizeof(*d));
    if (!d) {
        snprintf(err, err_size, "function constants: out of memory");
        return -1;
    }
    int rc = 0;
    const int n = mf_air_function_constant_decls(bitcode, size, d, 128, err, err_size);
    if (n < 0) {
        rc = -1;
    } else if (n > 128) {
        snprintf(err, err_size, "function constants: %d declared (128 handled)", n);
        rc = -1;
    }
    for (int i = 0; !rc && i < count; i++) {
        const struct mf_air_fc_value *v = &values[i];
        const struct mf_air_fc_decl *k = NULL;
        for (int j = 0; j < n && !k; j++)
            if (v->name && v->name[0] ? !strcmp(v->name, d[j].name)
                                      : v->index >= 0 && (unsigned)v->index == d[j].index)
                k = &d[j];
        if (!k) continue; /* not a constant of this function: Metal ignores it */
        if (k->data_type != v->data_type || v->size != k->size || k->size > 16 || !v->bytes ||
            k->index >= 128) {
            snprintf(err, err_size, "function constant %s is MTLDataType %u (%u bytes), given %u (%u bytes)",
                     k->name, k->data_type, k->size, v->data_type, v->size);
            rc = -1;
            break;
        }
        set[k->index / 64] |= 1ull << (k->index % 64);
        memset(bytes[k->index], 0, 16);
        memcpy(bytes[k->index], v->bytes, k->size <= 16 ? k->size : 16);
    }
    for (int j = 0; !rc && j < n; j++) {
        if (d[j].required && d[j].index < 128 && !((set[d[j].index / 64] >> (d[j].index % 64)) & 1)) {
            snprintf(err, err_size, "required function constant %s has no value", d[j].name);
            rc = -1;
        }
    }
    free(d);
    if (rc) set[0] = set[1] = 0;
    return rc;
}
