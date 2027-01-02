/* WindowServer pipelines that run from Apple's own AIR, and the glass passes' tracing.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* ------------------------------------------------------------------------------------------
 * WindowServer: QuartzCore's own Liquid Glass passes on the V3D.
 *
 * The WindowServer library carries only function names; QuartzCore's real functions live in
 * its default.metallib (a fat file whose generic slice is an MTLB archive of AIR bitcode).
 * glass_background_*, glass_foreground*, displacement_map, chromatic_aberration, simple_rim and
 * rim_outline (and their vertex functions sdf_filter_vert / variable_blur_vert) declare no
 * function constants, so their AIR goes through mfrp (air2nir + the V3D compiler) as is, with
 * the pipeline's descriptor state, and each draw runs as one V3D render job with WindowServer's
 * own bindings: Apple's shader, not an approximation. Draws that cannot be bound (a format mfrp
 * does not handle, a translation failure) fall back to the earlier hand paths and are logged as
 * declined in /private/tmp/mfws.log. MALUM_WS_AIR=0 turns the AIR path off.
 * ------------------------------------------------------------------------------------------ */
extern void *mmap(void *addr, size_t len, int prot, int flags, int fd, long long off);
#define RV_QC_METALLIB "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"
#define RV_SL_METALLIB                                                                                       \
    "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/"                             \
    "SkyLightShaders.air64.metallib"
#define RV_LIB_QUARTZCORE 1 /* MalumV3DLibrary / MalumV3DFunction _rvSrc */
#define RV_LIB_SKYLIGHT 2
static const uint8_t *gQcMtlb, *gSlMtlb;
static size_t gQcMtlbLen, gSlMtlbLen;
static int gQcMtlbTried, gSlMtlbTried;
static uint32_t rv_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t rv_le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}
/* how much of WindowServer runs from its AIR.
 *   0  none: MALUM_WS_AIR=0, or the word "wsair" in /private/tmp/malum_off - every hand path;
 *   1  the default: QuartzCore's compute kernels and the Liquid Glass render passes from their
 *      AIR, and all render passes without a built-in implementation;
 *   2  2m, opt-in: every WindowServer render pipeline from its AIR. Opt in with the word "2m" in
 *      RV_WS_AIR_OPTIN (a configuration file outside the system volume and /private/tmp, so the choice
 *      survives a reboot; WindowServer only reads it), or MALUM_WS_AIR=2m. The word "wsairall"
 *      in /private/tmp/malum_off caps it at 1 for A/B comparisons.
 * Both files are read again every half second and a change applies from the next draw: pipelines
 * a lower level does not run fall back to the hand paths, and the AIR translations and compiles
 * still queued are cancelled (mfrp_cancel_background). With 2m on
 * by default, WindowServer compiled 85 QuartzCore pipelines at boot. */
#define RV_WS_AIR_OPTIN "/Users/Shared/Malum/ws_air"
static int rv_ws_air_mode(void) {
    static int sEnv = -1, sOpt = 0, sLast = -1;
    static uint64_t sNext = 0;
    if (sEnv < 0) {
        const char *e = getenv("MALUM_WS_AIR");
        if (MALUM_GPU_HAS_COMPOSITOR)
            sEnv = !e ? 1 : e[0] == '0' ? 0 : rv_contains(e, "2m") ? 2 : 1;
        else
            sEnv = !e ? 2 : e[0] == '0' ? 0 : rv_contains(e, "1") ? 1 : 2;
    }
    const uint64_t now = rv_uptime_ns();
    if (MALUM_GRAPHICS_DIAGNOSTICS && now >= sNext) {
        sNext = now + 500000000ull;
        char b[128];
        b[0] = 0;
        int fd = open(RV_WS_AIR_OPTIN, 0);
        if (fd >= 0) {
            long n = read(fd, b, sizeof(b) - 1);
            b[n > 0 ? n : 0] = 0;
            close(fd);
        }
        sOpt = rv_contains(b, "2m");
    }
    int m = sEnv;
    if (m == 1 && sOpt) m = 2;
    if (m > 1 && rv_off_word("wsairall")) m = 1;
    if (rv_off_word("wsair")) m = 0;
    if (m != sLast) {
        if (sLast >= 0) {
            unsigned dropped = 0;
            if (m < sLast) dropped = mfrp_cancel_background();
            char c[64];
            c[0] = 0;
            if (m < sLast) snprintf(c, sizeof(c), "; %u queued translations / compiles cancelled", dropped);
            rv_ws_air_log("AIR level %d -> %d (%s)%s", sLast, m,
                          m == 2   ? "2m: every render pipeline"
                          : m == 1 ? "compute kernels and Liquid Glass passes"
                                   : "hand paths only",
                          c);
        } else {
            rv_ws_air_log("AIR level %d (%s; opt in to 2m with \"2m\" in " RV_WS_AIR_OPTIN ")", m,
                          m == 2   ? "2m: every render pipeline"
                          : m == 1 ? "compute kernels and Liquid Glass passes"
                                   : "hand paths only");
        }
        sLast = m;
    }
    return m;
}
static int rv_ws_air_on(void) {
    return rv_ws_air_mode() > 0;
}
/* The MTLB archive of the metallib at 'path' (mapped read-only), or nothing. */
static void rv_mtlb_open(const char *path, const uint8_t **mtlb, size_t *mtlbLen) {
    {
        int fd = open(path, 0 /* O_RDONLY */);
        if (fd >= 0) {
            long long n = lseek(fd, 0, 2 /* SEEK_END */);
            void *m =
                n > 0x58 ? mmap(NULL, (size_t)n, 1 /* PROT_READ */, 2 /* MAP_PRIVATE */, fd, 0) : (void *)-1;
            close(fd);
            if (m != (void *)-1) {
                const uint8_t *b = (const uint8_t *)m;
                if (!memcmp(b, "MTLB", 4)) {
                    *mtlb = b;
                    *mtlbLen = (size_t)n;
                } else if (rv_be32(b) == 0xcafebabeu) {
                    /* fat file: the AIR archive is the slice that starts with 'MTLB' */
                    uint32_t nf = rv_be32(b + 4);
                    for (uint32_t i = 0; i < nf && 8 + 20 * (i + 1) <= (uint64_t)n; ++i) {
                        uint64_t off = rv_be32(b + 8 + 20 * i + 8), sz = rv_be32(b + 8 + 20 * i + 12);
                        if (off + sz <= (uint64_t)n && sz > 0x58 && !memcmp(b + off, "MTLB", 4)) {
                            *mtlb = b + off;
                            *mtlbLen = (size_t)sz;
                            break;
                        }
                    }
                }
            }
        }
    }
}
/* QuartzCore's and SkyLight's MTLB archives (each mapped once), or NULL */
static const uint8_t *rv_qc_mtlb(size_t *len) {
    if (!gQcMtlbTried) {
        gQcMtlbTried = 1;
        rv_mtlb_open(RV_QC_METALLIB, &gQcMtlb, &gQcMtlbLen);
    }
    if (len) *len = gQcMtlbLen;
    return gQcMtlb;
}
static const uint8_t *rv_sl_mtlb(size_t *len) {
    if (!gSlMtlbTried) {
        gSlMtlbTried = 1;
        rv_mtlb_open(RV_SL_METALLIB, &gSlMtlb, &gSlMtlbLen);
    }
    if (len) *len = gSlMtlbLen;
    return gSlMtlb;
}
/* AIR bitcode of function 'name' in an MTLB archive (function list: tagged entries NAME,
 * MDSZ = bitcode size, OFFT = public / private metadata / bitcode offsets). */
static const void *rv_mtlb_air(const uint8_t *b, size_t n, const char *name, size_t *size) {
    *size = 0;
    if (!b || !name) return NULL;
    const uint64_t flOff = rv_le64(b + 0x18), bcOff = rv_le64(b + 0x48), bcSize = rv_le64(b + 0x50);
    if (flOff + 4 > n || bcOff + bcSize > n) return NULL;
    uint32_t count;
    memcpy(&count, b + flOff, 4);
    uint64_t pos = flOff + 4;
    for (uint32_t f = 0; f < count && pos + 4 <= n; ++f) {
        uint32_t esz;
        memcpy(&esz, b + pos, 4);
        const uint64_t end = pos + esz;
        if (esz < 4 || end > n) return NULL;
        uint64_t p = pos + 4, mdsz = 0, bco = ~0ull;
        int match = 0;
        while (p + 6 <= end && memcmp(b + p, "ENDT", 4)) {
            uint16_t ln;
            memcpy(&ln, b + p + 4, 2);
            const uint8_t *pl = b + p + 6;
            if (p + 6 + ln > end) break;
            if (!memcmp(b + p, "NAME", 4)) {
                const size_t nl = strlen(name);
                match = ln > nl && !memcmp(pl, name, nl) && pl[nl] == 0;
            } else if (!memcmp(b + p, "MDSZ", 4) && ln >= 8)
                mdsz = rv_le64(pl);
            else if (!memcmp(b + p, "OFFT", 4) && ln >= 24)
                bco = rv_le64(pl + 16);
            p += 6 + (uint64_t)ln;
        }
        if (match) {
            if (bco == ~0ull || !mdsz || bco + mdsz > bcSize) return NULL;
            *size = (size_t)mdsz;
            return b + bcOff + bco;
        }
        pos = end;
    }
    return NULL;
}
static const void *rv_qc_air(const char *name, size_t *size) {
    size_t n = 0;
    const uint8_t *b = rv_qc_mtlb(&n);
    return rv_mtlb_air(b, n, name, size);
}
static const void *rv_sl_air(const char *name, size_t *size) {
    size_t n = 0;
    const uint8_t *b = rv_sl_mtlb(&n);
    return rv_mtlb_air(b, n, name, size);
}
/* The AIR of WindowServer function 'f' (library function 'name'): from the library its library
 * was loaded from. 'from' names it; for a library whose origin was not seen (made another way
 * than from QuartzCore's bundle or a QuartzCore / SkyLight path) the function is looked up by
 * name in QuartzCore's, then SkyLight's metallib, and 'from' says so. */
static const void *rv_ws_fn_air(id f, const char *name, size_t *size, const char **from) {
    const int src = f && malum_is_cls(f, "MalumV3DFunction") ? ((MalumV3DFunction *)f)->_rvSrc : 0;
    *size = 0;
    if (src == RV_LIB_QUARTZCORE) {
        *from = "QuartzCore";
        return rv_qc_air(name, size);
    }
    if (src == RV_LIB_SKYLIGHT) {
        *from = "SkyLight";
        return rv_sl_air(name, size);
    }
    const void *b = rv_qc_air(name, size);
    if (b) {
        *from = "QuartzCore (by name: library origin not seen)";
        return b;
    }
    b = rv_sl_air(name, size);
    *from = b ? "SkyLight (by name: library origin not seen)" : "QuartzCore or SkyLight";
    return b;
}
/* ws-air log of diagnostic builds: /private/tmp/malum_ws_air.log (appended; mfws.log only exists once mfws has drawn) */
extern int vsnprintf(char *str, size_t size, const char *fmt, __builtin_va_list ap);
static void rv_ws_air_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rv_ws_air_log(const char *fmt, ...) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS) return;
    static int fd = -2;
    if (fd == -2)
        fd = open("/private/tmp/malum_ws_air.log", 0x0209 /* O_WRONLY | O_CREAT | O_APPEND */, 0644);
    if (fd < 0) return;
    char b[512];
    int n = snprintf(b, sizeof(b), "[%d] ", getpid());
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int m = vsnprintf(b + n, sizeof(b) - (size_t)n - 1, fmt, ap);
    __builtin_va_end(ap);
    if (m < 0) return;
    n += m < (int)(sizeof(b) - (size_t)n - 1) ? m : (int)(sizeof(b) - (size_t)n - 2);
    b[n++] = '\n';
    (void)write(fd, b, (size_t)n);
}
typedef struct {
    struct mfrp_pipeline_desc d;
    char vn[96], fn[96];
    char from[120];          /* the metallib(s) the AIR came from */
    char why[200];           /* why the pipeline could not be made (state -1) */
    uint8_t loggedCompiling; /* "compiling" logged */
    bool glass;
    bool needsShader;             /* no compositor implementation of this draw */
    char spec[96];                /* the fragment function's specialised name (QuartzCore's variant) */
    struct mfcs_constants vc, fc; /* the vertex / fragment function's constants (d.vs_/fs_constants) */
    uint8_t mirTally; /* diagnostics: its gRvMirTally entry + 1, 0xff none (0: not looked up yet) */
} RvWsAir;
static int rv_ws_air_fs(const char *fn) {
    static const char *const k[] = {
        "glass_background_",          "glass_foreground_", "displacement_map_l", "chromatic_aberration_l",
        "chromatic_aberration_map_l", "simple_rim_l",      "rim_outline_l"};
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i)
        if (malum_has_prefix(fn, k[i])) return 1;
    return 0;
}
/* QuartzCore compute kernels executed natively on V3D 7.1 CSD from their AIR bitcode
 * (variable-blur mip pyramid, explicit imageblock blurs/downsamples, backdrop capture, APL). */
static int rv_ws_air_cs(const char *fn) {
    if (!fn) return 0;
    static const char *const k[] = {
        "variable_blur_copy_base_mip_compute",
        "variable_blur_downsample_compute",
        "blur_copy_compute",
        "compute_clear",
        "compute_apl_fast",
        "narrow_blur_",
        "downsample_",
        "backdrop_capture_compute_tile_",
    };
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); ++i) {
        if (malum_has_prefix(fn, k[i])) {
            /* Exclude fragment/vertex shaders that share narrow_blur_/downsample_ prefix */
            if (rv_contains(fn, "_frag") || rv_contains(fn, "_vert")) return 0;
            return 1;
        }
    }
    return 0;
}
/* The self-test kernels WindowServer runs through a hand path by name: not from AIR. */
static int rv_ws_cs_hand(const char *fn) {
    return rv_cs_selftest(fn);
}
/* The function constants of 'fn' as mfcs takes them: every value it was given, resolved against
 * the function's AIR declarations by mf_air_resolve_constants (as Metal specialises: by the
 * declared name or index; values for constants the function does not declare are ignored; a
 * value of another type, or a required constant without one, is an error). 0 with the reason
 * in 'why' on error. */
static int rv_ws_air_fc(MalumV3DFunction *fn, const void *bc, size_t bcSize, uint64_t set[2],
                        uint8_t (*bytes)[16], char *why, size_t whyLen) {
    set[0] = set[1] = 0;
    if (!fn->_fcValCount) return 1; /* not specialised: as before */
    struct mf_air_fc_value *v = (struct mf_air_fc_value *)malloc(sizeof(*v) * (size_t)fn->_fcValCount);
    if (!v) {
        snprintf(why, whyLen, "out of memory");
        return 0;
    }
    for (int i = 0; i < fn->_fcValCount; ++i) {
        const struct RvFcVal *f = &fn->_fcVals[i];
        v[i] = (struct mf_air_fc_value){f->name[0] ? f->name : NULL, f->index, f->dt, f->size, f->bytes};
    }
    const int rc = mf_air_resolve_constants(bc, bcSize, v, fn->_fcValCount, set, bytes, why, whyLen);
    free(v);
    return rc == 0;
}
static id rv_ws_air_cs_make(MalumV3DMTLDevice *dev, MalumV3DFunction *fn) {
    if (!rv_ws_air_on() || !fn || !fn->_name) return nil;
    /* the library function's AIR (a specialised function: the one it was made from) */
    const char *name = [(fn->_airName ? fn->_airName : fn->_name) UTF8String];
    if (!name) return nil;
    /* The kernels on the list above were verified live; every other QuartzCore kernel without a
     * hand path is run from its AIR as well. The placeholder pipeline would only mark the outputs
     * unusable, and draws that sample them would be skipped.
     * A kernel QuartzCore renames or adds in an update is then translated, not silently lost. */
    const int listed = rv_ws_air_cs(name);
    if (!listed && rv_ws_cs_hand(name)) return nil;
    size_t bcSize = 0;
    const void *bc = rv_qc_air(name, &bcSize);
    if (!bc || !bcSize) {
        /* not a QuartzCore kernel (e.g. one Core Animation generates at run time): the
         * built-in library's emulation by name, as before */
        if (listed) rv_ws_air_log("compute declined %s: no AIR in " RV_QC_METALLIB, name);
        return nil;
    }
    if (!mfcs_init(gDev.conn)) {
        rv_ws_air_log("compute declined %s: V3D compute back end unavailable", name);
        return nil;
    }
    char emsg[320];
    uint64_t fcSet[2];
    uint8_t fcBytes[128][16];
    struct mfcs_pipeline *mp = NULL;
    if (rv_ws_air_fc(fn, bc, bcSize, fcSet, fcBytes, emsg, sizeof(emsg)))
        mp = mfcs_pipeline_create_raw(bc, bcSize, name, fcSet, (const uint8_t(*)[16])fcBytes, emsg,
                                      sizeof(emsg));
    if (!mp) {
        rv_ws_air_log("compute declined %s: %s", name, emsg);
        if (!listed) {
            char m[400];
            snprintf(m, sizeof(m),
                     "WindowServer kernel %s cannot be translated (%s): its outputs are marked unusable",
                     name, emsg);
            malum_public_log(m);
        }
        return nil;
    }
    if (mfcs_pipeline_tile_rt_mask(mp)) {
        /* as on Apple's GPUs: a tile function runs in a tile render pipeline only */
        mfcs_pipeline_destroy(mp);
        rv_ws_air_log("compute pipeline from tile function %s refused: it runs in a tile render pipeline",
                      name);
        return nil;
    }
    MalumV3DComputePipelineState *pso = [[MalumV3DComputePipelineState alloc] init];
    pso->_device = dev;
    pso->_fnName = [fn->_name retain];
    pso->_mfcs = mp;
    rv_ws_air_log("compute %s%s%s%s from QuartzCore AIR (max_t=%u ib_pb=%u sh=%u)", [fn->_name UTF8String],
                  fn -> _airName ? " = " : "", fn->_airName ? name : "", listed ? "" : " (unlisted)",
                  mfcs_pipeline_max_threads(mp), mfcs_pipeline_imageblock_pixel_bytes(mp),
                  mfcs_pipeline_static_shared(mp));
    return pso;
}
static void rv_ws_air_decline(MalumV3DRenderPipelineState *pso, const char *why);
/* The mfrp pipeline of a prepared pass (state 1 -> 2, or -1 with the reason logged). mfrp starts
 * compiling the likely variant in the background, so this runs at pipeline creation. */
/* every shader compile of the desktop, with its time of day: what a frame waited for is seen afterwards */
static void rv_ws_compile_note(const char *line) {
    rv_ws_air_log("compiled %s", line);
}
/* airfold: the display's jobs and the AIR passes on the same target become one job (mfws_fold) */
static void rv_ws_fold_setup(void) {
    static uint32_t done;
    if (!gIsWindowServer || __atomic_exchange_n(&done, 1u, __ATOMIC_RELAXED)) return;
    if (MALUM_GPU_HAS_COMPOSITOR) {
        static const struct mfrp_fold_ops ops = {mfws_flush_air, mfws_fold, mfws_fold_finish,
                                                 mfws_flush_before_pass};
        mfrp_set_fold(&ops);
    }
    if (MALUM_GPU_HAS_IOKIT_DIAG) mfrp_set_compile_note(rv_ws_compile_note);
}
static void rv_ws_air_make(MalumV3DRenderPipelineState *pso) {
    RvWsAir *w = (RvWsAir *)pso->_rvAir;
    char err[360];
    if (!mfcs_init(gDev.conn)) {
        snprintf(w->why, sizeof(w->why), "V3D back end unavailable");
        pso->_rvAirState = -1;
    } else {
        /* the AIR is translated on the compile thread, not here on WindowServer's thread:
         * fixed_frag_lph_cpf takes seconds per specialisation on the Pi. Pipelines with the same description are one mfrp pipeline. */
        w->d.defer_translation = 1;
        rv_ws_fold_setup();
        struct mfrp_pipeline *mp = mfrp_pipeline_create(&w->d, err, sizeof(err));
        if (mp) {
            pso->_mfrp = mp;
            pso->_rvAirState = 2;
            rv_ws_air_log("%s + %s (%s) from %s AIR: translation queued", w->vn, w->fn, w->spec, w->from);
        } else {
            snprintf(w->why, sizeof(w->why), "%s", err);
            pso->_rvAirState = -1;
        }
    }
    if (pso->_rvAirState < 0) rv_ws_air_decline(pso, w->why);
}
/* whether the current AIR level runs this pipeline from its AIR (checked at every draw, so
 * the switches apply to pipelines made before they changed) */
static int rv_ws_air_allows(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso,
                            BOOL dynamicShader) {
    const int m = rv_ws_air_mode();
    const RvWsAir *w = (const RvWsAir *)pso->_rvAir;
    if (m == 2) return 1;
    if (m != 1 || !w) return 0;
    if (e->_planes) return 1;
    if (w->glass || w->needsShader || dynamicShader) return 1;

    /* A solid fill or procedural rim between two translated draws can
     * stay in tile memory. Don't start a new pass, copy a texture, or
     * compile synchronously for this optimization. */
    if (!e->_airPass || e->_airDst != e->_colorTex || e->_airDraws >= 16 || pso->_rvVs != RV_VS_QC_SPC ||
        !(pso->_rvFs == RV_FS_COLOR ||
          (pso->_rvFs == RV_FS_QC && pso->_rvTexFn == RV_TF_RIM && pso->_rvQcIn0 == RV_IN_REF)))
        return 0;
    if (pso->_rvAirState == 1) rv_ws_air_make(pso);
    return pso->_rvAirState == 2 && mfrp_can_join(pso->_mfrp);
}
/* WindowServer pipeline creation: the QuartzCore AIR + descriptor state of a pass the AIR path
 * runs, and its mfrp pipeline (compiled in the background from here on). */
/* the name of 'f' in QuartzCore's metallib: the library function a specialised one was made from */
static NSString *rv_ws_fn_air_name(id f, NSString *fallback) {
    if (f && malum_is_cls(f, "MalumV3DFunction")) {
        MalumV3DFunction *rf = (MalumV3DFunction *)f;
        return rf->_airName ? rf->_airName : rf->_name;
    }
    return fallback;
}
/* 'f's constants resolved against its AIR into 'c' (nothing set: not specialised); 0 + why */
static int rv_ws_fn_constants(id f, const void *bc, size_t size, struct mfcs_constants *c, char *why,
                              size_t whyLen) {
    memset(c, 0, sizeof(*c));
    if (!f || !malum_is_cls(f, "MalumV3DFunction")) return 1;
    return rv_ws_air_fc((MalumV3DFunction *)f, bc, size, c->set, c->bytes, why, whyLen);
}
/* 2m: every WindowServer render pipeline runs from its AIR - the
 * QuartzCore or SkyLight library function, specialised with WindowServer's constants - through
 * mfrp, not from a hand-written approximation chosen by name. The hand paths stay only where the
 * AIR path cannot run a pipeline or a draw, each case logged in /private/tmp/malum_ws_air.log
 * with its reason ("declined ...: hand approximation used"):
 *   - the pipeline does not translate or compile (mfrp_pipeline_create's reason);
 *   - a draw's bindings cannot be bound (target or texture without GPU memory, a texture that is
 *     the render target, a pixel format or sampler mfrp does not take);
 *   - the variant a draw needs is still compiling (WindowServer's frame does not wait for a cold
 *     compile: mfrp_draw_ready; the variant compiles on the background threads meanwhile);
 *   - the AIR level (rv_ws_air_mode): 2m is opt-in ("2m" in RV_WS_AIR_OPTIN); by default
 *     glass and passes without a built-in renderer run from AIR. MALUM_WS_LEGACY_COMPOSITE,
 *     MALUM_WS_AIR=0 or "wsair" in /private/tmp/malum_off: all hand paths; "wsairall" there: 2m
 *     off. Checked at every draw. */
static void rv_ws_air_prepare(MalumV3DRenderPipelineState *pso, id desc) {
    if (!rv_ws_air_on() || !desc || !pso->_vertName || !pso->_fragName) return;
    const int level = rv_ws_air_mode();
    id vfn = [desc respondsToSelector:@selector(vertexFunction)] ? [desc vertexFunction] : nil;
    id ffn = [desc respondsToSelector:@selector(fragmentFunction)] ? [desc fragmentFunction] : nil;
    const char *vn = [rv_ws_fn_air_name(vfn, pso->_vertName) UTF8String];
    const char *fn = [rv_ws_fn_air_name(ffn, pso->_fragName) UTF8String];
    if (!vn || !fn || strlen(vn) >= 96 || strlen(fn) >= 96) return;
    RvWsAir *w = (RvWsAir *)calloc(1, sizeof(RvWsAir));
    if (!w) return;
    snprintf(w->vn, sizeof(w->vn), "%s", vn);
    snprintf(w->fn, sizeof(w->fn), "%s", fn);
    snprintf(w->spec, sizeof(w->spec), "%s", [pso->_fragName UTF8String] ? [pso->_fragName UTF8String] : fn);
    w->glass = rv_ws_air_fs(fn);
    w->needsShader = pso->_rvFs == RV_FS_SKIP;
    rv_rp_desc_state(&w->d, desc);
    if (malum_ycbcr_metal(w->d.color[0].pixel_format)) w->d.color[0].pixel_format = 115; /* rv_ycc_begin */
    w->d.vs_name = w->vn;
    w->d.fs_name = w->fn;
    const char *vfrom = "", *ffrom = "";
    w->d.vs_bitcode = rv_ws_fn_air(vfn, vn, &w->d.vs_size, &vfrom);
    w->d.fs_bitcode = rv_ws_fn_air(ffn, fn, &w->d.fs_size, &ffrom);
    if (!strcmp(vfrom, ffrom))
        snprintf(w->from, sizeof(w->from), "%s", vfrom);
    else
        snprintf(w->from, sizeof(w->from), "%s + %s", vfrom, ffrom);
    pso->_rvAir = w;
    pso->_rvAirState = 1;
    if (!w->d.vs_bitcode || !w->d.fs_bitcode) {
        snprintf(w->why, sizeof(w->why), "no AIR for %s in %s", w->d.vs_bitcode ? fn : vn,
                 w->d.vs_bitcode ? ffrom : vfrom);
        pso->_rvAirState = -1;
        rv_ws_air_decline(pso, w->why);
        return;
    }
    char cwhy[200];
    if (!rv_ws_fn_constants(vfn, w->d.vs_bitcode, w->d.vs_size, &w->vc, cwhy, sizeof(cwhy)) ||
        !rv_ws_fn_constants(ffn, w->d.fs_bitcode, w->d.fs_size, &w->fc, cwhy, sizeof(cwhy))) {
        snprintf(w->why, sizeof(w->why), "function constants: %s", cwhy);
        pso->_rvAirState = -1;
        rv_ws_air_decline(pso, w->why);
        return;
    }
    w->d.vs_constants = (w->vc.set[0] | w->vc.set[1]) ? &w->vc : NULL;
    w->d.fs_constants = (w->fc.set[0] | w->fc.set[1]) ? &w->fc : NULL;
    /* made now if the current level runs it, else at its first draw under a level that does
     * (state 1: rv_ws_air_draw) */
    if (level == 2 || (level == 1 && (w->glass || w->needsShader))) rv_ws_air_make(pso);
}
static struct {
    uint64_t draws, passes, compiling, declined, lost;
    uint64_t mirCopied, mirSkipped; /* mirror bytes copied at pass ends, and not copied (rv_ws_air_upload) */
} gRvAirStat;
/* Diagnostics builds only: per pipeline (by function names), the mirror bytes its draws ask for,
 * as whole or tail copies and as bounded ranges, logged with the periodic AIR statistics. They are
 * counted per draw and slot before a pass merges ranges, so they overstate the bytes copied; they
 * show where the copies come from. why: P pointer argument without a bound, U pipeline not
 * translated, V buffer viewed as a texture or target, B base vertex without indices, I no index
 * mirror or no room, E bound not evaluable for the draw (wrap limit, indices not uploaded). */
enum { RV_MIR_TALLY_N = 48 };
enum {
    RV_MIR_WHY_PTR = 1,
    RV_MIR_WHY_UNKNOWN = 2,
    RV_MIR_WHY_VIEW = 4,
    RV_MIR_WHY_BASE = 8,
    RV_MIR_WHY_INDEX = 16,
    RV_MIR_WHY_EVAL = 32
};
static struct {
    char vn[24], fn[40];
    uint64_t tail, bound, draws;
    uint32_t slots; /* slots copied to the end or whole: vertex n is bit n, fragment n bit 16 + n */
    uint8_t why;
} gRvMirTally[RV_MIR_TALLY_N];
static unsigned gRvMirTallyN;
/* w's entry + 1, 0 without one (not a diagnostics build, or the table is full) */
static unsigned rv_mir_tally_of(RvWsAir *w) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !w) return 0;
    if (w->mirTally) return w->mirTally == 0xff ? 0u : w->mirTally;
    char vn[sizeof(gRvMirTally[0].vn)], fn[sizeof(gRvMirTally[0].fn)];
    snprintf(vn, sizeof(vn), "%s", w->vn);
    snprintf(fn, sizeof(fn), "%s", w->fn);
    unsigned t = 0;
    for (unsigned k = 0; k < gRvMirTallyN && !t; ++k)
        if (!strcmp(gRvMirTally[k].vn, vn) && !strcmp(gRvMirTally[k].fn, fn)) t = k + 1;
    if (!t && gRvMirTallyN < RV_MIR_TALLY_N) {
        memcpy(gRvMirTally[gRvMirTallyN].vn, vn, sizeof(vn));
        memcpy(gRvMirTally[gRvMirTallyN].fn, fn, sizeof(fn));
        t = ++gRvMirTallyN;
    }
    w->mirTally = t ? (uint8_t)t : 0xff;
    return t;
}
static void rv_mir_tally_add(unsigned t, MalumByteRange r, int tail, unsigned slot, unsigned why) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !t || t > gRvMirTallyN) return;
    const uint64_t n = malum_range_is_empty(r) ? 0 : r.hi - r.lo;
    if (!tail) {
        gRvMirTally[t - 1].bound += n;
        return;
    }
    gRvMirTally[t - 1].tail += n;
    if (slot < 32) gRvMirTally[t - 1].slots |= 1u << slot;
    gRvMirTally[t - 1].why |= (uint8_t)why;
}
/* the six pipelines asking for the most whole or tail bytes */
static void rv_mir_tally_log(void) {
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !gRvMirTallyN) return;
    char b[480];
    size_t n = (size_t)snprintf(b, sizeof(b), "mirror tails (KB whole-or-tail/bounded, draws, slots, why):");
    uint64_t used = 0;
    for (unsigned r = 0; r < 6; ++r) {
        unsigned best = RV_MIR_TALLY_N;
        for (unsigned k = 0; k < gRvMirTallyN; ++k)
            if (!((used >> k) & 1) &&
                (best == RV_MIR_TALLY_N || gRvMirTally[k].tail > gRvMirTally[best].tail))
                best = k;
        if (best == RV_MIR_TALLY_N || !gRvMirTally[best].tail) break;
        used |= 1ull << best;
        const uint8_t y = gRvMirTally[best].why;
        char why[8];
        unsigned wn = 0;
        const char *letters = "PUVBIE";
        for (unsigned l = 0; l < 6; ++l)
            if ((y >> l) & 1) why[wn++] = letters[l];
        why[wn] = 0;
        if (n < sizeof(b))
            n += (size_t)snprintf(b + n, sizeof(b) - n, " %.18s+%.22s %llu/%llu %llu %x %s;",
                                  gRvMirTally[best].vn, gRvMirTally[best].fn,
                                  (unsigned long long)(gRvMirTally[best].tail >> 10),
                                  (unsigned long long)(gRvMirTally[best].bound >> 10),
                                  (unsigned long long)gRvMirTally[best].draws, gRvMirTally[best].slots, why);
    }
    rv_ws_air_log("%s", b);
}
/* A pointer argument at 'off' bounded by the translation (mfrp_buffer_reads ptr_*), for vertex
 * indices up to V and instance indices up to I: [off, off + end), or the rest of the buffer when
 * the bound does not hold for these (tail set). */
static MalumByteRange rv_ptr_reads(uint64_t off, uint64_t c, uint64_t v, uint64_t i, unsigned sh,
                                   unsigned lim, uint64_t V, uint64_t I, uint64_t len, int *tail) {
    uint64_t end;
    *tail = !malum_affine_end(c, v, i, sh, lim, V, I, &end);
    return *tail ? malum_range_clip(off, len, len) : malum_range_clip(off, malum_sat_add(off, end), len);
}
static void rv_ws_air_decline(MalumV3DRenderPipelineState *pso, const char *why) {
    static int sLogs = 0;
    RvWsAir *w = (RvWsAir *)pso->_rvAir;
    if (rv_glass_trace_on()) rv_glass_log("X declined %s: %s", w ? w->spec : "-", why);
    ++gRvAirStat.declined;
    if (sLogs < 256) {
        ++sLogs;
        rv_ws_air_log("declined %s (%s): %s; %s", w ? w->fn : "-", w ? w->vn : "-", why,
                      w && w->needsShader ? "no built-in draw" : "using built-in renderer");
    }
}
/* The variant a draw needs is still compiling: the hand path draws it meanwhile (logged once per
 * pipeline, counted). */
static void rv_ws_air_compiling(MalumV3DRenderPipelineState *pso) {
    RvWsAir *w = (RvWsAir *)pso->_rvAir;
    ++gRvAirStat.compiling;
    if (rv_glass_trace_on()) rv_glass_log("X compiling %s", w ? w->spec : "-");
    if (w && !w->loggedCompiling) {
        w->loggedCompiling = 1;
        rv_ws_air_log("%s (%s): compiling; hand approximation used until it is ready", w->fn, w->vn);
    }
}
/* WindowServer's AIR draws to a target collect in one mfrp pass - one V3D render job, as mfws
 * batches the hand paths' draws. The pass runs when the encoder ends, before anything else draws
 * into the target (a hand-path draw, a tile dispatch), when the target changes and after
 * RV_AIR_PASS_DRAWS draws. Buffers are uploaded to their GPU mirrors when it runs (what the GPU
 * reads when the command buffer executes, as on Apple's GPUs); setBytes data is copied at the
 * draw. */
#define RV_AIR_PASS_DRAWS 256u
/* Uploads the pass's mirrors before its final job. Ranged (the default; malum_off word
 * "mirrange" restores whole copies), each buffer gets only the bytes its draws can read
 * (rv_ws_air_note_draw: binding offsets, reference argument sizes, vertex fetch extents, index
 * ranges); an indexed draw's vertex extent comes from the indices as uploaded, i.e. exactly the
 * ones the GPU reads. The rest of a mirror keeps older bytes, which no draw of the pass reads.
 * Entries uploaded at a split (rv_mirror_prepare_render) were copied whole and stay as they are.
 * Coherency and lifetime are unchanged: the same mirror, the same wait before the copy, the same
 * sync after it, still a snapshot of host memory taken when the pass ends.
 * 'ordered' (an application's pass, asyncpass): a mirror a queued pass still reads keeps the bytes
 * host memory holds as well, and is otherwise written once that pass is done
 * (rv_buf_upload_range_ordered); only mirrors written to are synced. */
static void rv_mirror_upload_ranged(struct rv_mirror_set *ms, int ranged, int ordered) {
    const NSUInteger from = ms->uploaded;
    ms->exact = 0;
    if (from >= ms->n) return;
    MalumByteRange *done =
        ranged && ms->ranged && ms->rng ? calloc(ms->n, sizeof(*done) + sizeof(uint8_t)) : NULL;
    if (!done) {
        for (NSUInteger i = from; i < ms->n; ++i)
            gRvAirStat.mirCopied += ms->b[i]->_length;
        rv_mirror_prepare_render(ms);
        return;
    }
    uint8_t *wrote = (uint8_t *)(done + ms->n); /* the entry's mirror was written to */
    for (NSUInteger i = from; i < ms->n; ++i) {
        wrote[i] |= (uint8_t)rv_buf_upload_range_ordered(ms->b[i], ms->rng[i], ordered);
        done[i] = malum_range_clip(ms->rng[i].lo, ms->rng[i].hi, ms->b[i]->_length);
    }
    int scanned = 0, sAny = 0;
    NSUInteger sIb = 0;
    uint64_t sOff = 0, sCount = 0;
    uint8_t sIsz = 0, sRestart = 0;
    uint32_t sMin = 0, sMax = 0;
    for (NSUInteger f = 0; f < ms->nfx; ++f) {
        const struct rv_mirror_fetch *x = &ms->fx[f];
        if (x->vb < from) continue; /* uploaded whole at a split */
        MalumV3DBuffer *vb = ms->b[x->vb], *ib = ms->b[x->ib];
        const uint64_t vlen = vb->_length;
        /* without the indices: all of it (a fetch), the rest after the binding (a pointer) */
        MalumByteRange want = malum_range_clip(x->ptr ? x->voff : 0, vlen, vlen);
        int tail = 1;
        const uint64_t ibytes = malum_sat_mul(x->count, x->isz);
        const MalumByteRange idx = malum_range_clip(x->ioff, malum_sat_add(x->ioff, ibytes), ib->_length);
        uint64_t kmin = 0, kmax = 0;
        /* the indices the GPU reads: all of them in this pass's upload of the index buffer */
        if (x->ib >= from && ibytes && !malum_range_is_empty(idx) && idx.hi - idx.lo == ibytes &&
            !malum_range_is_empty(done[x->ib]) && done[x->ib].lo <= idx.lo && idx.hi <= done[x->ib].hi) {
            /* the draw's other records scan the same indices */
            if (!scanned || x->ib != sIb || x->ioff != sOff || x->count != sCount || x->isz != sIsz ||
                x->restart != sRestart) {
                scanned = 1;
                sIb = x->ib;
                sOff = x->ioff;
                sCount = x->count;
                sIsz = x->isz;
                sRestart = x->restart;
                sAny = malum_index_bounds((const uint8_t *)ib->_mirMap + idx.lo, x->count, x->isz, x->restart,
                                          &sMin, &sMax);
            }
            if (!sAny) {
                want = malum_range_empty(); /* only restarts: no vertex is fetched or shaded */
                tail = 0;
            } else if (x->ptr) {
                /* vertex_id is an index plus the base vertex; not less than the index either way */
                const uint64_t V = (uint64_t)sMax + (x->base > 0 ? (uint64_t)x->base : 0u);
                want = rv_ptr_reads(x->voff, x->pc, x->pv, x->pi, x->psh, x->plim, V, x->I, vlen, &tail);
            } else if (malum_base_vertex(sMin, sMax, x->base, &kmin, &kmax)) {
                want = malum_fetch_range(x->voff, x->stride, x->lo, x->hi, kmin, kmax, vlen);
                tail = 0;
            }
        }
        rv_mir_tally_add(x->tally, want, tail, x->slot, x->ptr ? RV_MIR_WHY_EVAL : RV_MIR_WHY_INDEX);
        if (malum_range_is_empty(want)) continue;
        const MalumByteRange had = done[x->vb];
        malum_range_add(&done[x->vb], want);
        if (malum_range_is_empty(had)) {
            wrote[x->vb] |= (uint8_t)rv_buf_upload_range_ordered(vb, done[x->vb], ordered);
        } else {
            wrote[x->vb] |=
                (uint8_t)rv_buf_upload_range_ordered(vb, (MalumByteRange){done[x->vb].lo, had.lo}, ordered);
            wrote[x->vb] |=
                (uint8_t)rv_buf_upload_range_ordered(vb, (MalumByteRange){had.hi, done[x->vb].hi}, ordered);
        }
    }
    for (NSUInteger i = from; i < ms->n; ++i) {
        MalumV3DBuffer *b = ms->b[i];
        const uint64_t copied = malum_range_is_empty(done[i]) ? 0 : done[i].hi - done[i].lo;
        gRvAirStat.mirCopied += copied;
        gRvAirStat.mirSkipped += b->_length - copied;
        if (!wrote[i]) continue;
        malum_bo_publish_mirror(gDev.conn, b->_mirHandle);
    }
    if (ordered) {
        memcpy(ms->rng + from, done + from, (ms->n - from) * sizeof(*done));
        ms->exact = 1;
        ms->exactFrom = from;
    }
    ms->uploaded = ms->n;
    free(done);
}
static void rv_ws_air_upload(struct rv_mirror_set *ms, int ranged) {
    rv_mirror_upload_ranged(ms, ranged, MALUM_GPU_ORDERED_MIRRORS);
}
/* Records what one recorded AIR draw can read of each mirrored buffer it uses (mir) in the
 * pass's set. Reads follow mfrp_buffer_reads: a pointer argument the translation bounds reads up
 * to its bound for the draw's largest vertex and instance index (an indexed draw's from its
 * indices at upload), any other one the rest of the buffer after its binding. Anything else it
 * does not bound - an untranslated pipeline, a buffer viewed as a texture or target, a base
 * vertex without indices, a missing index mirror - reads all of the buffer.
 * The draw's buffers are bufs; vbufs and fbufs (nslots each) say which one each vertex and
 * fragment buffer binding of st is; viewed says whether one is also read as a texture or target;
 * t is its gRvMirTally entry + 1 (0: none). */
static void rv_mirror_note_draw(struct rv_mirror_set *ms, unsigned t, const struct mfrp_draw_state *st,
                                const struct mfrp_draw *dr, MalumV3DBuffer *const *bufs, NSUInteger nbufs,
                                MalumV3DBuffer *const *vbufs, MalumV3DBuffer *const *fbufs, unsigned nslots,
                                rv_mirror_viewed_fn viewed, void *ctx, MalumV3DBuffer *ib) {
    const uint64_t isz = dr->index_type == 1 ? 4u : 2u;
    const uint64_t i0 = (uint64_t)dr->index.offset + (uint64_t)dr->vertex_start * isz;
    /* every instance index, and the base instance (Metal's instance_id includes it) */
    const uint64_t I = (uint64_t)dr->base_instance + (dr->instance_count ? dr->instance_count - 1u : 0u);
    enum { RV_PEND = 2 * 2 * 16 };
    struct rv_mirror_fetch pend[RV_PEND]; /* indexed per-vertex fetches and pointer reads; vb: their entry */
    unsigned npend = 0;
    for (NSUInteger m = 0; m < nbufs; ++m) {
        MalumV3DBuffer *b = bufs[m];
        const uint64_t len = b->_length;
        BOOL whole = viewed && viewed(ctx, b);
        unsigned why = whole ? RV_MIR_WHY_VIEW : 0u, wslot = 32;
        MalumByteRange r = malum_range_empty();
        const unsigned firstPend = npend;
        for (unsigned s = 0; s < 2 && !whole; ++s) {
            for (unsigned i = 0; i < nslots && !whole; ++i) {
                const struct mfcs_buffer *bb = s ? &st->fs.buffers[i] : &st->vs.buffers[i];
                if ((s ? fbufs[i] : vbufs[i]) != b || bb->bytes || !bb->handle) continue;
                struct mfrp_buffer_reads rd;
                if (!mfrp_buffer_reads(st, s, i, &rd)) {
                    whole = YES;
                    why |= RV_MIR_WHY_UNKNOWN;
                    break;
                }
                const uint64_t off = bb->offset;
                const unsigned slot = s * nslots + i;
                if (rd.arg_end != UINT64_MAX || !rd.ptr_bounded) {
                    const MalumByteRange a = malum_arg_range(off, rd.arg_end, len);
                    rv_mir_tally_add(t, a, rd.arg_end == UINT64_MAX, slot, RV_MIR_WHY_PTR);
                    malum_range_add(&r, a);
                } else if (!rd.ptr_v || !dr->vertex_count || !dr->instance_count || !dr->indexed) {
                    /* the largest vertex index: none shaded, or vertex_start + vertex_count - 1 */
                    int tail = 1;
                    unsigned twhy = RV_MIR_WHY_BASE;
                    MalumByteRange a = malum_range_clip(off, len, len);
                    const uint64_t V = rd.ptr_v && dr->vertex_count
                                           ? (uint64_t)dr->vertex_start + dr->vertex_count - 1u
                                           : 0u;
                    if (!(rd.ptr_v && dr->vertex_count && dr->instance_count && dr->base_vertex)) {
                        twhy = RV_MIR_WHY_EVAL;
                        a = rv_ptr_reads(off, rd.ptr_c, rd.ptr_v, rd.ptr_i, rd.ptr_shift, rd.ptr_limit, V, I,
                                         len, &tail);
                    }
                    rv_mir_tally_add(t, a, tail, slot, twhy);
                    malum_range_add(&r, a);
                } else if (ib && npend < RV_PEND) {
                    pend[npend++] =
                        (struct rv_mirror_fetch){.voff = off,
                                                 .ioff = i0,
                                                 .count = dr->vertex_count,
                                                 .base = dr->base_vertex,
                                                 .isz = (uint8_t)isz,
                                                 .restart = dr->primitive == 2 || dr->primitive == 4,
                                                 .ptr = 1,
                                                 .psh = rd.ptr_shift,
                                                 .plim = rd.ptr_limit,
                                                 .tally = (uint8_t)t,
                                                 .slot = (uint8_t)slot,
                                                 .pc = rd.ptr_c,
                                                 .pv = rd.ptr_v,
                                                 .pi = rd.ptr_i,
                                                 .I = I};
                } else {
                    whole = YES;
                    why |= RV_MIR_WHY_INDEX;
                    wslot = slot;
                }
                if (whole || rd.fetch_hi <= rd.fetch_lo || !dr->vertex_count || !dr->instance_count) continue;
                if (rd.per_instance) {
                    const uint64_t kmax = (uint64_t)dr->base_instance + dr->instance_count - 1u;
                    malum_range_add(
                        &r, malum_fetch_range(off, rd.stride, rd.fetch_lo, rd.fetch_hi, 0, kmax, len));
                } else if (!dr->indexed) {
                    const uint64_t k0 = dr->vertex_start;
                    if (dr->base_vertex) {
                        whole = YES;
                        why |= RV_MIR_WHY_BASE;
                        wslot = slot;
                    } else {
                        malum_range_add(&r, malum_fetch_range(off, rd.stride, rd.fetch_lo, rd.fetch_hi, k0,
                                                              k0 + dr->vertex_count - 1u, len));
                    }
                } else if (ib && npend < RV_PEND) {
                    pend[npend++] =
                        (struct rv_mirror_fetch){.voff = off,
                                                 .ioff = i0,
                                                 .count = dr->vertex_count,
                                                 .stride = rd.stride,
                                                 .lo = rd.fetch_lo,
                                                 .hi = rd.fetch_hi,
                                                 .base = dr->base_vertex,
                                                 .isz = (uint8_t)isz,
                                                 .restart = dr->primitive == 2 || dr->primitive == 4,
                                                 .tally = (uint8_t)t,
                                                 .slot = (uint8_t)slot};
                } else {
                    whole = YES;
                    why |= RV_MIR_WHY_INDEX;
                    wslot = slot;
                }
            }
        }
        if (dr->indexed && ib == b && dr->vertex_count)
            malum_range_add(&r,
                            malum_range_clip(i0, malum_sat_add(i0, (uint64_t)dr->vertex_count * isz), len));
        if (whole) {
            npend = firstPend;
            r = malum_range_clip(0, len, len);
            rv_mir_tally_add(t, r, 1, wslot, why);
        }
        const NSInteger vi = rv_mirror_note_range(ms, b, r);
        for (unsigned k = firstPend; k < npend; ++k)
            pend[k].vb = vi < 0 ? (NSUInteger)-1 : (NSUInteger)vi;
    }
    if (!npend) return;
    /* The index buffer is mirrored when this draw has fetches or pointer reads to bound
     * (rv_ws_air_draw notes it in mir), so it has an entry now. Without one, or without room,
     * they read all of their buffer. */
    NSInteger ii = -1;
    for (NSUInteger i = 0; i < ms->n; ++i)
        if (ms->b[i] == ib) ii = (NSInteger)i;
    for (unsigned k = 0; k < npend; ++k) {
        const NSUInteger vi = pend[k].vb;
        if (vi == (NSUInteger)-1) continue;
        if (ii >= 0 && ms->nfx == ms->capfx) {
            const NSUInteger cap = ms->capfx ? ms->capfx * 2 : 32;
            struct rv_mirror_fetch *nf = realloc(ms->fx, cap * sizeof(*nf));
            if (nf) {
                ms->fx = nf;
                ms->capfx = cap;
            }
        }
        if (ii < 0 || ms->nfx == ms->capfx) {
            const MalumByteRange all = malum_range_clip(0, ms->b[vi]->_length, ms->b[vi]->_length);
            rv_mir_tally_add(t, all, 1, pend[k].slot, RV_MIR_WHY_INDEX);
            malum_range_add(&ms->rng[vi], all);
            continue;
        }
        pend[k].ib = (NSUInteger)ii;
        ms->fx[ms->nfx++] = pend[k];
    }
}
struct rv_ws_air_views {
    MalumV3DRenderCommandEncoder *e;
    MalumV3DTexture *dst;
};
/* a buffer the WindowServer draw also reads as its target or one of its textures */
static BOOL rv_ws_air_viewed(void *ctx, MalumV3DBuffer *b) {
    const struct rv_ws_air_views *v = ctx;
    if (v->dst->_parentBuf == b) return YES;
    for (int i = 0; i < 16; ++i) {
        MalumV3DTexture *vt = v->e->_textures.vertex[i], *ft = v->e->_textures.fragment[i];
        if ((vt && vt->_parentBuf == b) || (ft && ft->_parentBuf == b)) return YES;
    }
    return NO;
}
/* rv_mirror_note_draw for a WindowServer AIR draw: its buffers are mir's */
static void rv_ws_air_note_draw(MalumV3DRenderCommandEncoder *e, RvWsAir *w, const struct mfrp_draw_state *st,
                                const struct mfrp_draw *dr, const struct rv_mirror_set *mir,
                                MalumV3DTexture *dst, MalumV3DBuffer *ib) {
    struct rv_mirror_set *ms = e->_airMir;
    if (!ms->ranged) {
        for (NSUInteger m = 0; m < mir->n; ++m)
            rv_mirror_note(ms, mir->b[m]);
        return;
    }
    const unsigned t = rv_mir_tally_of(w);
    if (t) ++gRvMirTally[t - 1].draws;
    struct rv_ws_air_views v = {e, dst};
    rv_mirror_note_draw(ms, t, st, dr, mir->b, mir->n, e->_vbufs, e->_fbufs, 16, rv_ws_air_viewed, &v, ib);
}
static const void *rv_ws_air_uploaded(void *ctx, uint32_t handle, uint32_t va, size_t *size) {
    const struct rv_mirror_set *ms = ctx;
    for (NSUInteger i = 0; ms && i < ms->uploaded; ++i) {
        MalumV3DBuffer *b = ms->b[i];
        if (b->_mirHandle == handle && b->_mirVa == va && b->_mirMap && b->_mirMapLen >= b->_length) {
            *size = b->_length;
            return b->_mirMap;
        }
    }
    return NULL;
}
/* "glasstrace" (malum_on): every WindowServer draw and kernel, one line each, with the route it took
 * and its geometry as the vertex stage computes it, to /private/tmp/malum_glass.log. Writing the word
 * anew restarts the log. D draw, C kernel, S skipped by the hand path, X why the AIR path passed. */
static int gRvGlassFd = -1, gRvGlassLines;
static int rv_glass_trace_on(void) {
    static int sWas;
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !gIsWindowServer) return 0;
    const int on = rv_on_word("glasstrace");
    if (on != sWas) {
        sWas = on;
        if (on) {
            if (gRvGlassFd < 0) gRvGlassFd = open("/private/tmp/malum_glass.log", 0x0601, 0644);
            if (gRvGlassFd >= 0) {
                (void)ftruncate(gRvGlassFd, 0);
                (void)lseek(gRvGlassFd, 0, 0);
            }
            gRvGlassLines = 0;
            rv_glass_log("# level %d on=%.120s off=%.120s", rv_ws_air_mode(), rv_on_buf(), rv_off_buf());
        }
    }
    return on && gRvGlassFd >= 0 && gRvGlassLines < 20000;
}
static void rv_glass_log(const char *fmt, ...) {
    if (gRvGlassFd < 0) return;
    char b[1024];
    int n = snprintf(b, sizeof(b), "%llu ", (unsigned long long)(rv_uptime_ns() / 1000u));
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    const int m = vsnprintf(b + n, sizeof(b) - (size_t)n - 1, fmt, ap);
    __builtin_va_end(ap);
    if (m < 0) return;
    n += m < (int)(sizeof(b) - (size_t)n - 1) ? m : (int)(sizeof(b) - (size_t)n - 2);
    b[n++] = '\n';
    ++gRvGlassLines;
    (void)write(gRvGlassFd, b, (size_t)n);
}
/* " name=resource.level WxH/format[/levels][v][=dst]" */
static size_t rv_glass_tex(char *b, size_t size, const char *name, int slot, MalumV3DTexture *t,
                           MalumV3DTexture *dst) {
    if (!t || !size) return 0;
    const int n = snprintf(b, size, " %s%d=%llu.%lu %lux%lu/%lu/%lu%s%s", name, slot,
                           (unsigned long long)rv_tex_root(t)->_resId, (unsigned long)t->_rvBaseLevel,
                           (unsigned long)t->_width, (unsigned long)t->_height,
                           (unsigned long)t->_pixelFormat, (unsigned long)t->_rvLevels, t->_viewOf ? "v" : "",
                           dst && t->_contents == dst->_contents ? "=dst" : "");
    return n < 0 ? 0 : (size_t)n < size ? (size_t)n : size - 1;
}
static void rv_glass_trace_cs(const char *name, const char *route, MalumV3DTexture *const *tex,
                              const uint32_t groups[3], const uint32_t threads[3]) {
    char b[700];
    size_t n = 0;
    b[0] = 0;
    for (int i = 0; i < 16; ++i)
        n += rv_glass_tex(b + n, sizeof(b) - n, "t", i, tex[i], nil);
    rv_glass_log("C %s %.60s groups=%ux%u of %ux%u%s", name ? name : "-", route, groups[0], groups[1],
                 threads[0], threads[1], b);
}
static void rv_glass_trace(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso,
                           const char *route, NSUInteger vstart, NSUInteger cnt, BOOL indexed, id ibObj,
                           NSUInteger ibo, NSUInteger it, NSInteger bv) {
    MalumV3DTexture *dst = e->_colorTex;
    if (!dst) return;
    float M[16] = {0}, tm[8] = {1, 1, 0, 0, 1, 1, 0, 0};
    NSUInteger ml = 0, tl = 0;
    const uint8_t *mp = rv_enc_vbuf(e, 2, &ml), *tp = rv_enc_vbuf(e, 3, &tl);
    const BOOL mvp = mp && ml >= 64;
    if (mvp) memcpy(M, mp, 64);
    if (pso->_rvTexMatrix && tp && tl >= 16) memcpy(tm, tp, tl >= 32 ? 32 : 16);
    const double vx = e->_hasVp ? e->_vp.originX : 0, vy = e->_hasVp ? e->_vp.originY : 0;
    const double vw = e->_hasVp ? e->_vp.width : (double)dst->_width;
    const double vh = e->_hasVp ? e->_vp.height : (double)dst->_height;
    const uint8_t *ip = NULL;
    NSUInteger ipLen = 0;
    if (indexed && malum_is_cls(ibObj, "MalumV3DBuffer")) {
        MalumV3DBuffer *ib = (MalumV3DBuffer *)ibObj;
        if (ib->_contents && ibo < ib->_length) {
            ip = (const uint8_t *)ib->_contents + ibo;
            ipLen = ib->_length - ibo;
        }
    }
    NSUInteger gl = 0, cl = 0;
    const uint8_t *gb = rv_enc_vbuf(e, 1, &gl), *cfg = rv_enc_vbuf(e, 0, &cl);
    MalumGeometry geometry = {0};
    if (pso->_rvVs == RV_VS_QC_GEN) geometry = malum_geometry(cfg, cl, pso->_packedVertexColor);
    /* x, y, u0, v0, u1, v1: least and greatest over the draw's first vertices */
    float lo[6], hi[6];
    unsigned got = 0;
    for (NSUInteger k = 0; mvp && k < cnt && k < 96; ++k) {
        int64_t vid = (int64_t)(vstart + k);
        if (indexed) {
            const NSUInteger is = it == 1u ? 4u : 2u;
            if (!ip || (k + 1) * is > ipLen) break;
            vid = (int64_t)(it == 1u ? ((const uint32_t *)ip)[k] : ((const uint16_t *)ip)[k]) + bv;
        }
        if (vid < 0) continue;
        float a[4][4] = {{0, 0, 0, 1}, {0}, {0}, {0}};
        if (pso->_rvVs == RV_VS_QC_GEN) {
            if (!gb || !geometry.stride ||
                !malum_vertex(geometry, gb, gl, (size_t)vid, a[0], a[1], a[2], a[3]))
                continue;
        } else {
            int ok = 0;
            for (int q = 0; q < 3; ++q) {
                if (!pso->_rvAttrFmt[q]) continue;
                const NSUInteger s = pso->_rvAttrBuf[q];
                NSUInteger bl = 0;
                const uint8_t *bp = rv_enc_vbuf(e, s, &bl);
                if (!bp || s >= 8) continue;
                const uint64_t at =
                    (pso->_rvStep[s] == 1u ? (uint64_t)vid : 0) * pso->_rvStride[s] + pso->_rvAttrOff[q];
                if (at >= bl) continue;
                const int f = rv_fetch_attr(bp + at, bp + bl, pso->_rvAttrFmt[q], a[q]);
                if (!q) ok = f;
            }
            if (!ok) continue;
        }
        const float w = M[3] * a[0][0] + M[7] * a[0][1] + M[11] * a[0][2] + M[15] * a[0][3];
        if (!(w > 1e-6f)) continue;
        const float x = (M[0] * a[0][0] + M[4] * a[0][1] + M[8] * a[0][2] + M[12] * a[0][3]) / w;
        const float y = (M[1] * a[0][0] + M[5] * a[0][1] + M[9] * a[0][2] + M[13] * a[0][3]) / w;
        const float p[6] = {(float)(vx + (x + 1.0) * 0.5 * vw),
                            (float)(vy + (1.0 - y) * 0.5 * vh),
                            a[1][0] * tm[0] + tm[2],
                            a[1][1] * tm[1] + tm[3],
                            a[2][0] * tm[4] + tm[6],
                            a[2][1] * tm[5] + tm[7]};
        for (int i = 0; i < 6; ++i) {
            if (!got || p[i] < lo[i]) lo[i] = p[i];
            if (!got || p[i] > hi[i]) hi[i] = p[i];
        }
        ++got;
    }
    char g[200], b[420], s[80];
    if (got)
        snprintf(g, sizeof(g),
                 "at=[%.1f,%.1f..%.1f,%.1f] tc0=[%.4f,%.4f..%.4f,%.4f] tc1=[%.4f,%.4f..%.4f,%.4f]", lo[0],
                 lo[1], hi[0], hi[1], lo[2], lo[3], hi[2], hi[3], lo[4], lo[5], hi[4], hi[5]);
    else
        snprintf(g, sizeof(g), "at=?");
    size_t n = rv_glass_tex(b, sizeof(b), "dst", 0, dst, nil);
    for (int i = 0; i < 16; ++i)
        n += rv_glass_tex(b + n, sizeof(b) - n, "t", i, e->_textures.fragment[i], dst);
    s[0] = 0;
    if (e->_hasScissor)
        snprintf(s, sizeof(s), " sc=%lu,%lu+%lux%lu", (unsigned long)e->_scissor.x,
                 (unsigned long)e->_scissor.y, (unsigned long)e->_scissor.width,
                 (unsigned long)e->_scissor.height);
    const RvWsAir *w = (const RvWsAir *)pso->_rvAir;
    /* fetch: fc_framebuffer_fetch (constant 4 of QuartzCore's fixed_frag functions), - when not set */
    const char *fetch = w && (w->fc.set[0] & 16u) ? (w->fc.bytes[4][0] ? "1" : "0") : "-";
    const MalumV3DSamplerState *sm = e->_fragSamp[0];
    rv_glass_log("D %s e=%lx %.40s+%.60s fs=%d n=%lu vp=%.0f,%.0f+%.0fx%.0f%s %s fetch=%s bl=%d(%u,%u) "
                 "s0=%d%d%d%s",
                 route, (unsigned long)((uintptr_t)e >> 4) & 0xfffffu,
                 pso->_vertName ? [pso->_vertName UTF8String] : "-",
                 pso->_fragName ? [pso->_fragName UTF8String] : "-", pso->_rvFs, (unsigned long)cnt, vx, vy,
                 vw, vh, s, g, fetch, pso->_rvBlend, pso->_rvSrcRGB, pso->_rvDstRGB,
                 sm ? sm->_rvNormalized : -1, sm ? sm->_rvLinear : -1, sm ? (int)sm->_rvMip : -1, b);
}
/* "glassdump" (malum_on): what a glass_background draw reads and writes, to /private/tmp/malum_glassdump.
 * NN.txt has the draw's bindings; NN-t3, NN-t4 (backdrop, shape) and NN-before, NN-after (the target
 * inside the scissor) are raw rows without padding. The last 32 draws are kept, 600 draws at most.
 * Called before the draw with slot -1 it returns the slot to pass again after it. Synchronous. */
static void rv_glass_dump_rows(int slot, const char *name, MalumV3DTexture *t, MTLScissorRect c) {
    uint8_t *p = NULL;
    NSUInteger pitch = 0, w = 0, h = 0;
    if (!t) return;
    rv_tex_sync_for_cpu(t);
    if (!malum_tex_level(t, 0, &p, &pitch, &w, &h) || c.x >= w || c.y >= h) return;
    if (c.width > w - c.x) c.width = w - c.x;
    if (c.height > h - c.y) c.height = h - c.y;
    char path[120];
    snprintf(path, sizeof(path), "/private/tmp/malum_glassdump/%02d-%s-%lux%lu-f%lu.raw", slot, name,
             (unsigned long)c.width, (unsigned long)c.height, (unsigned long)t->_pixelFormat);
    const int fd = open(path, 0x0601, 0644);
    if (fd < 0) return;
    const NSUInteger bpp = malum_bpp(t->_pixelFormat);
    for (NSUInteger y = 0; y < c.height; ++y)
        (void)write(fd, p + (c.y + y) * pitch + c.x * bpp, c.width * bpp);
    close(fd);
}
static void rv_glass_dump_hex(int fd, const char *name, int i, const uint8_t *p, NSUInteger n) {
    char b[1100];
    if (!p || !n) return;
    if (n > 512) n = 512;
    int k = snprintf(b, sizeof(b), "%s%d ", name, i);
    for (NSUInteger j = 0; j < n; ++j)
        k += snprintf(b + k, sizeof(b) - (size_t)k, "%02x", p[j]);
    b[k++] = '\n';
    (void)write(fd, b, (size_t)k);
}
static int rv_glass_dump(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso, int slot) {
    static int sDraws;
    MalumV3DTexture *dst = e->_colorTex;
    if (!MALUM_GRAPHICS_DIAGNOSTICS || !gIsWindowServer || !dst || !e->_hasScissor) return -1;
    if (slot < 0) {
        if (sDraws >= 600 || !pso->_fragName || !rv_on_word("glassdump")) return -1;
        if (![pso->_fragName hasPrefix:@"glass_background"]) return -1;
    }
    rv_ws_air_pass_end(e);
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
    mfrp_desktop_barrier();
    const MTLScissorRect all = {0, 0, 4096, 4096};
    if (slot >= 0) {
        rv_glass_dump_rows(slot, "after", dst, e->_scissor);
        return slot;
    }
    slot = sDraws++ % 32;
    (void)mkdir("/private/tmp/malum_glassdump", 0755);
    rv_glass_dump_rows(slot, "before", dst, e->_scissor);
    rv_glass_dump_rows(slot, "t3", e->_textures.fragment[3], all);
    rv_glass_dump_rows(slot, "t4", e->_textures.fragment[4], all);
    char b[400];
    snprintf(b, sizeof(b), "/private/tmp/malum_glassdump/%02d.txt", slot);
    const int fd = open(b, 0x0601, 0644);
    if (fd < 0) return slot;
    int n = snprintf(
        b, sizeof(b), "draw %d %.60s target %lux%lu scissor %lu %lu %lu %lu viewport %g %g %g %g\n",
        sDraws - 1, [pso->_fragName UTF8String], (unsigned long)dst -> _width, (unsigned long)dst -> _height,
        (unsigned long)e -> _scissor.x, (unsigned long)e->_scissor.y, (unsigned long)e->_scissor.width,
        (unsigned long)e->_scissor.height, e->_vp.originX, e->_vp.originY, e->_vp.width, e->_vp.height);
    if (n > 0) (void)write(fd, b, (size_t)n < sizeof(b) ? (size_t)n : sizeof(b) - 1);
    for (int i = 0; i < 12; ++i) {
        MalumV3DBuffer *f = e->_fbufs[i];
        if (e->_fragmentData[i].length)
            rv_glass_dump_hex(fd, "f", i, malum_inline_bytes(&e->_fragmentData[i]),
                              e->_fragmentData[i].length);
        else if (f && f->_contents && e->_foffs[i] < f->_length)
            rv_glass_dump_hex(fd, "f", i, (const uint8_t *)f->_contents + e->_foffs[i],
                              f->_length - e->_foffs[i]);
    }
    for (int i = 0; i < 4; ++i) {
        NSUInteger len = 0;
        const uint8_t *v = rv_enc_vbuf(e, (NSUInteger)i, &len);
        rv_glass_dump_hex(fd, "v", i, v, len);
    }
    close(fd);
    return slot;
}
/* The encoder's AIR pass, on all its colour attachments: 'mt' is the first. It draws over what earlier
 * passes of the encoder left; with several attachments the first pass does their load actions. */
static BOOL rv_ws_air_pass_open(MalumV3DRenderCommandEncoder *e, const struct mfcs_texture *mt, char *err,
                                size_t errSize) {
    MalumV3DTexture *dst = e->_colorTex;
    struct mfrp_pass_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.width = mt->width;
    pd.height = mt->height;
    for (unsigned i = 0; i < (e->_targets ? e->_targets : 1u); ++i) {
        struct mfcs_texture more;
        MalumV3DTexture *t = i ? e->_moreTex[i - 1] : dst;
        if (!t) continue;
        if (i) {
            if (t->_parentBuf) {
                snprintf(err, errSize, "colour attachment %u is in a buffer", i);
                return NO;
            }
            rv_app_tex(&more, t, NULL);
            /* as on Apple's GPUs, a pass covers what its smallest attachment does */
            if (more.width < pd.width) pd.width = more.width;
            if (more.height < pd.height) pd.height = more.height;
        }
        const struct mfcs_texture *m = i ? &more : mt;
        struct mfrp_attachment *ca = &pd.color[i];
        ca->pixel_format = (uint32_t)t->_pixelFormat;
        ca->handle = m->handle;
        ca->va = m->va;
        if (MALUM_GPU_BINDS_BY_HANDLE) ca->alias = m->alias;
        ca->offset = m->offset;
        ca->width = m->width;
        ca->height = m->height;
        ca->pitch = m->pitch;
        ca->gpu_clean = m->gpu_clean;
        /* the planes of a recording are read by the CPU of another process */
        ca->no_post_sync = e->_planes && t->_iosurface ? 0 : m->no_post_sync;
        ca->load = e->_targets ? e->_loads[i] : 1; /* MTLLoadActionLoad: draw over what earlier draws left */
        ca->store = 1;
        memcpy(ca->clear, e->_clears[i], sizeof(ca->clear));
    }
    if (MALUM_GPU_HAS_TILE_OPT) mfrp_set_bin_window(gIsWindowServer && !e->_planes && !rv_off_word("airwin"));
    e->_airPass = mfrp_pass_begin(&pd, err, errSize);
    if (!e->_airPass) return NO;
    if (gIsWindowServer && !e->_planes) malum_gpu_batch_prepare(e->_airPass);
    memset(e->_loads, 1, sizeof(e->_loads));
    e->_airDst = [dst retain];
    return YES;
}
/* A clear that no draw came for: a pass without draws. */
static void rv_ws_clear_targets(MalumV3DRenderCommandEncoder *e) {
    BOOL clears = NO;
    for (unsigned i = 0; i < e->_targets; ++i)
        clears |= e->_loads[i] == 2 && (i ? e->_moreTex[i - 1] : e->_colorTex);
    if (!clears) return;
    struct mfcs_texture mt;
    char err[360] = "";
    rv_app_tex(&mt, e->_colorTex, NULL);
    mfrp_desktop_barrier();
    if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
    if (!mfcs_init(gDev.conn) || !rv_ws_air_pass_open(e, &mt, err, sizeof(err)))
        rv_ws_air_log("%u colour attachments not cleared: %s", e->_targets,
                      err[0] ? err : "V3D back end unavailable");
    memset(e->_loads, 1, sizeof(e->_loads)); /* once, also when it failed */
}
static void rv_ws_air_pass_end(MalumV3DRenderCommandEncoder *e) {
    if (!e->_airPass && e->_targets) rv_ws_clear_targets(e);
    if (!e->_airPass) return;
    struct mfrp_pass *pass = (struct mfrp_pass *)e->_airPass;
    e->_airPass = NULL;
    MalumV3DTexture *dst = e->_airDst;
    e->_airDst = nil;
    const uint32_t n = e->_airDraws;
    e->_airDraws = 0;
    if (dst && dst->_viewOf) rv_tex_damage_all(dst);
    char err[360];
    uint64_t us = 0;
    if (e->_airMir) {
        /* A mirror upload is a CPU write, even for read-only shader inputs. A pass folded into the
         * compositor's open job (airfold) is not waited for: the bytes its draws read stay the same
         * until their command buffer completes, so the upload writes what is there already. */
        for (NSUInteger i = e->_airMir->uploaded; i < e->_airMir->n; ++i) {
            MalumV3DBuffer *b = e->_airMir->b[i];
            if (b->_iosurface) mfrp_desktop_barrier();
            if (!rv_ws_mirror_queue()) mfrp_wait_draw(b->_mirHandle);
        }
        rv_ws_air_upload(e->_airMir, gIsWindowServer && !rv_off_word("mirrange"));
        if (MALUM_GPU_ORDERED_MIRRORS)
            for (NSUInteger i = e->_airMir->exactFrom; e->_airMir->exact && i < e->_airMir->n; ++i)
                mfrp_pass_note_range(pass, e->_airMir->b[i]->_mirHandle, e->_airMir->rng[i].lo,
                                     e->_airMir->rng[i].hi);
    }
    if (MALUM_GPU_HAS_TILE_OPT && gIsWindowServer && dst && dst->_width >= 1280 && dst->_height >= 720 &&
        !rv_off_word("airbbox"))
        mfrp_ws_bound_draws(pass, rv_ws_air_uploaded, e->_airMir);
    MalumV3DTexture *root = rv_tex_root(dst);
    uint64_t stored;
    /* Only a complete, tracked IOSurface can defer its damage notification.
     * The kernel pins every binding. Mirror reuse waits on the same receipt. */
    const BOOL trackedSurface = gIsWindowServer && !e->_planes && root && root == dst && root->_iosurface &&
                                root->_boHandle && IOSurfaceGetID(root->_iosurface);
    if (root && e->_cb && !e->_planes && !root->_parentBuf &&
        (trackedSurface || (!root->_iosurface && (gIsWindowServer || !e->_airMir || !e->_airMir->n)))) {
        if (gIsWindowServer)
            malum_gpu_batch_enqueue(pass, &e->_cb->_renderTicket);
        else
            mfrp_enqueue(pass, &e->_cb->_renderTicket);
    }
    if (gIsWindowServer)
        mfrp_set_async(rv_ws_pass_order()); /* the copies made at its end (rp_copy_shadows) */
    const int ok = rv_end_color_pass(pass, root, &stored, &us, err, sizeof(err));
    if (e->_airMir) {
        if (ok && !gIsWindowServer) rv_mirror_writeback(e->_airMir);
        rv_mirror_free(e->_airMir);
    }
    ++gRvAirStat.passes;
    if (!ok) {
        rv_tex_damage_all(dst);
        gRvAirStat.lost += n;
        rv_ws_air_log("pass of %u draws on %ux%u failed: %s", n, dst ? (unsigned)dst->_width : 0u,
                      dst ? (unsigned)dst->_height : 0u, err);
        char m[440];
        snprintf(m, sizeof(m), "WindowServer AIR render pass of %u draws failed: %s", n, err);
        malum_public_log(m);
    } else {
        if (dst) {
            rv_cs_mark(dst->_contents, 0);
            rv_tex_finish_gpu_draw(dst, 1, stored);
            if (dst->_viewOf || e->_targets) rv_tex_damage_all(dst);
        }
        for (unsigned i = 1; i < e->_targets; ++i) {
            MalumV3DTexture *t = e->_moreTex[i - 1];
            if (!t) continue;
            rv_cs_mark(t->_contents, 0);
            rv_tex_mark_gpu_wrote(t, 1);
        }
        if (e->_cb) e->_cb->_gpuDurationSec += (double)us / 1e6;
    }
    if (dst) [dst release];
    static uint64_t sNext = 1;
    if (gRvAirStat.passes >= sNext) {
        sNext = sNext < 4096 ? sNext * 4 : sNext + 4096;
        uint64_t nTr = 0, nCo = 0;
        uint32_t nQ = 0, nTh = 0;
        if (MALUM_GPU_HAS_IOKIT_DIAG)
            mfrp_debug_counts(&nTr, &nCo, &nQ, &nTh); /* each distinct pipeline translated once */
        rv_ws_air_log(
            "AIR: %llu draws in %llu passes (last: %u draws, %llu us); hand path: %llu draws while their "
            "variant compiled, %llu declined; %llu lost in failed passes; mfrp: %llu translations, %llu "
            "variant compiles, %u queued, %u compile thread(s); mirrors: %llu KB copied, %llu KB not",
            (unsigned long long)gRvAirStat.draws, (unsigned long long)gRvAirStat.passes, n,
            (unsigned long long)us, (unsigned long long)gRvAirStat.compiling,
            (unsigned long long)gRvAirStat.declined, (unsigned long long)gRvAirStat.lost,
            (unsigned long long)nTr, (unsigned long long)nCo, nQ, nTh,
            (unsigned long long)(gRvAirStat.mirCopied >> 10),
            (unsigned long long)(gRvAirStat.mirSkipped >> 10));
        rv_mir_tally_log();
    }
}
/* One WindowServer draw with the pipeline's AIR, into the encoder's AIR pass: returns NO (with
 * nothing drawn) when it cannot be bound or its variant is not compiled yet. */
static BOOL rv_ws_air_draw(MalumV3DRenderCommandEncoder *e, MalumV3DRenderPipelineState *pso, NSUInteger pt,
                           NSUInteger vstart, NSUInteger cnt, BOOL indexed, id ibObj, NSUInteger ibo,
                           NSUInteger it, NSInteger bv, BOOL dynamicShader) {
    RvWsAir *w = (RvWsAir *)pso->_rvAir;
    char err[360];
    if (pso->_rvAirState == 1) rv_ws_air_make(pso);
    if (pso->_rvAirState != 2) return NO;
    MalumV3DTexture *dst = e->_colorTex;
    struct rv_mirror_set mir; /* this draw's mirrored buffers (the pass keeps them) */
    memset(&mir, 0, sizeof(mir));
    struct mfcs_texture mt;
    rv_app_tex(&mt, dst, &mir);
    if (!mt.handle) {
        rv_mirror_free(&mir);
        rv_ws_air_decline(pso, "target has no GPU memory");
        return NO;
    }
    /* A view can point into an imported output under another handle.
     * Only whole IOSurface stores have a tracked damage record. */
    if (mt.surface_id && (dst->_viewOf || dst->_parentBuf)) mfrp_desktop_barrier();
    struct mfrp_draw_state st;
    memset(&st, 0, sizeof(st));
    st.pipeline = (struct mfrp_pipeline *)pso->_mfrp;
    const char *bad = NULL;
    uint32_t texMirrors = 0; /* vertex bindings in bits 0–15, fragment bindings in 16–31 */
    for (int s = 0; s < 2 && !bad; ++s) {
        struct mfrp_stage_bindings *sb = s ? &st.fs : &st.vs;
        for (int i = 0; i < 16 && !bad; ++i) {
            const MalumInlineData *slot =
                s ? (i < 12 ? &e->_fragmentData[i] : NULL) : (i < 8 ? &e->_vertexData[i] : NULL);
            MalumV3DBuffer *b = s ? e->_fbufs[i] : e->_vbufs[i];
            if (slot && slot->length) {
                sb->buffers[i].bytes = malum_inline_bytes(slot);
                sb->buffers[i].bytes_len = (uint32_t)slot->length;
            } else if (b) {
                uint32_t bh = 0, bva = 0;
                const NSUInteger off = s ? e->_foffs[i] : e->_voffs[i];
                if (!rv_buf_gpu(b, &bh, &bva)) {
                    bad = "buffer without GPU memory";
                    break;
                }
                rv_mirror_note(&mir, b);
                sb->buffers[i].handle = bh;
                sb->buffers[i].va = bva;
                sb->buffers[i].owned_bo = rv_owned_buffer(b);
                if (b->_iosurface) sb->buffers[i].surface_id = IOSurfaceGetID(b->_iosurface);
                sb->buffers[i].offset = rv_bind_offset(b, off);
                sb->buffers[i].size = off < b->_length ? (uint32_t)(b->_length - off) : 0;
                if (s && b->_contents && off < b->_length)
                    sb->buffers[i].contents = (const uint8_t *)b->_contents + off;
            }
            MalumV3DTexture *t = s ? e->_textures.fragment[i] : e->_textures.vertex[i];
            if (t && s && t->_rvYccOrder == 3) t = rv_ycc_source(e, t);
            if (t) {
                for (unsigned k = 1; k < e->_targets && !bad; ++k)
                    if (e->_moreTex[k - 1] && t->_contents == e->_moreTex[k - 1]->_contents)
                        bad = "a texture is also a further colour attachment";
                if (bad) break;
                if (t == dst || t->_contents == dst->_contents) {
                    snprintf(err, sizeof(err), "texture %d aliases render target %lux%lu at mip %lu", i,
                             dst->_width, dst->_height, dst->_rvBaseLevel);
                    bad = err;
                    break;
                }
                rv_app_shader_tex(&sb->textures[i], t, &mir);
                if (!sb->textures[i].handle) {
                    if (!t->_contents || t->_iosurface || t->_parentBuf || t->_boHandle) {
                        bad = "texture without GPU memory";
                        break;
                    }
                    texMirrors |= 1u << (s * 16 + i);
                }
            }
            if (s) rv_app_sampler(&sb->samplers[i], e->_fragSamp[i]);
        }
    }
    if (bad) {
        rv_mirror_free(&mir);
        rv_ws_air_decline(pso, bad);
        return NO;
    }
    if (e->_hasVp) {
        st.viewport[0] = e->_vp.originX;
        st.viewport[1] = e->_vp.originY;
        st.viewport[2] = e->_vp.width;
        st.viewport[3] = e->_vp.height;
        st.viewport[4] = e->_vp.znear;
        st.viewport[5] = e->_vp.zfar;
    } else {
        st.viewport[2] = mt.width;
        st.viewport[3] = mt.height;
        st.viewport[5] = 1.0;
    }
    if (e->_hasScissor) {
        st.has_scissor = 1;
        st.scissor[0] = (uint32_t)e->_scissor.x;
        st.scissor[1] = (uint32_t)e->_scissor.y;
        st.scissor[2] = (uint32_t)e->_scissor.width;
        st.scissor[3] = (uint32_t)e->_scissor.height;
    }
    st.cull_mode = e->_cullBack ? 2 : 0; /* MTLCullModeBack, Metal's default (clockwise) winding */
    st.depth_compare = 7;                /* no depth attachment */
    /* "values" in malum_off: large shaders read every value from their buffers again, and QuartzCore's
     * generic one its configuration: all of it is compiled, half a minute on this thread */
    st.fs_values = !rv_off_word("values");
    struct mfrp_draw dr;
    memset(&dr, 0, sizeof(dr));
    dr.primitive = (uint8_t)pt;
    dr.vertex_start = (uint32_t)vstart;
    dr.vertex_count = (uint32_t)cnt;
    dr.instance_count = 1;
    if (indexed) {
        uint32_t bh = 0, bva = 0;
        if (!malum_is_cls(ibObj, "MalumV3DBuffer") || !rv_buf_gpu((MalumV3DBuffer *)ibObj, &bh, &bva)) {
            rv_mirror_free(&mir);
            rv_ws_air_decline(pso, "index buffer without GPU memory");
            return NO;
        }
        rv_mirror_note(&mir, (MalumV3DBuffer *)ibObj);
        dr.indexed = 1;
        dr.index_type = (uint8_t)(it == 1u ? 1 : 0);
        dr.index.handle = bh;
        dr.index.va = bva;
        dr.index.offset = rv_bind_offset((MalumV3DBuffer *)ibObj, ibo);
        dr.index.owned_bo = rv_owned_buffer((MalumV3DBuffer *)ibObj);
        void *surface = ((MalumV3DBuffer *)ibObj)->_iosurface;
        if (surface) dr.index.surface_id = IOSurfaceGetID(surface);
        dr.base_vertex = (int32_t)bv;
    }
    /* Avoid a full-screen UIF copy per small backdrop. Keep a live A/B
     * switch. Both variants execute QuartzCore AIR on V3D. Its argument
     * named texture0 is at air.location_index 3 (RV_VS_QC_SPC). */
    if (!strcmp(w->fn, "downsample_8_frag_lph") && mt.width <= 64 && mt.height <= 64 &&
        st.fs.textures[3].width >= 1920 && st.fs.textures[3].height >= 1080 && !rv_off_word("ds8raw"))
        st.raster_fragment_mask = 1u << 3;
    /* The 26B131 SkyLight pixel-coordinate copy spends more time
     * rebuilding its changing UIF shadow than drawing. The AIR shader
     * can fetch raster texels directly. Keep filtered draws on the TMU. */
    const struct mfcs_texture *src0 = &st.fs.textures[0];
    const struct mfcs_sampler *sm0 = &st.fs.samplers[0];
    if (gIsWindowServer && src0->handle && src0->kind == MFCS_TEX_2D && src0->pixel_format == 115 &&
        src0->width == 1920 && src0->height == 1080 && src0->levels <= 1 && src0->layers <= 1 &&
        (!src0->swizzle || src0->swizzle == MFCS_SWIZZLE_IDENTITY) && mt.pixel_format == 115 &&
        mt.width == 1920 && mt.height == 1080 && sm0->valid && e->_fragSamp[0] && e->_fragSamp[0]->_rvValid &&
        !sm0->normalized && !sm0->min_linear && !sm0->mag_linear && !sm0->mip && sm0->max_aniso <= 1 &&
        sm0->addr_s == sm0->addr_t &&
        (sm0->addr_s == MFCS_ADDR_CLAMP_EDGE || sm0->addr_s == MFCS_ADDR_CLAMP_ZERO) &&
        !strcmp(w->vn, "SimpleVertex") && !strcmp(w->fn, "SimpleTextureFragment") && !rv_off_word("skyraw"))
        st.raster_fragment_mask |= 1u;
    /* Diagnostic A/B for full-size half-float sources. The other slots
     * still use the TMU, including small masks and lookup textures. */
    if (gIsWindowServer && rv_off_word("bigtmu")) {
        for (unsigned i = 0; i < MFCS_MAX_TEXTURES; ++i) {
            const struct mfcs_texture *tex = &st.fs.textures[i];
            if (tex->handle && tex->kind == MFCS_TEX_2D && tex->pixel_format == 115 && tex->levels <= 1 &&
                tex->width >= 1920 && tex->height >= 1080)
                st.raster_fragment_mask |= 1u << i;
        }
    }
    /* A texture that is also the pass's target is read from it (the
     * readiness check below asks for the variant mfrp_draw will use). */
    st.copy_self_reads = (uint8_t)rv_off_word("selfcopy");
    if (MALUM_GPU_HAS_TILE_OPT && e->_airPass && e->_airDst == dst)
        st.raster_fragment_mask |= mfrp_self_read_mask((struct mfrp_pass *)e->_airPass, &st);
    /* mfrp_draw takes over a pending translation or waits for the compiler.
     * A draw without a built-in renderer must not disappear on a cold cache. Nor is glass drawn by the
     * approximation meanwhile: WindowServer redraws only what is damaged, so a menu or the Dock kept that
     * look until something else changed there. "glassdefer" in malum_off: the approximation, as before. */
    const BOOL waitCompile = !MALUM_GPU_HAS_COMPOSITOR || w->needsShader || dynamicShader || e->_planes ||
                             (w->glass && !rv_off_word("glassdefer"));
    const int ready = waitCompile ? 1 : mfrp_draw_ready(&st, err, sizeof(err));
    if (ready < 0) {
        rv_mirror_free(&mir);
        rv_ws_air_decline(pso, err);
        return NO;
    }
    if (ready == 0) {
        rv_mirror_free(&mir);
        rv_ws_air_compiling(pso);
        return NO;
    }
    if (gIsWindowServer) mfrp_set_async(rv_ws_pass_order());
    /* hostmirror: a texture in host memory (only the CPU writes those) whose mirror is up to date is an input like
     * any other. The barrier below, for an upload, would end the display's open job and wait for it. */
    if (gIsWindowServer && !rv_off_word("hostmirror"))
        for (int i = 0; i < 32; ++i) {
            const int s = i / 16, k = i % 16;
            if ((texMirrors & (1u << i)) &&
                rv_cs_tex_mirrored(s ? &st.fs.textures[k] : &st.vs.textures[k],
                                   s ? e->_textures.fragment[k] : e->_textures.vertex[k]))
                texMirrors &= ~(1u << i);
        }
    /* Pending GPU work (this target, the textures it samples) lands first. With airfold the display's open
     * job may stay open: the pass joins it, or mfrp ends it before the pass runs. */
    if (texMirrors || !gIsWindowServer) {
        mfrp_desktop_barrier();
        if (MALUM_GPU_HAS_COMPOSITOR) mfws_flush();
    } else if (MALUM_GPU_HAS_COMPOSITOR) {
        struct mfws_use uses[2 * (MFCS_MAX_BUFFERS + MFCS_MAX_TEXTURES) + MFRP_MAX_RTS];
        unsigned n = 0;
        for (unsigned i = 1; i < e->_targets; ++i) {
            struct mfcs_texture more;
            if (!e->_moreTex[i - 1]) continue;
            rv_app_tex(&more, e->_moreTex[i - 1], NULL);
            if (more.handle) uses[n++] = (struct mfws_use){more.handle, more.surface_id, true};
        }
        for (int sg = 0; sg < 2; ++sg) {
            const struct mfrp_stage_bindings *sb = sg ? &st.fs : &st.vs;
            for (unsigned i = 0; i < MFCS_MAX_BUFFERS; ++i)
                if (sb->buffers[i].handle)
                    uses[n++] = (struct mfws_use){sb->buffers[i].handle, sb->buffers[i].surface_id, true};
            for (unsigned i = 0; i < MFCS_MAX_TEXTURES; ++i)
                if (sb->textures[i].handle)
                    uses[n++] = (struct mfws_use){sb->textures[i].handle, sb->textures[i].surface_id,
                                                  !sg || !sb->textures[i].gpu_clean};
        }
        if (dr.indexed) uses[n++] = (struct mfws_use){dr.index.handle, dr.index.surface_id, true};
        const struct mfws_use target = {mt.handle, mt.surface_id};
        mfws_flush_air(&target, uses, n, MFWS_AIR_FOLDS | (rv_ws_fold_queue() ? MFWS_AIR_QUEUED : 0));
    }
    /* The AIR render pass samples these textures without writing to them. Upload after
     * flushing so the mirror sees the results of any earlier compositor work. */
    if (texMirrors) {
        for (int s = 0; s < 2; ++s) {
            struct mfrp_stage_bindings *sb = s ? &st.fs : &st.vs;
            for (int i = 0; i < 16; ++i) {
                if (!(texMirrors & (1u << (s * 16 + i)))) continue;
                MalumV3DTexture *t = s ? e->_textures.fragment[i] : e->_textures.vertex[i];
                if (!rv_cs_tex_mirror(&sb->textures[i], t)) {
                    rv_mirror_free(&mir);
                    rv_ws_air_decline(pso, "could not mirror host texture for sampling");
                    return NO;
                }
            }
        }
    }
    if (e->_airPass && (e->_airDst != dst || e->_airDraws >= RV_AIR_PASS_DRAWS)) rv_ws_air_pass_end(e);
    if (!e->_airPass) {
        if (!rv_ws_air_pass_open(e, &mt, err, sizeof(err))) {
            rv_mirror_free(&mir);
            rv_ws_air_decline(pso, err);
            return NO;
        }
        if (gIsWindowServer && !e->_planes && dst->_iosurface && !dst->_viewOf) {
            mfrp_track_output(e->_airPass,
                              (struct mfrp_output){IOSurfaceGetID(dst->_iosurface), dst->_boHandle,
                                                   (uint32_t)dst->_width, (uint32_t)dst->_height,
                                                   (uint32_t)dst->_pitch, rv_sd_region});
        }
        if (!e->_airMir) {
            e->_airMir = (struct rv_mirror_set *)calloc(1, sizeof(struct rv_mirror_set));
            if (e->_airMir) e->_airMir->ranged = 1;
        }
        if (MALUM_GPU_HAS_PASS_SPLIT && e->_airMir)
            mfrp_pass_set_prepare_split(e->_airPass, rv_mirror_prepare_render, e->_airMir);
    }
    if (!mfrp_draw((struct mfrp_pass *)e->_airPass, &st, &dr, err, sizeof(err))) {
        /* not recorded; the pass's earlier draws stand */
        rv_mirror_free(&mir);
        rv_ws_air_decline(pso, err);
        return NO;
    }
    if (e->_airMir) {
        rv_ws_air_note_draw(e, w, &st, &dr, &mir, dst, indexed ? (MalumV3DBuffer *)ibObj : nil);
    } else {
        for (NSUInteger i = 0; i < mir.n; ++i) {
            mfrp_desktop_barrier();
            rv_buf_upload(mir.b[i]);
        }
    }
    rv_mirror_free(&mir);
    ++e->_airDraws;
    static uint32_t sDraws = 0;
    ++gRvAirStat.draws;
    if (++sDraws <= 8)
        rv_ws_air_log("draw %u %s + %s on %ux%u pf=%u (pass draw %u)", sDraws, w->vn, w->fn, mt.width,
                      mt.height, (unsigned)dst->_pixelFormat, e->_airDraws);
    return YES;
}
