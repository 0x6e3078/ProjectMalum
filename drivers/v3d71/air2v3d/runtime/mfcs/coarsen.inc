/* Threadgroups of more than 256 threads, run on V3D's 256.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- Barrier-aware workgroup thread coarsening (virtual WG > 256 on V3D) ----
 * V3D 7.1 CSD supports at most 256 invocations per hardware workgroup, while
 * Metal kernels such as QuartzCore's variable_blur_copy_base_mip_compute (20x20
 * = 400) and backdrop/blur tiles (32x32 = 1024) dispatch larger threadgroups
 * with shared memory and workgroup barriers.
 *
 * Each 256-thread hardware workgroup emulates one full logical Metal threadgroup
 * of size L = (Lx, Ly, Lz) (N = Lx*Ly*Lz <= 1024) by splitting the CFG at every
 * workgroup barrier (and barrier-containing uniform `if`) into barrier-free
 * segments, running each segment in a loop k = 0..ceil(N/256)-1 for virtual
 * invocation vidx = k*256 + hw_tid (guarded by vidx < N when N % 256 != 0), and
 * carrying any cross-segment live SSA values in K per-virtual-thread scalar/vec
 * temp variables (lowered back to pure SSA registers by nir_lower_vars_to_ssa). */

#define COARSEN_MAX_K (MFCS_MAX_COARSEN_WG / V3D_MAX_WG)

struct coarsen_demote {
    nir_def *def;
    uint32_t def_seg;
    bool is_uniform;
    bool pack16;
    nir_variable *slots[COARSEN_MAX_K];
};

struct coarsen_phi_var {
    nir_variable *tmp;
    nir_variable *slots[COARSEN_MAX_K];
    unsigned ncomp, bit_size;
};

struct coarsen_ctx {
    nir_shader *s;
    nir_function_impl *impl;
    uint32_t L[3], N, K;
    struct hash_table *instr_seg;  /* nir_instr * -> (void *)(uintptr_t)seg_id */
    struct hash_table *if_seg;     /* nir_if * / nir_loop * -> (void *)(uintptr_t)seg_id (0 = has barrier) */
    struct hash_table *demote_map; /* nir_def *   -> struct coarsen_demote * */
    struct hash_table *phi_map;    /* nir_variable * -> struct coarsen_phi_var * */
    struct coarsen_demote *demotes;
    uint32_t ndemotes, cap_demotes;
    struct coarsen_phi_var *phi_vars;
    uint32_t nphi_vars, cap_phi_vars;
    uint32_t nsegs;
    nir_variable *k_var;
    bool bounded; /* threads past PARAM_GRID do not run */
    bool failed;
};

static const struct glsl_type *coarsen_var_type(unsigned ncomp, unsigned bit_size) {
    enum glsl_base_type bt;
    switch (bit_size) {
    case 1:
        bt = GLSL_TYPE_BOOL;
        break;
    case 8:
        bt = GLSL_TYPE_UINT8;
        break;
    case 16:
        bt = GLSL_TYPE_UINT16;
        break;
    case 64:
        bt = GLSL_TYPE_UINT64;
        break;
    default:
        bt = GLSL_TYPE_UINT;
        break;
    }
    return glsl_vector_type(bt, ncomp);
}

static bool is_coarsen_hoistable(const nir_instr *instr) {
    if (instr->type == nir_instr_type_load_const || instr->type == nir_instr_type_undef) return true;
    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
        return op == nir_intrinsic_load_workgroup_id || op == nir_intrinsic_load_num_workgroups;
    }
    return false;
}

static uint32_t lookup_seg(struct hash_table *ht, const void *key) {
    struct hash_entry *e = _mesa_hash_table_search(ht, key);
    return e ? (uint32_t)(uintptr_t)e->data : 0;
}

static bool is_wg_barrier(const nir_instr *instr) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    return in->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(in) != SCOPE_NONE;
}

static bool is_wg_collective(const nir_instr *instr) {
    return is_wg_barrier(instr) || is_parallel_ib_flush(instr);
}

static bool coarsen_src_seg0_cb(nir_src *src, void *data) {
    struct coarsen_ctx *cc = data;
    if (lookup_seg(cc->instr_seg, nir_def_instr(src->ssa)) != 0) return false;
    return true;
}

static bool is_coarsen_uniform_seg0(struct coarsen_ctx *cc, nir_instr *instr) {
    if (instr->type == nir_instr_type_alu) return nir_foreach_src(instr, coarsen_src_seg0_cb, cc);
    if (instr->type == nir_instr_type_intrinsic) {
        nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
        if (op == nir_intrinsic_load_ubo || op == nir_intrinsic_load_workgroup_size)
            return nir_foreach_src(instr, coarsen_src_seg0_cb, cc);
    }
    return false;
}

/* A `break` / `continue` in the list that belongs to the loop around it (not to one inside). */
static bool coarsen_list_has_jump(struct exec_list *list) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        if (node->type == nir_cf_node_block && nir_block_ends_in_jump(nir_cf_node_as_block(node)))
            return true;
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            if (coarsen_list_has_jump(&nif->then_list) || coarsen_list_has_jump(&nif->else_list)) return true;
        }
    }
    return false;
}

static bool coarsen_list_has_barrier(struct exec_list *list) {
    bool in_loop = false, bad_jump = false;
    return cf_list_has_wg_barrier(list, &in_loop, false, &bad_jump);
}

static void coarsen_tag_subtree(struct coarsen_ctx *cc, struct exec_list *list, uint32_t seg) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) _mesa_hash_table_insert(cc->instr_seg, instr, (void *)(uintptr_t)seg);
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            _mesa_hash_table_insert(cc->if_seg, nif, (void *)(uintptr_t)seg);
            coarsen_tag_subtree(cc, &nif->then_list, seg);
            coarsen_tag_subtree(cc, &nif->else_list, seg);
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            coarsen_tag_subtree(cc, &loop->body, seg);
            break;
        }
        default:
            break;
        }
    }
}

static void coarsen_assign_segs(struct coarsen_ctx *cc, struct exec_list *list, bool in_bar_loop) {
    uint32_t cur = 0;
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) {
                if (is_coarsen_hoistable(instr)) {
                    _mesa_hash_table_insert(cc->instr_seg, instr, (void *)(uintptr_t)0);
                    continue;
                }
                if (is_wg_collective(instr) || instr->type == nir_instr_type_jump) {
                    _mesa_hash_table_insert(cc->instr_seg, instr, (void *)(uintptr_t)0);
                    cur = 0;
                } else if (!cur && is_coarsen_uniform_seg0(cc, instr)) {
                    _mesa_hash_table_insert(cc->instr_seg, instr, (void *)(uintptr_t)0);
                } else {
                    if (!cur) cur = ++cc->nsegs;
                    _mesa_hash_table_insert(cc->instr_seg, instr, (void *)(uintptr_t)cur);
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            /* leaving a loop that holds a barrier: every thread of the group leaves in the same round
          * (else they would wait at different barriers), so thread 0's answer is everyone's */
            bool hb = coarsen_list_has_barrier(&nif->then_list) ||
                      coarsen_list_has_barrier(&nif->else_list) ||
                      (in_bar_loop &&
                       (coarsen_list_has_jump(&nif->then_list) || coarsen_list_has_jump(&nif->else_list)));
            if (hb) {
                cur = 0;
                _mesa_hash_table_insert(cc->if_seg, nif, (void *)(uintptr_t)0);
                coarsen_assign_segs(cc, &nif->then_list, in_bar_loop);
                coarsen_assign_segs(cc, &nif->else_list, in_bar_loop);
            } else {
                if (!cur) cur = ++cc->nsegs;
                _mesa_hash_table_insert(cc->if_seg, nif, (void *)(uintptr_t)cur);
                coarsen_tag_subtree(cc, &nif->then_list, cur);
                coarsen_tag_subtree(cc, &nif->else_list, cur);
            }
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            if (coarsen_list_has_barrier(&loop->body)) {
                cur = 0;
                _mesa_hash_table_insert(cc->if_seg, loop, (void *)(uintptr_t)0);
                coarsen_assign_segs(cc, &loop->body, true);
                break;
            }
            if (!cur) cur = ++cc->nsegs;
            _mesa_hash_table_insert(cc->if_seg, loop, (void *)(uintptr_t)cur);
            coarsen_tag_subtree(cc, &loop->body, cur);
            break;
        }
        default:
            break;
        }
    }
}

static bool is_uniform_ssa(nir_def *d, int depth);

static nir_def *coarsen_pack_val(nir_builder *b, const struct coarsen_demote *d, nir_def *val) {
    if (!d->pack16) return val;
    nir_def *w0 = nir_pack_32_2x16_split(b, nir_channel(b, val, 0), nir_channel(b, val, 1));
    if (val->num_components == 2) return w0;
    nir_def *w1 = nir_pack_32_2x16_split(b, nir_channel(b, val, 2), nir_channel(b, val, 3));
    return nir_vec2(b, w0, w1);
}

static nir_def *coarsen_unpack_val(nir_builder *b, const struct coarsen_demote *d, nir_def *raw) {
    if (!d->pack16) return raw;
    nir_def *w0 = nir_channel(b, raw, 0);
    nir_def *c0 = nir_unpack_32_2x16_split_x(b, w0);
    nir_def *c1 = nir_unpack_32_2x16_split_y(b, w0);
    if (d->def->num_components == 2) return nir_vec2(b, c0, c1);
    nir_def *w1 = nir_channel(b, raw, 1);
    nir_def *c2 = nir_unpack_32_2x16_split_x(b, w1);
    nir_def *c3 = nir_unpack_32_2x16_split_y(b, w1);
    return nir_vec4(b, c0, c1, c2, c3);
}

static struct coarsen_demote *coarsen_add_demote(struct coarsen_ctx *cc, nir_def *def, uint32_t def_seg) {
    struct hash_entry *e = _mesa_hash_table_search(cc->demote_map, def);
    if (e) return e->data;
    if (cc->ndemotes == cc->cap_demotes) {
        uint32_t nc = cc->cap_demotes ? cc->cap_demotes * 2 : 32;
        struct coarsen_demote *nd = realloc(cc->demotes, nc * sizeof(*nd));
        if (!nd) {
            cc->failed = true;
            return NULL;
        }
        cc->demotes = nd;
        cc->cap_demotes = nc;
        /* rebuild pointers in demote_map after realloc */
        _mesa_hash_table_clear(cc->demote_map, NULL);
        for (uint32_t i = 0; i < cc->ndemotes; i++)
            _mesa_hash_table_insert(cc->demote_map, cc->demotes[i].def, &cc->demotes[i]);
    }
    struct coarsen_demote *d = &cc->demotes[cc->ndemotes++];
    memset(d, 0, sizeof(*d));
    d->def = def;
    d->def_seg = def_seg;
    d->is_uniform = is_uniform_ssa(def, 0);
    d->pack16 = (def->bit_size == 16 && (def->num_components == 2 || def->num_components == 4));
    const unsigned s_comp = d->pack16 ? (def->num_components / 2u) : def->num_components;
    const unsigned s_bits = d->pack16 ? 32u : def->bit_size;
    const struct glsl_type *ty = coarsen_var_type(s_comp, s_bits);
    const uint32_t nslots = d->is_uniform ? 1u : cc->K;
    for (uint32_t k = 0; k < nslots; k++)
        d->slots[k] = nir_local_variable_create(cc->impl, ty, "cs_slot");
    _mesa_hash_table_insert(cc->demote_map, def, d);
    return d;
}

static nir_def *coarsen_load_k(nir_builder *b, nir_variable *const slots[], uint32_t K, nir_def *k) {
    nir_def *res = nir_load_var(b, slots[K - 1]);
    for (int i = (int)K - 2; i >= 0; i--)
        res = nir_bcsel(b, nir_ieq_imm(b, k, i), nir_load_var(b, slots[i]), res);
    return res;
}

static void coarsen_store_k(nir_builder *b, nir_variable *const slots[], uint32_t K, nir_def *k,
                            nir_def *val) {
    const unsigned mask = (1u << val->num_components) - 1u;
    for (uint32_t i = 0; i < K; i++) {
        nir_def *old = nir_load_var(b, slots[i]);
        nir_def *sel = nir_bcsel(b, nir_ieq_imm(b, k, (int)i), val, old);
        nir_store_var(b, slots[i], sel, mask);
    }
}

static struct coarsen_phi_var *coarsen_add_phi_var(struct coarsen_ctx *cc, unsigned ncomp,
                                                   unsigned bit_size) {
    if (cc->nphi_vars == cc->cap_phi_vars) {
        uint32_t nc = cc->cap_phi_vars ? cc->cap_phi_vars * 2 : 16;
        struct coarsen_phi_var *np = realloc(cc->phi_vars, nc * sizeof(*np));
        if (!np) {
            cc->failed = true;
            return NULL;
        }
        cc->phi_vars = np;
        cc->cap_phi_vars = nc;
        _mesa_hash_table_clear(cc->phi_map, NULL);
        for (uint32_t i = 0; i < cc->nphi_vars; i++)
            _mesa_hash_table_insert(cc->phi_map, cc->phi_vars[i].tmp, &cc->phi_vars[i]);
    }
    struct coarsen_phi_var *pv = &cc->phi_vars[cc->nphi_vars++];
    memset(pv, 0, sizeof(*pv));
    pv->ncomp = ncomp;
    pv->bit_size = bit_size;
    const struct glsl_type *ty = coarsen_var_type(ncomp, bit_size);
    pv->tmp = nir_local_variable_create(cc->impl, ty, "cs_phi");
    for (uint32_t k = 0; k < cc->K; k++)
        pv->slots[k] = nir_local_variable_create(cc->impl, ty, "cs_phi_slot");
    _mesa_hash_table_insert(cc->phi_map, pv->tmp, pv);
    return pv;
}

/* Turn the block's phis into per-slot variables: stored at the end of each predecessor, loaded at
 * the top of the block (every load comes before any store of the next round, so no lost copies). */
static void coarsen_lower_block_phis(struct coarsen_ctx *cc, nir_block *mb) {
    nir_builder lb = nir_builder_at(nir_after_phis(mb));
    nir_foreach_phi_safe(phi, mb) {
        struct coarsen_phi_var *pv = coarsen_add_phi_var(cc, phi->def.num_components, phi->def.bit_size);
        if (!pv) return;
        nir_variable *tmp = pv->tmp;
        const unsigned mask = (1u << phi->def.num_components) - 1u;
        nir_foreach_phi_src(src, phi) {
            nir_builder sb = nir_builder_at(nir_after_block_before_jump(src->pred));
            nir_store_var(&sb, tmp, src->src.ssa, mask);
        }
        nir_def *ld = nir_load_var(&lb, tmp);
        nir_def_rewrite_uses(&phi->def, ld);
        nir_instr_remove(&phi->instr);
    }
}

/* Lower the phis around everything that holds a barrier - the block after an `if`, a loop's first
 * block and the block after it - so the parts can be coarsened in loops while preserving the
 * per-virtual-thread values. Inside a loop with a barrier, an `if` that leaves the loop counts too. */
static void coarsen_lower_bar_phis(struct coarsen_ctx *cc, struct exec_list *list, bool in_bar_loop) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        if (cc->failed) return;
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            if (!coarsen_list_has_barrier(&nif->then_list) && !coarsen_list_has_barrier(&nif->else_list) &&
                !(in_bar_loop &&
                  (coarsen_list_has_jump(&nif->then_list) || coarsen_list_has_jump(&nif->else_list))))
                continue;
            coarsen_lower_bar_phis(cc, &nif->then_list, in_bar_loop);
            coarsen_lower_bar_phis(cc, &nif->else_list, in_bar_loop);
        } else if (node->type == nir_cf_node_loop) {
            nir_loop *loop = nir_cf_node_as_loop(node);
            if (!coarsen_list_has_barrier(&loop->body)) continue;
            coarsen_lower_bar_phis(cc, &loop->body, true);
            coarsen_lower_block_phis(cc, nir_loop_first_block(loop));
        } else {
            continue;
        }
        nir_cf_node *next = nir_cf_node_next(node);
        if (next && next->type == nir_cf_node_block) coarsen_lower_block_phis(cc, nir_cf_node_as_block(next));
    }
}

static void coarsen_rewrite_sysvals(struct coarsen_ctx *cc, struct exec_list *list, uint32_t seg_id,
                                    nir_def *k, nir_def *vidx, nir_def **vlid_p, nir_def **vgid_p,
                                    nir_builder *top_b) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *blk = nir_cf_node_as_block(node);
            nir_foreach_instr_safe(instr, blk) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                if (lookup_seg(cc->instr_seg, instr) != seg_id) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic == nir_intrinsic_load_deref) {
                    nir_deref_instr *dr = nir_src_as_deref(in->src[0]);
                    if (dr && dr->deref_type == nir_deref_type_var) {
                        struct hash_entry *pe = _mesa_hash_table_search(cc->phi_map, dr->var);
                        if (pe) {
                            struct coarsen_phi_var *pv = pe->data;
                            nir_builder lb = nir_builder_at(nir_before_instr(instr));
                            nir_def *rep = coarsen_load_k(&lb, pv->slots, cc->K, k);
                            struct hash_entry *de = _mesa_hash_table_search(cc->demote_map, &in->def);
                            if (de) {
                                struct coarsen_demote *d = de->data;
                                _mesa_hash_table_remove(cc->demote_map, de);
                                d->def = rep;
                                _mesa_hash_table_insert(cc->demote_map, rep, d);
                            }
                            nir_def_replace(&in->def, rep);
                            continue;
                        }
                    }
                } else if (in->intrinsic == nir_intrinsic_store_deref) {
                    nir_deref_instr *dr = nir_src_as_deref(in->src[0]);
                    if (dr && dr->deref_type == nir_deref_type_var) {
                        struct hash_entry *pe = _mesa_hash_table_search(cc->phi_map, dr->var);
                        if (pe) {
                            struct coarsen_phi_var *pv = pe->data;
                            nir_builder sb = nir_builder_at(nir_before_instr(instr));
                            coarsen_store_k(&sb, pv->slots, cc->K, k, in->src[1].ssa);
                            nir_instr_remove(instr);
                            continue;
                        }
                    }
                }
                nir_def *rep = NULL;
                switch (in->intrinsic) {
                case nir_intrinsic_load_local_invocation_index:
                    rep = nir_mov(top_b, vidx);
                    break;
                case nir_intrinsic_load_subgroup_id:
                    rep = nir_ushr_imm(top_b, vidx, 4);
                    break;
                case nir_intrinsic_load_num_subgroups:
                    rep = nir_imm_int(top_b, (int)((cc->N + 15) / 16));
                    break;
                case nir_intrinsic_load_workgroup_size:
                    rep = nir_imm_ivec3(top_b, (int)cc->L[0], (int)cc->L[1], (int)cc->L[2]);
                    break;
                case nir_intrinsic_load_local_invocation_id:
                case nir_intrinsic_load_global_invocation_id: {
                    if (!*vlid_p) {
                        nir_def *vx = nir_umod_imm(top_b, vidx, cc->L[0]);
                        nir_def *q1 = nir_udiv_imm(top_b, vidx, cc->L[0]);
                        nir_def *vy =
                            cc->L[1] > 1 ? nir_umod_imm(top_b, q1, cc->L[1]) : nir_imm_int(top_b, 0);
                        nir_def *vz =
                            cc->L[2] > 1 ? nir_udiv_imm(top_b, q1, cc->L[1]) : nir_imm_int(top_b, 0);
                        *vlid_p = nir_vec3(top_b, vx, vy, vz);
                    }
                    if (in->intrinsic == nir_intrinsic_load_local_invocation_id) {
                        rep = *vlid_p;
                    } else {
                        if (!*vgid_p) {
                            nir_def *wg = nir_load_workgroup_id(top_b);
                            nir_def *lsz = nir_imm_ivec3(top_b, (int)cc->L[0], (int)cc->L[1], (int)cc->L[2]);
                            *vgid_p = nir_iadd(top_b, nir_imul(top_b, wg, lsz), *vlid_p);
                        }
                        rep = *vgid_p;
                    }
                    break;
                }
                default:
                    break;
                }
                if (rep) {
                    if (rep->bit_size != in->def.bit_size) {
                        nir_builder rb = nir_builder_at(nir_before_instr(instr));
                        rep = nir_u2uN(&rb, rep, in->def.bit_size);
                    }
                    struct hash_entry *de = _mesa_hash_table_search(cc->demote_map, &in->def);
                    if (de) {
                        struct coarsen_demote *d = de->data;
                        _mesa_hash_table_remove(cc->demote_map, de);
                        d->def = rep;
                        _mesa_hash_table_insert(cc->demote_map, rep, d);
                    }
                    nir_def_replace(&in->def, rep);
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            coarsen_rewrite_sysvals(cc, &nif->then_list, seg_id, k, vidx, vlid_p, vgid_p, top_b);
            coarsen_rewrite_sysvals(cc, &nif->else_list, seg_id, k, vidx, vlid_p, vgid_p, top_b);
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            coarsen_rewrite_sysvals(cc, &loop->body, seg_id, k, vidx, vlid_p, vgid_p, top_b);
            break;
        }
        default:
            break;
        }
    }
}

static nir_def *in_grid(nir_builder *b, nir_def *gid) {
    nir_def *lim = param(b, PARAM_GRID, 3);
    return nir_iand(b,
                    nir_iand(b, nir_ult(b, nir_channel(b, gid, 0), nir_channel(b, lim, 0)),
                             nir_ult(b, nir_channel(b, gid, 1), nir_channel(b, lim, 1))),
                    nir_ult(b, nir_channel(b, gid, 2), nir_channel(b, lim, 2)));
}

/* Whether virtual thread vidx exists; NULL: every one does. */
static nir_def *coarsen_thread_runs(const struct coarsen_ctx *cc, nir_builder *b, nir_def *vidx) {
    nir_def *runs = cc->N % V3D_MAX_WG ? nir_ult_imm(b, vidx, cc->N) : NULL;
    if (!cc->bounded) return runs;
    nir_def *row = nir_udiv_imm(b, vidx, cc->L[0]);
    nir_def *id = nir_vec3(b, nir_umod_imm(b, vidx, cc->L[0]), nir_umod_imm(b, row, cc->L[1]),
                           nir_udiv_imm(b, row, cc->L[1]));
    nir_def *size = nir_imm_ivec3(b, (int)cc->L[0], (int)cc->L[1], (int)cc->L[2]);
    nir_def *in = in_grid(b, nir_iadd(b, nir_imul(b, nir_load_workgroup_id(b), size), id));
    return runs ? nir_iand(b, runs, in) : in;
}

/* A hardware thread takes the branch around a barrier, and flushes an imageblock, with the values of its
 * first virtual thread: that one has to run even when it is past the grid. */
static bool coarsen_needs_first_thread(struct exec_list *list) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            if (cf_list_has_wg_barrier(&nif->then_list, NULL, false, NULL) ||
                cf_list_has_wg_barrier(&nif->else_list, NULL, false, NULL))
                return true;
        } else if (node->type == nir_cf_node_loop) {
            if (cf_list_has_wg_barrier(&nir_cf_node_as_loop(node)->body, NULL, true, NULL)) return true;
        } else {
            nir_foreach_instr(instr, nir_cf_node_as_block(node)) if (is_parallel_ib_flush(instr)) return true;
        }
    }
    return false;
}

struct cf_piece {
    bool is_if;
    bool is_collective;
    uint32_t seg_id;
    nir_if *nif;
    nir_loop *loop; /* a loop that holds a barrier */
    bool first_is_node, last_is_node;
    nir_instr *first_instr, *last_instr;
    nir_cf_node *first_node, *last_node;
};

static void coarsen_wrap_list(struct coarsen_ctx *cc, struct exec_list *list) {
    struct cf_piece *pieces = NULL;
    uint32_t np = 0, cap = 0;
    struct cf_piece cur;
    memset(&cur, 0, sizeof(cur));
    bool have_cur = false;

#define PUSH_PIECE(p_)                                                                                       \
    do {                                                                                                     \
        if (np == cap) {                                                                                     \
            cap = cap ? cap * 2 : 16;                                                                        \
            pieces = realloc(pieces, cap * sizeof(*pieces));                                                 \
        }                                                                                                    \
        pieces[np++] = (p_);                                                                                 \
    } while (0)

    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) {
                if (is_coarsen_hoistable(instr)) continue;
                if (is_wg_collective(instr)) {
                    if (have_cur) {
                        PUSH_PIECE(cur);
                        have_cur = false;
                    }
                    if (is_parallel_ib_flush(instr)) {
                        struct cf_piece fp;
                        memset(&fp, 0, sizeof(fp));
                        fp.is_collective = true;
                        fp.first_instr = instr;
                        PUSH_PIECE(fp);
                    }
                } else if (lookup_seg(cc->instr_seg, instr) == 0) {
                    if (have_cur) {
                        PUSH_PIECE(cur);
                        have_cur = false;
                    }
                } else {
                    uint32_t sid = lookup_seg(cc->instr_seg, instr);
                    if (!have_cur) {
                        memset(&cur, 0, sizeof(cur));
                        cur.seg_id = sid;
                        cur.first_is_node = false;
                        cur.first_instr = instr;
                        have_cur = true;
                    }
                    cur.last_is_node = false;
                    cur.last_instr = instr;
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            uint32_t sid = lookup_seg(cc->if_seg, nif);
            if (sid == 0) {
                if (have_cur) {
                    PUSH_PIECE(cur);
                    have_cur = false;
                }
                struct cf_piece ip;
                memset(&ip, 0, sizeof(ip));
                ip.is_if = true;
                ip.nif = nif;
                PUSH_PIECE(ip);
            } else {
                if (!have_cur) {
                    memset(&cur, 0, sizeof(cur));
                    cur.seg_id = sid;
                    cur.first_is_node = true;
                    cur.first_node = node;
                    have_cur = true;
                }
                cur.last_is_node = true;
                cur.last_node = node;
            }
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            uint32_t sid = lookup_seg(cc->if_seg, loop);
            if (sid == 0) {
                if (have_cur) {
                    PUSH_PIECE(cur);
                    have_cur = false;
                }
                struct cf_piece lp;
                memset(&lp, 0, sizeof(lp));
                lp.loop = loop;
                PUSH_PIECE(lp);
                break;
            }
            if (!have_cur) {
                memset(&cur, 0, sizeof(cur));
                cur.seg_id = sid;
                cur.first_is_node = true;
                cur.first_node = node;
                have_cur = true;
            }
            cur.last_is_node = true;
            cur.last_node = node;
            break;
        }
        default:
            break;
        }
    }
    if (have_cur) PUSH_PIECE(cur);
#undef PUSH_PIECE

    for (uint32_t pi = 0; pi < np; pi++) {
        struct cf_piece *pc = &pieces[pi];
        if (pc->is_collective) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(pc->first_instr);
            const unsigned nsrc = nir_intrinsic_infos[in->intrinsic].num_srcs;
            for (unsigned si = 0; si < nsrc; si++) {
                struct hash_entry *e = _mesa_hash_table_search(cc->demote_map, in->src[si].ssa);
                if (e) {
                    struct coarsen_demote *d = e->data;
                    nir_builder cb = nir_builder_at(nir_before_instr(&in->instr));
                    nir_def *v0 = coarsen_unpack_val(&cb, d, nir_load_var(&cb, d->slots[0]));
                    nir_src_rewrite(&in->src[si], v0);
                }
            }
            continue;
        }
        if (pc->loop) {
            coarsen_wrap_list(cc, &pc->loop->body);
            continue;
        }
        if (pc->is_if) {
            nir_if *nif = pc->nif;
            struct hash_entry *e = _mesa_hash_table_search(cc->demote_map, nif->condition.ssa);
            if (e) {
                struct coarsen_demote *d = e->data;
                nir_builder cb = nir_builder_at(nir_before_cf_node(&nif->cf_node));
                nir_def *c0 = coarsen_unpack_val(&cb, d, nir_load_var(&cb, d->slots[0]));
                nir_src_rewrite(&nif->condition, c0);
            }
            coarsen_wrap_list(cc, &nif->then_list);
            coarsen_wrap_list(cc, &nif->else_list);
            continue;
        }
        const uint32_t sid = pc->seg_id;
        nir_cursor begin =
            pc->first_is_node ? nir_before_cf_node(pc->first_node) : nir_before_instr(pc->first_instr);
        nir_cursor end =
            pc->last_is_node ? nir_after_cf_node(pc->last_node) : nir_after_instr(pc->last_instr);
        nir_cf_list seg_cf;
        nir_cursor pos = nir_cf_extract(&seg_cf, begin, end);

        nir_builder b = nir_builder_at(pos);
        /* Initialize per-segment demoted slots immediately before their defining
       * segment loop so their live ranges do not span earlier barriers. */
        for (uint32_t di = 0; di < cc->ndemotes; di++) {
            struct coarsen_demote *d = &cc->demotes[di];
            if (d->def_seg != sid) continue;
            const unsigned s_comp = d->pack16 ? (d->def->num_components / 2u) : d->def->num_components;
            const unsigned s_bits = d->pack16 ? 32u : d->def->bit_size;
            nir_def *u = nir_undef(&b, s_comp, s_bits);
            unsigned mask = (1u << s_comp) - 1u;
            const uint32_t nslots = d->is_uniform ? 1u : cc->K;
            for (uint32_t si = 0; si < nslots; si++)
                nir_store_var(&b, d->slots[si], u, mask);
        }
        nir_store_var(&b, cc->k_var, nir_imm_int(&b, 0), 1);
        nir_loop *lp = nir_push_loop(&b);
        nir_def *k = nir_load_var(&b, cc->k_var);
        nir_push_if(&b, nir_uge_imm(&b, k, cc->K));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, NULL);

        nir_def *hw_tid = nir_load_local_invocation_index(&b);
        nir_def *vidx = nir_iadd(&b, nir_imul_imm(&b, k, V3D_MAX_WG), hw_tid);
        nir_def *guard = coarsen_thread_runs(cc, &b, vidx);
        nir_if *guard_if = guard ? nir_push_if(&b, guard) : NULL;

        /* Load any cross-segment inputs needed by instructions or barrier-free ifs in this segment. */
        for (uint32_t di = 0; di < cc->ndemotes; di++) {
            struct coarsen_demote *d = &cc->demotes[di];
            if (d->def_seg == sid) continue;
            bool used_here = false;
            nir_foreach_use_including_if(src, d->def) {
                uint32_t useg = nir_src_is_if(src) ? lookup_seg(cc->if_seg, nir_src_use_if(src))
                                                   : lookup_seg(cc->instr_seg, nir_src_use_instr(src));
                if (useg == sid) {
                    used_here = true;
                    break;
                }
            }
            if (!used_here) continue;
            nir_def *raw =
                d->is_uniform ? nir_load_var(&b, d->slots[0]) : coarsen_load_k(&b, d->slots, cc->K, k);
            nir_def *loaded = coarsen_unpack_val(&b, d, raw);
            nir_foreach_use_including_if_safe(src, d->def) {
                uint32_t useg = nir_src_is_if(src) ? lookup_seg(cc->if_seg, nir_src_use_if(src))
                                                   : lookup_seg(cc->instr_seg, nir_src_use_instr(src));
                if (useg == sid) nir_src_rewrite(src, loaded);
            }
        }

        /* Reinsert segment CF and rewrite compute sysvals inside it. */
        nir_def *vlid = NULL, *vgid = NULL;
        nir_cf_reinsert(&seg_cf, b.cursor);
        struct exec_list *seg_parent = guard ? &guard_if->then_list : &lp->body;
        nir_builder top_b = nir_builder_at(guard ? nir_before_cf_list(&guard_if->then_list)
                                                 : nir_after_instr(nir_def_instr(vidx)));
        coarsen_rewrite_sysvals(cc, seg_parent, sid, k, vidx, &vlid, &vgid, &top_b);

        /* Store any cross-segment outputs defined inside this segment into slots[k]. */
        for (uint32_t di = 0; di < cc->ndemotes; di++) {
            struct coarsen_demote *d = &cc->demotes[di];
            if (d->def_seg != sid) continue;
            nir_instr *pi_def = nir_def_instr(d->def);
            nir_builder sb = nir_builder_at(pi_def->type == nir_instr_type_phi ? nir_after_phis(pi_def->block)
                                                                               : nir_after_instr(pi_def));
            nir_def *pv = coarsen_pack_val(&sb, d, d->def);
            if (d->is_uniform)
                nir_store_var(&sb, d->slots[0], pv, (1u << pv->num_components) - 1u);
            else
                coarsen_store_k(&sb, d->slots, cc->K, k, pv);
        }

        if (guard) nir_pop_if(&b, guard_if);
        nir_store_var(&b, cc->k_var, nir_iadd_imm(&b, k, 1), 1);
        nir_pop_loop(&b, lp);
    }
    free(pieces);
}

static bool coarsen_cf_node_has_jump(nir_cf_node *node) {
    switch (node->type) {
    case nir_cf_node_block:
        return nir_block_ends_in_jump(nir_cf_node_as_block(node));
    case nir_cf_node_if: {
        nir_if *nif = nir_cf_node_as_if(node);
        foreach_list_typed(nir_cf_node, c, node,
                           &nif->then_list) if (coarsen_cf_node_has_jump(c)) return true;
        foreach_list_typed(nir_cf_node, c, node,
                           &nif->else_list) if (coarsen_cf_node_has_jump(c)) return true;
        return false;
    }
    case nir_cf_node_loop:
        return false; /* break/continue inside loop stays inside loop */
    default:
        return true;
    }
}

static bool cf_list_is_empty_blocks(struct exec_list *list);

static void coarsen_collect_prefix(struct hash_table *instrs, struct hash_table *ifs, nir_cf_node *node) {
    switch (node->type) {
    case nir_cf_node_block: {
        nir_block *b = nir_cf_node_as_block(node);
        nir_foreach_instr(instr, b) _mesa_hash_table_insert(instrs, instr, instr);
        break;
    }
    case nir_cf_node_if: {
        nir_if *nif = nir_cf_node_as_if(node);
        _mesa_hash_table_insert(ifs, nif, nif);
        foreach_list_typed(nir_cf_node, c, node, &nif->then_list) coarsen_collect_prefix(instrs, ifs, c);
        foreach_list_typed(nir_cf_node, c, node, &nif->else_list) coarsen_collect_prefix(instrs, ifs, c);
        break;
    }
    case nir_cf_node_loop: {
        nir_loop *lp = nir_cf_node_as_loop(node);
        foreach_list_typed(nir_cf_node, c, node, &lp->body) coarsen_collect_prefix(instrs, ifs, c);
        break;
    }
    default:
        break;
    }
}

/* Split any barrier-free prefix out of a one-sided barrier-containing `if`:
 *   if (C) { A_no_bar; barrier; B; }  ==>  if (C) { A_no_bar; } if (C) { barrier; B; }
 * so `A_no_bar` merges into the preceding coarsening segment instead of
 * demoting all SSA values produced before `if (C)` and consumed by `A_no_bar`
 * (e.g. variable_blur_copy_base_mip_compute's 4 half4 pixels -> 32 regs saved!). */
static void coarsen_split_leading_bar_free_ifs(struct exec_list *list) {
    foreach_list_typed_safe(nir_cf_node, node, node, list) {
        if (node->type != nir_cf_node_if) continue;
        nir_if *nif = nir_cf_node_as_if(node);
        coarsen_split_leading_bar_free_ifs(&nif->then_list);
        coarsen_split_leading_bar_free_ifs(&nif->else_list);
        if (!cf_list_is_empty_blocks(&nif->else_list)) continue;
        bool in_loop = false, bad_jump = false;
        if (!cf_list_has_wg_barrier(&nif->then_list, &in_loop, false, &bad_jump)) continue;

        /* Find the maximal prefix in nif->then_list strictly before the first collective. */
        nir_cf_node *stop_node = NULL;
        nir_instr *stop_instr = NULL;
        bool has_work = false;
        bool unsafe = false;
        foreach_list_typed(nir_cf_node, cn, node, &nif->then_list) {
            if (cn->type == nir_cf_node_block) {
                nir_block *b = nir_cf_node_as_block(cn);
                nir_foreach_instr(instr, b) {
                    if (is_wg_collective(instr)) {
                        stop_instr = instr;
                        break;
                    }
                    if (instr->type == nir_instr_type_jump || instr->type == nir_instr_type_phi) {
                        unsafe = true;
                        break;
                    }
                    has_work = true;
                }
                if (stop_instr || unsafe) break;
            } else if (cn->type == nir_cf_node_if) {
                nir_if *sub = nir_cf_node_as_if(cn);
                bool il = false, bj = false;
                if (cf_list_has_wg_barrier(&sub->then_list, &il, false, &bj) ||
                    cf_list_has_wg_barrier(&sub->else_list, &il, false, &bj)) {
                    stop_node = cn;
                    break;
                }
                if (coarsen_cf_node_has_jump(cn)) {
                    unsafe = true;
                    break;
                }
                has_work = true;
            } else if (cn->type == nir_cf_node_loop) {
                nir_loop *lp = nir_cf_node_as_loop(cn);
                bool il = false, bj = false;
                if (cf_list_has_wg_barrier(&lp->body, &il, true, &bj)) {
                    stop_node = cn;
                    break;
                }
                has_work = true;
            }
        }
        if (!has_work || unsafe || (!stop_instr && !stop_node)) continue;

        /* Verify no SSA def inside the prefix escapes into the remainder of the shader. */
        struct hash_table *pfx_instrs = _mesa_pointer_hash_table_create(NULL);
        struct hash_table *pfx_ifs = _mesa_pointer_hash_table_create(NULL);
        foreach_list_typed(nir_cf_node, cn, node, &nif->then_list) {
            if (cn == stop_node) break;
            if (stop_instr && cn->type == nir_cf_node_block &&
                nir_cf_node_as_block(cn) == stop_instr->block) {
                nir_foreach_instr(instr, stop_instr->block) {
                    if (instr == stop_instr) break;
                    _mesa_hash_table_insert(pfx_instrs, instr, instr);
                }
                break;
            }
            coarsen_collect_prefix(pfx_instrs, pfx_ifs, cn);
        }
        bool escapes = false;
        hash_table_foreach(pfx_instrs, he) {
            nir_instr *pi = he->data;
            nir_def *def = nir_instr_def(pi);
            if (!def) continue;
            nir_foreach_use_including_if(src, def) {
                bool inside = nir_src_is_if(src)
                                  ? (_mesa_hash_table_search(pfx_ifs, nir_src_use_if(src)) != NULL)
                                  : (_mesa_hash_table_search(pfx_instrs, nir_src_use_instr(src)) != NULL);
                if (!inside) {
                    escapes = true;
                    break;
                }
            }
            if (escapes) break;
        }
        _mesa_hash_table_destroy(pfx_instrs, NULL);
        _mesa_hash_table_destroy(pfx_ifs, NULL);
        if (escapes) continue;

        nir_cf_list pfx_cf;
        nir_cursor end_c = stop_instr ? nir_before_instr(stop_instr) : nir_before_cf_node(stop_node);
        nir_cf_extract(&pfx_cf, nir_before_cf_list(&nif->then_list), end_c);
        nir_builder b = nir_builder_at(nir_before_cf_node(&nif->cf_node));
        nir_push_if(&b, nif->condition.ssa);
        nir_cf_reinsert(&pfx_cf, b.cursor);
        nir_pop_if(&b, NULL);
    }
}

static bool coarsen_workgroup(nir_shader *s, const uint32_t logical[3], bool bounded) {
    const uint32_t N = logical[0] * logical[1] * logical[2];
    if (N <= V3D_MAX_WG || N > MFCS_MAX_COARSEN_WG) return false;
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    if (!exec_list_is_empty(&impl->locals)) return false;

    struct coarsen_ctx cc;
    memset(&cc, 0, sizeof(cc));
    cc.s = s;
    cc.impl = impl;
    cc.L[0] = logical[0];
    cc.L[1] = logical[1];
    cc.L[2] = logical[2];
    cc.N = N;
    cc.K = (N + V3D_MAX_WG - 1u) / V3D_MAX_WG;
    cc.instr_seg = _mesa_pointer_hash_table_create(NULL);
    cc.if_seg = _mesa_pointer_hash_table_create(NULL);
    cc.demote_map = _mesa_pointer_hash_table_create(NULL);
    cc.phi_map = _mesa_pointer_hash_table_create(NULL);
    cc.k_var = nir_local_variable_create(impl, glsl_uint_type(), "coarsen_k");

    /* Lower any phis around barrier-containing ifs and loops into per-slot temps. */
    coarsen_lower_bar_phis(&cc, &impl->body, false);
    if (!cc.failed) coarsen_split_leading_bar_free_ifs(&impl->body);
    cc.bounded = bounded && !coarsen_needs_first_thread(&impl->body);
    if (bounded && !cc.bounded) logf_("mfcs: %s: threads past the grid run too", s->info.name);

    /* Hoist constants, undefs, and uniform workgroup-id/num-workgroups loads to
    * the entry block so they dominate every coarsened segment with zero spilling. */
    if (!cc.failed) {
        nir_block *entry = nir_start_block(impl);
        nir_foreach_block(blk, impl) {
            nir_foreach_instr_safe(instr, blk) {
                if (is_coarsen_hoistable(instr)) nir_instr_move(nir_before_block(entry), instr);
            }
        }
        coarsen_assign_segs(&cc, &impl->body, false);
    }

    /* Find all SSA defs used in a different segment or in a barrier-containing if's condition. */
    if (!cc.failed) {
        nir_foreach_block(blk, impl) {
            nir_foreach_instr(instr, blk) {
                nir_def *def = nir_instr_def(instr);
                if (!def) continue;
                uint32_t dseg = lookup_seg(cc.instr_seg, instr);
                if (!dseg) continue;
                bool cross = false;
                nir_foreach_use_including_if(src, def) {
                    uint32_t useg = nir_src_is_if(src) ? lookup_seg(cc.if_seg, nir_src_use_if(src))
                                                       : lookup_seg(cc.instr_seg, nir_src_use_instr(src));
                    if (useg != dseg) {
                        cross = true;
                        break;
                    }
                }
                if (cross) coarsen_add_demote(&cc, def, dseg);
            }
        }
    }

    if (!cc.failed) {
        coarsen_wrap_list(&cc, &impl->body);
        /* Initialise phi slot variables to undef at shader entry; per-segment demote
       * slots are initialized right before their defining segment loop above. */
        nir_builder eb = nir_builder_at(nir_before_impl(impl));
        for (uint32_t pi = 0; pi < cc.nphi_vars; pi++) {
            struct coarsen_phi_var *pv = &cc.phi_vars[pi];
            nir_def *u = nir_undef(&eb, pv->ncomp, pv->bit_size);
            unsigned mask = (1u << pv->ncomp) - 1u;
            for (uint32_t k = 0; k < cc.K; k++)
                nir_store_var(&eb, pv->slots[k], u, mask);
        }
        nir_progress(true, impl, nir_metadata_none);
        NIR_PASS(_, s, nir_opt_dce);
        NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
        NIR_PASS(_, s, nir_lower_vars_to_ssa);
        NIR_PASS(_, s, nir_opt_dce);
        NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
    }

    _mesa_hash_table_destroy(cc.instr_seg, NULL);
    _mesa_hash_table_destroy(cc.if_seg, NULL);
    _mesa_hash_table_destroy(cc.demote_map, NULL);
    _mesa_hash_table_destroy(cc.phi_map, NULL);
    free(cc.demotes);
    free(cc.phi_vars);
    return !cc.failed;
}

/* The threadgroup's size and the thread's index in it. Threads past an uneven grid do not run, so the
 * last group of a row is smaller, and Apple's GPUs number its threads by that size (tests/pi/grid_size.m). */
static bool lower_group_shape(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    const struct variant_key *key = data;
    const bool index = in->intrinsic == nir_intrinsic_load_local_invocation_index;
    if (index ? !key->bounded || (key->local[1] == 1 && key->local[2] == 1) : !is_group_size_load(in))
        return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *size = nir_imm_ivec3(b, (int)key->local[0], (int)key->local[1], (int)key->local[2]);
    if (key->bounded) {
        nir_def *first = nir_imul(b, nir_load_workgroup_id(b), size);
        size = nir_umin(b, nir_isub(b, param(b, PARAM_GRID, 3), first), size);
    }
    if (index) {
        nir_def *id = nir_load_local_invocation_id(b);
        nir_def *row =
            nir_iadd(b, nir_imul(b, nir_channel(b, id, 2), nir_channel(b, size, 1)), nir_channel(b, id, 1));
        size = nir_iadd(b, nir_imul(b, row, nir_channel(b, size, 0)), nir_channel(b, id, 0));
    }
    nir_def_replace(&in->def, size);
    return true;
}

/* dispatchThreads: threads past the requested count must not run. */
static void guard_grid(nir_shader *s) {
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    nir_cf_list body;
    nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));
    nir_builder b = nir_builder_at(nir_before_impl(impl));
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_push_if(&b, in_grid(&b, gid));
    nir_cf_reinsert(&body, b.cursor);
    nir_pop_if(&b, NULL);
    nir_progress(true, impl, nir_metadata_none);
}
