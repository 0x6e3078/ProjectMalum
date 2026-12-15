/*
 * Replay of one WindowServer frame recorded by the Metal plug-in (see malum_cap_* in MalumV3DMetal.m) through the
 * Metal-over-Gallium library: rwa_smoke LIB MANIFEST replay DIR. Included into rwa_smoke.c.
 * SPDX-License-Identifier: MIT
 */
static const char *replay_dir;
static const char *replay_file = "frame.txt";

struct pipe_ent {
    char label[160];
    struct spec *v, *fs;
    struct rwa_render_shape shape;
    struct rwa_render *r;
    struct rwa_render_info info;
    int tried;
    char why[600];
};
static struct pipe_ent pipes[200];
static unsigned npipes_t;

struct rtex {
    uint64_t id;
    struct rwa_texture *t;
    unsigned w, h, fmt;
    int is_rt;
};
static struct rtex rtexs[400];
static unsigned nrtex;

struct bufent {
    char name[80];
    struct rwa_buffer *b;
};
static struct bufent bufcache[1500];
static unsigned nbufcache;

static struct rtex *rt_find(uint64_t id) {
    for (unsigned i = 0; i < nrtex; i++)
        if (rtexs[i].id == id) return &rtexs[i];
    return NULL;
}

static void *blob_load(const char *name, size_t *len) {
    char path[400];
    snprintf(path, sizeof path, "%s/%s", replay_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *p = malloc(n > 0 ? (size_t)n : 1);
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        p = NULL;
    }
    fclose(f);
    if (len) *len = (size_t)n;
    return p;
}

static struct rwa_buffer *buf_from_blob(struct rwa_device *dev, const char *name) {
    for (unsigned i = 0; i < nbufcache; i++)
        if (!strcmp(bufcache[i].name, name)) return bufcache[i].b;
    size_t n = 0;
    void *p = blob_load(name, &n);
    if (!p) return NULL;
    char why[300] = "";
    struct rwa_buffer *b = rwa_buffer_create(dev, n < 16 ? 16 : (n + 15) & ~(size_t)15, why, sizeof why);
    if (b) {
        memset(rwa_buffer_map(b), 0, rwa_buffer_size(b));
        memcpy(rwa_buffer_map(b), p, n);
    }
    free(p);
    if (nbufcache < 1500) {
        snprintf(bufcache[nbufcache].name, sizeof bufcache[0].name, "%s", name);
        bufcache[nbufcache++].b = b;
    }
    return b;
}

static unsigned replay_bpp(unsigned fmt) {
    if (fmt == 1 || fmt == 10 || fmt == 11) return 1;
    if (fmt == 30 || fmt == 31) return 2;
    if (fmt == 115) return 8;
    return 4;
}

static int replay_blob_fits(size_t len, unsigned w, unsigned h, unsigned fmt, unsigned pitch) {
    size_t row = (size_t)w * replay_bpp(fmt);
    return w && h && pitch >= row && len >= row && h - 1 <= (len - row) / pitch;
}

static struct rtex *tex_new(struct rwa_device *dev, uint64_t id, unsigned w, unsigned h, unsigned fmt,
                            int is_rt, char *why, size_t ws) {
    if (nrtex >= 400) return NULL;
    struct rwa_texture_shape sh = {.pixel_format = fmt,
                                   .type = 2,
                                   .width = w,
                                   .height = h,
                                   .depth = 1,
                                   .array_length = 1,
                                   .mip_levels = 1,
                                   .sample_count = 1,
                                   .usage = 1 | (is_rt ? 4 : 0)};
    struct rwa_texture *t = rwa_texture_create(dev, &sh, why, ws);
    if (!t) return NULL;
    struct rtex *e = &rtexs[nrtex++];
    e->id = id;
    e->t = t;
    e->w = w;
    e->h = h;
    e->fmt = fmt;
    e->is_rt = is_rt;
    return e;
}

static float half_to_f(uint16_t h) {
    unsigned e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0    ? m * (1.0f / 16777216.0f)
              : e == 31 ? 65504.0f
                        : (1.0f + m / 1024.0f) * (float)(1u << (e < 15 ? 0 : e - 15)) /
                              (e < 15 ? (float)(1u << (15 - e)) : 1.0f);
    return h & 0x8000 ? -v : v;
}

enum rp_texture_kind {
    RP_TEXTURE_UNBOUND,
    RP_TEXTURE_TARGET,
    RP_TEXTURE_BLOB,
    RP_TEXTURE_UNCAPTURED,
};

struct rp_state {
    char label[200];
    unsigned prim, start, count, indexed, itype, inst;
    long bv;
    char ibl[96];
    int have_vp, have_sc;
    float vp[6];
    unsigned sc[4];
    char vb[16][96], fb[16][96];
    struct {
        enum rp_texture_kind kind;
        uint64_t id;
        unsigned w, h, fmt, pitch, sw;
        char blob[96], alpha[96];
    } ft[32];
};

static unsigned rp_ndraw, rp_ok, rp_nopipe, rp_refused;
static char rp_sentences[24][200];
static unsigned rp_sentence_n[24], rp_nsent;

static void rp_note(const char *label, const char *why) {
    char key[200];
    snprintf(key, sizeof key, "%.60s: %.130s", label, why);
    for (unsigned i = 0; i < rp_nsent; i++)
        if (!strcmp(rp_sentences[i], key)) {
            rp_sentence_n[i]++;
            return;
        }
    if (rp_nsent < 24) {
        snprintf(rp_sentences[rp_nsent], sizeof rp_sentences[0], "%s", key);
        rp_sentence_n[rp_nsent++] = 1;
    }
}

/* A texture view's swizzle (MTLTextureSwizzleChannels: Zero 0, One 1, Red 2, Green 3, Blue 4, Alpha 5, one byte per output channel
 * r, g, b, a from the low byte) applied to the texels, giving RGBA8: the library has no texture swizzle, and CoreAnimation reads its
 * RG8 masks through one. NULL when the source format is not one of the few it is used on. */
static unsigned char *bake_swizzle(const unsigned char *src, unsigned fmt, unsigned w, unsigned h,
                                   unsigned pitch, unsigned sw) {
    unsigned bpp = fmt == 1 || fmt == 10 ? 1 : fmt == 30 ? 2 : (fmt == 70 || fmt == 80) ? 4 : 0;
    if (!bpp) return NULL;
    unsigned char *out = malloc((size_t)w * h * 4);
    if (!out) return NULL;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            const unsigned char *p = src + (size_t)y * pitch + (size_t)x * bpp;
            unsigned char c[6] = {0, 255, 0, 0, 0, 255}; /* Zero, One, R, G, B, A */
            if (fmt == 1)
                c[5] = p[0];
            else if (fmt == 10)
                c[2] = p[0];
            else if (fmt == 30) {
                c[2] = p[0];
                c[3] = p[1];
            } else if (fmt == 70) {
                c[2] = p[0];
                c[3] = p[1];
                c[4] = p[2];
                c[5] = p[3];
            } else {
                c[2] = p[2];
                c[3] = p[1];
                c[4] = p[0];
                c[5] = p[3];
            }
            unsigned char *o = out + ((size_t)y * w + x) * 4;
            for (int k = 0; k < 4; k++) {
                unsigned code = (sw >> (8 * k)) & 0xff;
                o[k] = c[code > 5 ? 2 + k : code];
            }
        }
    return out;
}

static void rp_exec(struct rwa_device *dev, struct rp_state *s, struct rtex *cur) {
    char why[1024] = "";
    rp_ndraw++;
    struct pipe_ent *pe = NULL;
    for (unsigned i = 0; i < npipes_t; i++)
        if (!strcmp(pipes[i].label, s->label)) {
            pe = &pipes[i];
            break;
        }
    if (!pe) {
        rp_nopipe++;
        rp_note(s->label, "no pipeline in the manifest");
        return;
    }
    if (!cur) {
        rp_refused++;
        rp_note(s->label, "no render target");
        return;
    }
    if (!pe->tried) {
        pe->tried = 1;
        pe->shape.color_format[0] =
            cur->fmt; /* the pass's own format: a pipeline is made for the attachment it draws to */
        pe->r = rwa_render_create(dev, pe->v->bc, pe->v->bcsize, pe->v->base, pe->fs->bc, pe->fs->bcsize,
                                  pe->fs->base, &pe->shape, &pe->info, pe->why, sizeof pe->why);
    }
    if (!pe->r) {
        rp_refused++;
        rp_note(s->label, pe->why);
        return;
    }

    struct rwa_buffer *vbufs[16] = {0}, *fbufs[16] = {0};
    struct rwa_vertex_stream streams[16];
    memset(streams, 0, sizeof streams);
    unsigned nvb = 0, nfb = 0, nstreams = 0;
    int is_stream[16] = {0};
    for (unsigned k = 0; k < RWA_MAX_VERTEX_ATTRIBUTES; k++)
        if (pe->shape.vertex_attribute[k].format && pe->shape.vertex_attribute[k].buffer_index < 16) {
            unsigned bi = pe->shape.vertex_attribute[k].buffer_index;
            is_stream[bi] = 1;
            if (bi + 1 > nstreams) nstreams = bi + 1;
        }
    for (unsigned i = 0; i < 16; i++) {
        if (s->vb[i][0]) {
            struct rwa_buffer *b = buf_from_blob(dev, s->vb[i]);
            if (is_stream[i])
                streams[i].buffer = b;
            else {
                vbufs[i] = b;
                nvb = i + 1;
            }
        }
        if (s->fb[i][0]) {
            fbufs[i] = buf_from_blob(dev, s->fb[i]);
            nfb = i + 1;
        }
    }
    struct rwa_texture *ftex[32] = {0};
    unsigned nft = 0;
    for (unsigned i = 0; i < 32; i++) {
        if (s->ft[i].kind == RP_TEXTURE_UNBOUND) continue;
        if (s->ft[i].kind == RP_TEXTURE_UNCAPTURED) {
            rp_refused++;
            snprintf(why, sizeof why, "texture slot %u was bound but its contents were not captured", i);
            rp_note(s->label, why);
            return;
        }
        struct rtex *e = rt_find(s->ft[i].id);
        if (!e && s->ft[i].kind == RP_TEXTURE_BLOB) {
            size_t n = 0;
            void *p = blob_load(s->ft[i].blob, &n);
            unsigned fmt = s->ft[i].fmt, pitch = s->ft[i].pitch;
            unsigned char *baked = NULL;
            if (!p || !replay_blob_fits(n, s->ft[i].w, s->ft[i].h, fmt, pitch)) {
                free(p);
                rp_refused++;
                rp_note(s->label, "missing or short sampled texture blob");
                return;
            }
            if (s->ft[i].sw && s->ft[i].sw != 0x05040302u) {
                baked = bake_swizzle(p, fmt, s->ft[i].w, s->ft[i].h, pitch, s->ft[i].sw);
                if (baked) {
                    free(p);
                    p = baked;
                    fmt = 70;
                    pitch = s->ft[i].w * 4;
                }
            }
            e = tex_new(dev, s->ft[i].id, s->ft[i].w, s->ft[i].h, fmt, 0, why, sizeof why);
            if (!e) {
                free(p);
                rp_refused++;
                rp_note(s->label, why);
                return;
            }
            unsigned o3[3] = {0, 0, 0}, s3[3] = {e->w, e->h, 1};
            int rc = rwa_texture_write(e->t, 0, 0, o3, s3, p, pitch, why, sizeof why);
            free(p);
            if (rc) {
                rwa_texture_destroy(e->t);
                nrtex--;
                rp_refused++;
                rp_note(s->label, why);
                return;
            }
        }
        if (!e || (s->ft[i].kind == RP_TEXTURE_TARGET && !e->is_rt)) {
            rp_refused++;
            snprintf(why, sizeof why,
                     "texture slot %u refers to render target %llu with no recorded producer", i,
                     (unsigned long long)s->ft[i].id);
            rp_note(s->label, why);
            return;
        }
        ftex[i] = e->t;
        nft = i + 1;
    }
    struct rwa_sampler *fsmp[16] = {0};
    static struct rwa_sampler *dflt;
    if (!dflt) {
        struct rwa_sampler_state ss = {.address = {0, 0, 0},
                                       .min_filter = 1,
                                       .mag_filter = 1,
                                       .mip_filter = 0,
                                       .compare_function = 0,
                                       .max_anisotropy = 1,
                                       .normalized_coordinates = 1,
                                       .lod_min = 0,
                                       .lod_max = 1000};
        dflt = rwa_sampler_create(dev, &ss, why, sizeof why);
    }
    unsigned ns = pe->info.fragment_samplers > 16 ? 16 : pe->info.fragment_samplers;
    for (unsigned i = 0; i < ns; i++)
        fsmp[i] = dflt;

    struct rwa_texture *const col[1] = {cur->t};
    struct rwa_draw d;
    memset(&d, 0, sizeof d);
    d.color = col;
    d.color_count = 1;
    d.primitive = s->prim;
    d.vertex_start = s->indexed ? 0 : s->start;
    d.vertex_count = s->count;
    d.instance_count = s->inst ? s->inst : 1;
    d.vertex.buffers = vbufs;
    d.vertex.buffer_count = nvb;
    d.fragment.buffers = fbufs;
    d.fragment.buffer_count = nfb;
    d.fragment.textures = ftex;
    d.fragment.texture_count = nft;
    d.fragment.samplers = fsmp;
    d.fragment.sampler_count = ns;
    d.vertex_streams = streams;
    d.vertex_stream_count = nstreams;
    if (s->indexed) {
        d.index_buffer = s->ibl[0] && s->ibl[0] != '-' ? buf_from_blob(dev, s->ibl) : NULL;
        d.index_type = s->itype;
        d.base_vertex = (int)s->bv;
        if (!d.index_buffer) {
            rp_refused++;
            rp_note(s->label, "index data not captured");
            return;
        }
    }
    if (s->have_vp) d.viewport = s->vp;
    if (s->have_sc) d.scissor = s->sc;
    if (rwa_render_draw(pe->r, &d, why, sizeof why)) {
        rp_refused++;
        rp_note(s->label, why);
        return;
    }
    rp_ok++;
}

static void rp_dump(struct rwa_device *dev) {
    char why[300] = "";
    if (rwa_finish(dev, why, sizeof why)) printf("replay finish: %s\n", why);
    const char *out_dir = getenv("RWA_REPLAY_OUT");
    if (!out_dir || !*out_dir) out_dir = "/private/tmp";
    unsigned shown = 0;
    /* the three largest render targets, as PPM */
    unsigned order[400], n = 0;
    for (unsigned i = 0; i < nrtex; i++)
        if (rtexs[i].is_rt) order[n++] = i;
    for (unsigned a = 0; a < n; a++)
        for (unsigned b = a + 1; b < n; b++)
            if ((uint64_t)rtexs[order[b]].w * rtexs[order[b]].h >
                (uint64_t)rtexs[order[a]].w * rtexs[order[a]].h) {
                unsigned t = order[a];
                order[a] = order[b];
                order[b] = t;
            }
    for (unsigned k = 0; k < n && shown < 4; k++) {
        struct rtex *e = &rtexs[order[k]];
        unsigned bpp = e->fmt == 115 ? 8 : 4;
        unsigned char *px = malloc((size_t)e->w * e->h * bpp);
        unsigned o3[3] = {0, 0, 0}, s3[3] = {e->w, e->h, 1};
        if (!px || rwa_texture_read(e->t, 0, 0, o3, s3, px, e->w * bpp, why, sizeof why)) {
            printf("replay read %ux%u fmt %u: %s\n", e->w, e->h, e->fmt, why);
            free(px);
            continue;
        }
        char path[512];
        int len = snprintf(path, sizeof path, "%s/rwa_replay_%s_%u.ppm", out_dir, replay_file, shown);
        if (len < 0 || (size_t)len >= sizeof path) {
            printf("replay output path is too long\n");
            free(px);
            return;
        }
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", e->w, e->h);
            for (unsigned i = 0; i < e->w * e->h; i++) {
                unsigned char rgb[3];
                if (e->fmt == 115) {
                    const uint16_t *h = (const uint16_t *)(px + i * 8);
                    for (int c = 0; c < 3; c++) {
                        float v = half_to_f(h[c]);
                        v = v < 0 ? 0 : v > 1 ? 1 : v;
                        rgb[c] = (unsigned char)(v * 255.0f + 0.5f);
                    }
                } else if (e->fmt == 70 || e->fmt == 71) {
                    rgb[0] = px[i * 4];
                    rgb[1] = px[i * 4 + 1];
                    rgb[2] = px[i * 4 + 2];
                } else {
                    rgb[0] = px[i * 4 + 2];
                    rgb[1] = px[i * 4 + 1];
                    rgb[2] = px[i * 4];
                }
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
            printf("replay wrote %s (%ux%u fmt %u)\n", path, e->w, e->h, e->fmt);
            shown++;
        }
        free(px);
    }
}

static void replay(struct rwa_device *dev) {
    char path[400], line[2048], why[600] = "";
    snprintf(path, sizeof path, "%s/%s", replay_dir, replay_file);
    FILE *f = fopen(path, "r");
    if (!f) {
        perror(path);
        return;
    }
    struct rp_state s;
    memset(&s, 0, sizeof s);
    struct rtex *cur = NULL;
    unsigned npass = 0, pitch = 0;
    int awaiting_init = 0;
    while (fgets(line, sizeof line, f)) {
        char *t[24];
        unsigned nt = 0;
        for (char *p = strtok(line, " \r\n"); p && nt < 24; p = strtok(NULL, " \r\n"))
            t[nt++] = p;
        if (!nt) continue;
        if (awaiting_init && strcmp(t[0], "RTINIT")) {
            rp_note("pass load", "initial render-target contents were not captured");
            awaiting_init = 0;
        }
        if (!strcmp(t[0], "PASS") && nt >= 11) {
            npass++;
            uint64_t id = strtoull(t[1], NULL, 10);
            unsigned w = (unsigned)atoi(t[2]), h = (unsigned)atoi(t[3]), fmt = (unsigned)atoi(t[4]),
                     load = (unsigned)atoi(t[6]);
            cur = rt_find(id);
            int fresh = 0;
            if (!cur) {
                cur = tex_new(dev, id, w, h, fmt, 1, why, sizeof why);
                fresh = 1;
                if (!cur) {
                    printf("PASS texture %ux%u fmt %u: %s\n", w, h, fmt, why);
                    continue;
                }
            }
            cur->is_rt = 1;
            pitch = (unsigned)strtoul(t[5], NULL, 10);
            awaiting_init = fresh && load == 1;
            struct rwa_texture *const col[1] = {cur->t};
            float c4[1][4] = {{(float)atof(t[7]), (float)atof(t[8]), (float)atof(t[9]), (float)atof(t[10])}};
            if (load == 2 || (fresh && load != 1)) {
                if (load != 2) memset(c4, 0, sizeof c4);
                if (rwa_clear_pass(col, 1, 1, c4, NULL, NULL, NULL, why, sizeof why))
                    printf("PASS clear: %s\n", why);
            }
        } else if (!strcmp(t[0], "RTINIT") && nt >= 2 && cur) {
            size_t n = 0;
            void *p = blob_load(t[1], &n);
            awaiting_init = 0;
            unsigned o3[3] = {0, 0, 0}, s3[3] = {cur->w, cur->h, 1};
            if (!p || !replay_blob_fits(n, cur->w, cur->h, cur->fmt, pitch))
                rp_note("pass load", "missing or short initial render-target blob");
            else if (rwa_texture_write(cur->t, 0, 0, o3, s3, p, pitch, why, sizeof why))
                rp_note("pass load", why);
            free(p);
        } else if (!strcmp(t[0], "DRAW") && nt >= 11) {
            memset(&s, 0, sizeof s);
            snprintf(s.label, sizeof s.label, "%s", t[1]);
            s.prim = (unsigned)atoi(t[2]);
            s.start = (unsigned)atoi(t[3]);
            s.count = (unsigned)atoi(t[4]);
            s.indexed = (unsigned)atoi(t[5]);
            s.itype = (unsigned)atoi(t[6]);
            snprintf(s.ibl, sizeof s.ibl, "%s", t[7]);
            s.inst = (unsigned)atoi(t[8]);
            s.bv = atol(t[9]);
        } else if (!strcmp(t[0], "VP") && nt >= 7) {
            s.have_vp = 1;
            for (int i = 0; i < 6; i++)
                s.vp[i] = (float)atof(t[1 + i]);
        } else if (!strcmp(t[0], "SC") && nt >= 5) {
            s.have_sc = 1;
            for (int i = 0; i < 4; i++)
                s.sc[i] = (unsigned)atoi(t[1 + i]);
        } else if ((!strcmp(t[0], "VB") || !strcmp(t[0], "FB")) && nt >= 3) {
            unsigned i = (unsigned)atoi(t[1]);
            if (i < 16) snprintf(t[0][0] == 'V' ? s.vb[i] : s.fb[i], 96, "%s", t[2]);
        } else if (!strcmp(t[0], "FT") && nt >= 3) {
            unsigned i = (unsigned)atoi(t[1]);
            if (i >= 32) continue;
            if (!strcmp(t[2], "RT") && nt >= 4) {
                s.ft[i].kind = RP_TEXTURE_TARGET;
                s.ft[i].id = strtoull(t[3], NULL, 10);
            } else if (!strcmp(t[2], "NONE"))
                s.ft[i].kind = RP_TEXTURE_UNCAPTURED;
            else if (!strcmp(t[2], "TX") && nt >= 10) {
                s.ft[i].sw = nt >= 11 ? (unsigned)strtoul(t[10], NULL, 10) : 0;
                s.ft[i].kind = RP_TEXTURE_BLOB;
                s.ft[i].id = strtoull(t[3], NULL, 10);
                s.ft[i].w = (unsigned)atoi(t[4]);
                s.ft[i].h = (unsigned)atoi(t[5]);
                s.ft[i].fmt = (unsigned)atoi(t[6]);
                s.ft[i].pitch = (unsigned)atoi(t[7]);
                snprintf(s.ft[i].blob, 96, "%s", t[8]);
                snprintf(s.ft[i].alpha, 96, "%s", t[9]);
            }
        } else if (!strcmp(t[0], "END")) {
            rp_exec(dev, &s, cur);
        }
    }
    if (awaiting_init) rp_note("pass load", "initial render-target contents were not captured");
    fclose(f);
    printf("replay: %u passes, %u draws: %u drawn, %u without a pipeline, %u refused\n", npass, rp_ndraw,
           rp_ok, rp_nopipe, rp_refused);
    for (unsigned i = 0; i < rp_nsent; i++)
        printf("  x%u  %s\n", rp_sentence_n[i], rp_sentences[i]);
    rp_dump(dev);
}
