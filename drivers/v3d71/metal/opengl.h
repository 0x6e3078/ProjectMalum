#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 0235b232) by Cosmo; MIT license. */

/* OpenGL shaders. AppleMetalOpenGLRenderer hands a pipeline its shaders in a format of its own: GLSL as packed
 * AIR, or, for fixed-function drawing, only the state to build a shader for. Its plug-in libGLDPlugin turns both
 * into an AIR module of Apple's LLVM. MTLCompilerService calls it for the drivers it compiles for; here the
 * driver compiles in the application's process and calls it itself. */
#define RV_BITCODE_OPENGL                                                                                    \
    1 /* -[MTLFunction bitcodeType] of newFunctionWithGLCoreIR:inputsDescription:functionType: */
#define RV_GLD_PLUGIN                                                                                        \
    "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib"
#define RV_GLD_LLVM                                                                                          \
    "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib"

@interface NSObject (RvOpenGL)
- (unsigned char)bitcodeType;
- (id)pluginData;
- (float)sampleCoverage;
@end

static struct {
    void (*initialize)(void);
    void *(*generate)(void *context, const void *shader, size_t shader_size);
    void *(*generate_with_state)(void *context, const void *shader, size_t shader_size, const void *state,
                                 size_t state_size);
    void *(*context_create)(void);
    void (*context_dispose)(void *context);
    void *(*write_bitcode)(void *module);
    void (*module_dispose)(void *module);
    const char *(*buffer_start)(void *buffer);
    size_t (*buffer_size)(void *buffer);
    void (*buffer_dispose)(void *buffer);
} gGld;

static BOOL rv_gld_load(void) {
    void *plugin = dlopen(RV_GLD_PLUGIN, 5 /* RTLD_LAZY | RTLD_LOCAL */);
    void *llvm = dlopen(RV_GLD_LLVM, 5);
    const struct {
        void **to;
        void *library;
        const char *name;
    } symbols[] = {
        {(void **)&gGld.initialize, plugin, "oglCodeGenServiceInitialize"},
        {(void **)&gGld.generate, plugin, "oglCodeGenServiceGenerateIR"},
        {(void **)&gGld.generate_with_state, plugin, "oglCodeGenServiceGenerateIRWithPluginData"},
        {(void **)&gGld.context_create, llvm, "LLVMContextCreate"},
        {(void **)&gGld.context_dispose, llvm, "LLVMContextDispose"},
        {(void **)&gGld.write_bitcode, llvm, "LLVMWriteBitcodeToMemoryBuffer"},
        {(void **)&gGld.module_dispose, llvm, "LLVMDisposeModule"},
        {(void **)&gGld.buffer_start, llvm, "LLVMGetBufferStart"},
        {(void **)&gGld.buffer_size, llvm, "LLVMGetBufferSize"},
        {(void **)&gGld.buffer_dispose, llvm, "LLVMDisposeMemoryBuffer"},
    };
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); ++i)
        if (!symbols[i].library || !(*symbols[i].to = dlsym(symbols[i].library, symbols[i].name))) return NO;
    gGld.initialize();
    return YES;
}

/* The AIR bitcode of a function, nil without. */
static id rv_function_air(id fn) {
    id code = [fn respondsToSelector:@selector(bitcodeData)] ? [fn bitcodeData] : nil;
    if (![code length] || ![fn respondsToSelector:@selector(bitcodeType)] ||
        [fn bitcodeType] != RV_BITCODE_OPENGL)
        return code;
    static unsigned lock;
    static int ready; /* 0: not loaded yet, 1: loaded, -1: not on this system */
    os_unfair_lock_lock(&lock);
    if (!ready) ready = rv_gld_load() ? 1 : -1;
    os_unfair_lock_unlock(&lock);
    if (ready < 0) return nil;
    id state = [fn respondsToSelector:@selector(pluginData)] ? [fn pluginData] : nil, air = nil;
    void *context = gGld.context_create();
    void *module = [state length] ? gGld.generate_with_state(context, [code bytes], [code length],
                                                             [state bytes], [state length])
                                  : gGld.generate(context, [code bytes], [code length]);
    void *buffer = module ? gGld.write_bitcode(module) : NULL;
    if (buffer) {
        air = [objc_getClass("NSData") dataWithBytes:gGld.buffer_start(buffer)
                                              length:gGld.buffer_size(buffer)];
        gGld.buffer_dispose(buffer);
    }
    if (module) gGld.module_dispose(module);
    gGld.context_dispose(context);
    return air;
}
