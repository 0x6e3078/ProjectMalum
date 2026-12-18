/* mfcs_zstd_stubs.c - libzstd entry points referenced by LLVM's Support
 * library (llvm::compression::zstd), for the static LLVM inside the Metal
 * plug-in. LLVM only calls them for zstd-compressed sections, which AIR
 * bitcode never has; every call reports failure ("zstd not available")
 * rather than pretending to succeed. */
#include <stddef.h>

#define ZSTD_FAIL ((size_t) - 1)

void *ZSTD_createCCtx(void) {
    return NULL;
}
size_t ZSTD_freeCCtx(void *cctx) {
    (void)cctx;
    return 0;
}
size_t ZSTD_CCtx_setParameter(void *cctx, int param, int value) {
    (void)cctx;
    (void)param;
    (void)value;
    return ZSTD_FAIL;
}
size_t ZSTD_compressBound(size_t src_size) {
    return src_size + (src_size >> 8) + 64;
}
size_t ZSTD_compress2(void *cctx, void *dst, size_t dst_cap, const void *src, size_t src_size) {
    (void)cctx;
    (void)dst;
    (void)dst_cap;
    (void)src;
    (void)src_size;
    return ZSTD_FAIL;
}
size_t ZSTD_decompress(void *dst, size_t dst_cap, const void *src, size_t src_size) {
    (void)dst;
    (void)dst_cap;
    (void)src;
    (void)src_size;
    return ZSTD_FAIL;
}
unsigned ZSTD_isError(size_t code) {
    return code > (size_t)-120;
}
const char *ZSTD_getErrorName(size_t code) {
    (void)code;
    return "zstd not available (Metal plug-in build)";
}
