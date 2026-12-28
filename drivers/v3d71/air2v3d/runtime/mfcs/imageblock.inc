/* Imageblock writes of QuartzCore's kernels, spread over all threads.
 * Part of mfcs.c, which is compiled as a whole. */
/* ---- Parallel workgroup imageblock slice flush ----------------------------
 * Apple QuartzCore AIR calls air.write_imageblock_slice_to_texture_2d inside a
 * single-thread `if (tid == 0)` guard (on Apple silicon that is a 1-instruction
 * tile DMA). Lowering it serially on thread 0 leaves 255/256 V3D threads idle
 * while 1 thread issues 1,024+ sequential shared-memory reads and DRAM writes.
 *
 * Instead:
 *   1. hoist_imageblock_flushes() runs BEFORE coarsen_workgroup (when !bounded)
 *      to lift each deferred flush (image_store with GLSL_SAMPLER_DIM_SUBPASS)
 *      out of its workgroup-uniform `if (tid == 0)` guard (directly unwrapping
 *      pure thread-0 guards with zero shared-memory overhead, or falling back
 *      to a 48-byte shared mailbox for general guarded flushes) and brackets it
 *      with workgroup barriers whenever not already present.
 *   2. coarsen_workgroup() treats marked flushes (ACCESS_COHERENT) as workgroup-
 *      collective operations outside any virtual-thread `k` loop.
 *   3. lower_imageblock_flushes() runs AFTER coarsen_workgroup with the exact
 *      physical hardware workgroup size (e.g. 256), emitting a flat parallel
 *      loop over `hw_tid = 0..phys_wg_size-1` (or zero-loop 1-pixel-per-thread
 *      when sx*sy <= phys_wg_size), hoisting mip_param once, using zero-division
 *      bitops for power-of-2 widths, and raw 64/128-bit shared->SSBO copies when
 *      imageblock and texture formats match bit-for-bit. */

static bool extract_const_u32(nir_def *d, unsigned comp, uint32_t *out, int depth) {
    if (!d || depth > 12 || comp >= d->num_components) return false;
    nir_instr *in = nir_def_instr(d);
    if (in->type == nir_instr_type_load_const) {
        nir_load_const_instr *lc = nir_instr_as_load_const(in);
        switch (lc->def.bit_size) {
        case 1:
            *out = lc->value[comp].b ? 1u : 0u;
            return true;
        case 8:
            *out = lc->value[comp].u8;
            return true;
        case 16:
            *out = lc->value[comp].u16;
            return true;
        case 32:
            *out = lc->value[comp].u32;
            return true;
        default:
            return false;
        }
    }
    if (in->type != nir_instr_type_alu) return false;
    nir_alu_instr *alu = nir_instr_as_alu(in);
    switch (alu->op) {
    case nir_op_mov:
    case nir_op_u2u8:
    case nir_op_u2u16:
    case nir_op_u2u32:
    case nir_op_i2i8:
    case nir_op_i2i16:
    case nir_op_i2i32:
        return extract_const_u32(alu->src[0].src.ssa, alu->src[0].swizzle[comp], out, depth + 1);
    case nir_op_vec2:
    case nir_op_vec3:
    case nir_op_vec4:
        return extract_const_u32(alu->src[comp].src.ssa, alu->src[comp].swizzle[0], out, depth + 1);
    default:
        return false;
    }
}

static bool is_pure_nonshared_instr(const nir_instr *instr) {
    switch (instr->type) {
    case nir_instr_type_load_const:
    case nir_instr_type_undef:
    case nir_instr_type_alu:
        return true;
    case nir_instr_type_intrinsic: {
        nir_intrinsic_op op = nir_instr_as_intrinsic(instr)->intrinsic;
        return op == nir_intrinsic_load_ubo || op == nir_intrinsic_load_workgroup_id ||
               op == nir_intrinsic_load_num_workgroups || op == nir_intrinsic_load_workgroup_size ||
               op == nir_intrinsic_nop;
    }
    default:
        return false;
    }
}

static bool is_uniform_ssa(nir_def *d, int depth) {
    if (!d || depth > 16) return false;
    nir_instr *in = nir_def_instr(d);
    if (in->type == nir_instr_type_load_const || in->type == nir_instr_type_undef) return true;
    if (in->type == nir_instr_type_intrinsic) {
        nir_intrinsic_instr *intr = nir_instr_as_intrinsic(in);
        switch (intr->intrinsic) {
        case nir_intrinsic_load_workgroup_id:
        case nir_intrinsic_load_num_workgroups:
        case nir_intrinsic_load_workgroup_size:
            return true;
        case nir_intrinsic_load_ubo:
            return is_uniform_ssa(intr->src[0].ssa, depth + 1) && is_uniform_ssa(intr->src[1].ssa, depth + 1);
        default:
            return false;
        }
    }
    if (in->type == nir_instr_type_alu) {
        nir_alu_instr *alu = nir_instr_as_alu(in);
        const unsigned nsrc = nir_op_infos[alu->op].num_inputs;
        for (unsigned i = 0; i < nsrc; i++)
            if (!is_uniform_ssa(alu->src[i].src.ssa, depth + 1)) return false;
        return true;
    }
    return false;
}

/* Match scalar component of local_invocation_id (returns 0..2) or
 * local_invocation_index (returns 3), or -1 if not a local-id leaf. */
static int match_lid_leaf(nir_def *d, unsigned swiz, int depth) {
    if (!d || depth > 12 || swiz >= d->num_components) return -1;
    nir_instr *in = nir_def_instr(d);
    if (in->type == nir_instr_type_intrinsic) {
        nir_intrinsic_op op = nir_instr_as_intrinsic(in)->intrinsic;
        if (op == nir_intrinsic_load_local_invocation_id) return (int)swiz;
        if (op == nir_intrinsic_load_local_invocation_index) return 3;
        return -1;
    }
    if (in->type != nir_instr_type_alu) return -1;
    nir_alu_instr *alu = nir_instr_as_alu(in);
    switch (alu->op) {
    case nir_op_mov:
    case nir_op_u2u8:
    case nir_op_u2u16:
    case nir_op_u2u32:
    case nir_op_i2i8:
    case nir_op_i2i16:
    case nir_op_i2i32:
        return match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1);
    case nir_op_vec2:
    case nir_op_vec3:
    case nir_op_vec4:
        return match_lid_leaf(alu->src[swiz].src.ssa, alu->src[swiz].swizzle[0], depth + 1);
    default:
        return -1;
    }
}

/* Match a scaled lid.y term: (lid.y * C) with 1 <= C <= 64, or (lid.y << S) with 0 <= S <= 6. */
static bool match_scaled_lid_y(nir_def *d, unsigned swiz, int depth) {
    if (!d || depth > 12 || swiz >= d->num_components) return false;
    nir_instr *in = nir_def_instr(d);
    if (in->type != nir_instr_type_alu) return false;
    nir_alu_instr *alu = nir_instr_as_alu(in);
    switch (alu->op) {
    case nir_op_mov:
    case nir_op_u2u16:
    case nir_op_u2u32:
    case nir_op_i2i16:
    case nir_op_i2i32:
        return match_scaled_lid_y(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1);
    case nir_op_imul: {
        uint32_t c = 0;
        if (match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1) == 1 &&
            extract_const_u32(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], &c, depth + 1) && c >= 1 &&
            c <= 64)
            return true;
        if (match_lid_leaf(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], depth + 1) == 1 &&
            extract_const_u32(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], &c, depth + 1) && c >= 1 &&
            c <= 64)
            return true;
        return false;
    }
    case nir_op_ishl: {
        uint32_t s = 0;
        return match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1) == 1 &&
               extract_const_u32(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], &s, depth + 1) && s <= 6;
    }
    default:
        return false;
    }
}

/* Match an expression that equals 0 iff local_id == (0, 0) (for 2D/1D workgroups, local[2] == 1). */
static bool match_tid_zero_expr(nir_def *d, unsigned swiz, const uint32_t local[3], int depth) {
    if (!d || depth > 12 || swiz >= d->num_components) return false;
    int leaf = match_lid_leaf(d, swiz, depth);
    if (leaf == 3) return true;
    if (leaf == 0 && local[1] == 1 && local[2] == 1) return true;
    if (nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(d));
    switch (alu->op) {
    case nir_op_mov:
    case nir_op_u2u16:
    case nir_op_u2u32:
    case nir_op_i2i16:
    case nir_op_i2i32:
        return match_tid_zero_expr(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], local, depth + 1);
    case nir_op_ior: {
        int a = match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1);
        int b = match_lid_leaf(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], depth + 1);
        if (local[2] == 1 && ((a == 0 && b == 1) || (a == 1 && b == 0))) return true;
        /* 3D: or(or(x, y), z) */
        if (b == 2 && match_tid_zero_expr(alu->src[0].src.ssa, alu->src[0].swizzle[swiz],
                                          (const uint32_t[3]){local[0], local[1], 1}, depth + 1))
            return true;
        if (a == 2 && match_tid_zero_expr(alu->src[1].src.ssa, alu->src[1].swizzle[swiz],
                                          (const uint32_t[3]){local[0], local[1], 1}, depth + 1))
            return true;
        return false;
    }
    case nir_op_iadd: {
        if (local[2] != 1) return false;
        int a = match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1);
        int b = match_lid_leaf(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], depth + 1);
        if (a == 0 && match_scaled_lid_y(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], depth + 1))
            return true;
        if (b == 0 && match_scaled_lid_y(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1))
            return true;
        return false;
    }
    default:
        return false;
    }
}

static bool match_lid_comp_cmp_zero(nir_def *d, unsigned swiz, bool eq, int *comp_out, int depth) {
    if (!d || depth > 12 || nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(d));
    if (alu->op == nir_op_mov)
        return match_lid_comp_cmp_zero(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], eq, comp_out,
                                       depth + 1);
    if (alu->op == nir_op_inot)
        return match_lid_comp_cmp_zero(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], !eq, comp_out,
                                       depth + 1);
    if (alu->op != (eq ? nir_op_ieq : nir_op_ine)) return false;
    uint32_t c = 1;
    if (extract_const_u32(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], &c, depth + 1) && c == 0) {
        int l = match_lid_leaf(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], depth + 1);
        if (l >= 0 && l <= 2) {
            *comp_out = l;
            return true;
        }
    }
    if (extract_const_u32(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], &c, depth + 1) && c == 0) {
        int l = match_lid_leaf(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], depth + 1);
        if (l >= 0 && l <= 2) {
            *comp_out = l;
            return true;
        }
    }
    return false;
}

static bool is_tid_zero_cond(nir_def *d, unsigned swiz, bool want_true, const uint32_t local[3], int depth) {
    if (!d || depth > 12 || nir_def_instr(d)->type != nir_instr_type_alu) return false;
    nir_alu_instr *alu = nir_instr_as_alu(nir_def_instr(d));
    if (alu->op == nir_op_mov)
        return is_tid_zero_cond(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], want_true, local, depth + 1);
    if (alu->op == nir_op_inot)
        return is_tid_zero_cond(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], !want_true, local, depth + 1);
    if (alu->op == (want_true ? nir_op_ieq : nir_op_ine)) {
        uint32_t c = 1;
        if (extract_const_u32(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], &c, depth + 1) && c == 0 &&
            match_tid_zero_expr(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], local, depth + 1))
            return true;
        if (extract_const_u32(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], &c, depth + 1) && c == 0 &&
            match_tid_zero_expr(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], local, depth + 1))
            return true;
    }
    if (local[2] == 1 && ((want_true && alu->op == nir_op_iand) || (!want_true && alu->op == nir_op_ior))) {
        int c0 = -1, c1 = -1;
        if (match_lid_comp_cmp_zero(alu->src[0].src.ssa, alu->src[0].swizzle[swiz], want_true, &c0,
                                    depth + 1) &&
            match_lid_comp_cmp_zero(alu->src[1].src.ssa, alu->src[1].swizzle[swiz], want_true, &c1,
                                    depth + 1) &&
            ((c0 == 0 && c1 == 1) || (c0 == 1 && c1 == 0)))
            return true;
    }
    return false;
}

static void emit_wg_shared_barrier(nir_builder *b) {
    nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
}

static bool has_preceding_wg_barrier(nir_instr *instr) {
    for (nir_instr *p = nir_instr_prev(instr); p; p = nir_instr_prev(p)) {
        if (is_wg_barrier(p)) return true;
        if (!is_pure_nonshared_instr(p)) return false;
    }
    return false;
}

/* Check if any non-trivial instruction executes after `instr` before either a
 * workgroup barrier or the end of the shader. Returns false when safe to omit
 * a trailing post-flush barrier. */
static bool needs_post_flush_barrier(nir_instr *instr) {
    for (nir_instr *n = nir_instr_next(instr); n; n = nir_instr_next(n)) {
        if (is_wg_barrier(n)) return false;
        if (n->type == nir_instr_type_jump) return nir_instr_as_jump(n)->type != nir_jump_return;
        if (!is_pure_nonshared_instr(n)) return true;
    }
    for (nir_cf_node *cur = &instr->block->cf_node; cur->parent; cur = cur->parent) {
        if (cur->parent->type == nir_cf_node_loop) return true;
        for (nir_cf_node *sib = nir_cf_node_next(cur); sib; sib = nir_cf_node_next(sib)) {
            if (sib->type == nir_cf_node_block) {
                nir_block *b = nir_cf_node_as_block(sib);
                nir_foreach_instr(n, b) {
                    if (is_wg_barrier(n)) return false;
                    if (n->type == nir_instr_type_jump) return nir_instr_as_jump(n)->type != nir_jump_return;
                    if (!is_pure_nonshared_instr(n)) return true;
                }
            } else {
                return true;
            }
        }
        if (cur->parent->type == nir_cf_node_function) break;
    }
    return false;
}

static bool cf_list_is_empty_blocks(struct exec_list *list) {
    foreach_list_typed(nir_cf_node, node, node, list) {
        if (node->type != nir_cf_node_block) return false;
        if (!exec_list_is_empty(&nir_cf_node_as_block(node)->instr_list)) return false;
    }
    return true;
}

static uint32_t cf_list_count_ib_flushes(struct exec_list *list, nir_intrinsic_instr **single_out) {
    uint32_t cnt = 0;
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) {
                if (is_ib_flush(instr)) {
                    cnt++;
                    if (single_out && cnt == 1) *single_out = nir_instr_as_intrinsic(instr);
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            cnt += cf_list_count_ib_flushes(&nif->then_list, single_out);
            cnt += cf_list_count_ib_flushes(&nif->else_list, single_out);
            break;
        }
        case nir_cf_node_loop:
            cnt += cf_list_count_ib_flushes(&nir_cf_node_as_loop(node)->body, single_out);
            break;
        default:
            break;
        }
    }
    return cnt;
}

/* Check if `branch` is a single flat block with 1 imageblock flush, all other
 * instructions pure & uniform, and no SSA def escaping the block. */
static nir_intrinsic_instr *check_pure_flush_branch(struct exec_list *branch) {
    nir_block *only = NULL;
    foreach_list_typed(nir_cf_node, node, node, branch) {
        if (node->type != nir_cf_node_block) return NULL;
        if (only) return NULL;
        only = nir_cf_node_as_block(node);
    }
    if (!only) return NULL;
    nir_intrinsic_instr *flush = NULL;
    nir_foreach_instr(instr, only) {
        if (is_ib_flush(instr)) {
            if (flush) return NULL;
            flush = nir_instr_as_intrinsic(instr);
            continue;
        }
        if (!is_pure_nonshared_instr(instr)) return NULL;
        nir_def *def = nir_instr_def(instr);
        if (def) {
            nir_foreach_use_including_if(src, def) {
                if (nir_src_is_if(src) || nir_src_use_instr(src)->block != only) return NULL;
            }
        }
    }
    return flush;
}

struct ib_hoist_ctx {
    nir_shader *s;
    uint32_t local[3];
    bool have_mailbox;
    uint32_t mailbox_base;
};

static uint32_t ib_hoist_alloc_mailbox(struct ib_hoist_ctx *hc) {
    if (!hc->have_mailbox) {
        hc->mailbox_base = (hc->s->info.shared_size + 15u) & ~15u;
        hc->s->info.shared_size = hc->mailbox_base + 48u;
        hc->have_mailbox = true;
    }
    return hc->mailbox_base;
}

static void hoist_ib_flushes_list(struct ib_hoist_ctx *hc, struct exec_list *list, bool uniform_cf) {
    if (!uniform_cf) return;
    foreach_list_typed_safe(nir_cf_node, node, node, list) {
        if (node->type == nir_cf_node_block) {
            nir_block *blk = nir_cf_node_as_block(node);
            nir_foreach_instr_safe(instr, blk) {
                if (!is_ib_flush(instr) || is_parallel_ib_flush(instr)) continue;
                nir_intrinsic_instr *fl = nir_instr_as_intrinsic(instr);
                if (!has_preceding_wg_barrier(instr)) {
                    nir_builder b = nir_builder_at(nir_before_instr(instr));
                    emit_wg_shared_barrier(&b);
                }
                nir_intrinsic_set_access(fl, nir_intrinsic_access(fl) | ACCESS_COHERENT);
                if (needs_post_flush_barrier(instr)) {
                    nir_builder b = nir_builder_at(nir_after_instr(instr));
                    emit_wg_shared_barrier(&b);
                }
            }
        } else if (node->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(node);
            bool in_loop = false, bad_jump = false;
            const bool has_bar = cf_list_has_wg_barrier(&nif->then_list, &in_loop, false, &bad_jump) ||
                                 cf_list_has_wg_barrier(&nif->else_list, &in_loop, false, &bad_jump);
            if (has_bar || is_uniform_ssa(nif->condition.ssa, 0)) {
                /* Uniform outer `if`: recurse into both branches. */
                hoist_ib_flushes_list(hc, &nif->then_list, true);
                hoist_ib_flushes_list(hc, &nif->else_list, true);
                continue;
            }
            /* Barrier-free non-uniform `if` in uniform CF: check if it guards an imageblock flush. */
            nir_intrinsic_instr *fl = NULL;
            uint32_t nfl = cf_list_count_ib_flushes(&nif->then_list, &fl) +
                           cf_list_count_ib_flushes(&nif->else_list, &fl);
            if (nfl != 1 || !fl) continue;

            /* Fast path (Sub-case 2A): pure `if (tid == 0) { uniform prep; flush; }` with empty
          * other branch -> unwrap directly with ZERO shared-memory mailbox overhead. */
            bool unwrapped = false;
            bool flush_in_then = cf_list_is_empty_blocks(&nif->else_list);
            bool flush_in_else = !flush_in_then && cf_list_is_empty_blocks(&nif->then_list);
            if ((flush_in_then || flush_in_else) &&
                is_tid_zero_cond(nif->condition.ssa, 0, flush_in_then, hc->local, 0)) {
                struct exec_list *branch = flush_in_then ? &nif->then_list : &nif->else_list;
                nir_intrinsic_instr *pure_fl = check_pure_flush_branch(branch);
                if (pure_fl) {
                    nir_block *src_blk = pure_fl->instr.block;
                    nir_cursor before_if = nir_before_cf_node(&nif->cf_node);
                    nir_foreach_instr_safe(bi, src_blk) nir_instr_move(before_if, bi);
                    nir_cf_node_remove(&nif->cf_node);
                    if (!has_preceding_wg_barrier(&pure_fl->instr)) {
                        nir_builder b = nir_builder_at(nir_before_instr(&pure_fl->instr));
                        emit_wg_shared_barrier(&b);
                    }
                    nir_intrinsic_set_access(pure_fl, nir_intrinsic_access(pure_fl) | ACCESS_COHERENT);
                    if (needs_post_flush_barrier(&pure_fl->instr)) {
                        nir_builder b = nir_builder_at(nir_after_instr(&pure_fl->instr));
                        emit_wg_shared_barrier(&b);
                    }
                    unwrapped = true;
                }
            }
            if (unwrapped) continue;

            /* General fallback (Sub-case 2B): mailbox hoist out of arbitrary uniform-CF `if`.
          * Only hoist when the flush has constant texture slot. */
            if (!nir_src_is_const(fl->src[0])) continue;
            const uint32_t slot = nir_src_as_uint(fl->src[0]);
            const enum pipe_format fmt = nir_intrinsic_format(fl);
            const uint32_t mb = ib_hoist_alloc_mailbox(hc);

            /* Before `if`: thread 0 zeroes active flag + barrier so any thread can safely set it. */
            {
                nir_builder pb = nir_builder_at(nir_before_cf_node(&nif->cf_node));
                nir_push_if(&pb, nir_ieq_imm(&pb, nir_load_local_invocation_index(&pb), 0));
                nir_store_shared(&pb, nir_imm_int(&pb, 0), nir_imm_int(&pb, (int)mb), .align_mul = 16,
                                 .align_offset = 0, .write_mask = 1);
                nir_pop_if(&pb, NULL);
                emit_wg_shared_barrier(&pb);
            }
            /* Inside `if`: replace flush with storing descriptor into shared mailbox.
          * Layout (48 B, 16-byte aligned):
          *   +0  : active (u32 = 1)
          *   +16 : dst_sz (uvec4: dx, dy, sx, sy)
          *   +32 : uvec4(ox, oy, member_off, lod) */
            {
                nir_builder ib = nir_builder_at(nir_before_instr(&fl->instr));
                nir_def *dst_sz = fl->src[1].ssa;
                nir_def *member_off = fl->src[2].ssa;
                nir_def *orig = fl->src[3].ssa;
                nir_def *lod = fl->src[4].ssa;
                nir_def *meta =
                    nir_vec4(&ib, nir_channel(&ib, orig, 0), nir_channel(&ib, orig, 1), member_off, lod);
                nir_store_shared(&ib, nir_imm_int(&ib, 1), nir_imm_int(&ib, (int)mb), .align_mul = 16,
                                 .align_offset = 0, .write_mask = 1);
                nir_store_shared(&ib, dst_sz, nir_imm_int(&ib, (int)(mb + 16u)), .align_mul = 16,
                                 .align_offset = 0, .write_mask = 0xf);
                nir_store_shared(&ib, meta, nir_imm_int(&ib, (int)(mb + 32u)), .align_mul = 16,
                                 .align_offset = 0, .write_mask = 0xf);
                nir_instr_remove(&fl->instr);
            }
            /* Immediately after `if`: barrier, uniform `if (active != 0)` running parallel flush, post-barrier. */
            {
                nir_builder ab = nir_builder_at(nir_after_cf_node(&nif->cf_node));
                emit_wg_shared_barrier(&ab);
                nir_def *act = nir_load_shared(&ab, 1, 32, nir_imm_int(&ab, (int)mb), .align_mul = 16,
                                               .align_offset = 0);
                nir_push_if(&ab, nir_ine_imm(&ab, act, 0));
                nir_def *dst_sz = nir_load_shared(&ab, 4, 32, nir_imm_int(&ab, (int)(mb + 16u)),
                                                  .align_mul = 16, .align_offset = 0);
                nir_def *meta = nir_load_shared(&ab, 4, 32, nir_imm_int(&ab, (int)(mb + 32u)),
                                                .align_mul = 16, .align_offset = 0);
                nir_def *orig = nir_vec4(&ab, nir_channel(&ab, meta, 0), nir_channel(&ab, meta, 1),
                                         nir_imm_int(&ab, 0), nir_imm_int(&ab, 0));
                nir_image_store(&ab, nir_imm_int(&ab, (int)slot), dst_sz, nir_channel(&ab, meta, 2), orig,
                                nir_channel(&ab, meta, 3), .image_dim = GLSL_SAMPLER_DIM_SUBPASS,
                                .format = fmt, .src_type = nir_type_uint32, .access = ACCESS_COHERENT);
                nir_pop_if(&ab, NULL);
                emit_wg_shared_barrier(&ab);
            }
        }
        /* Loops are intentionally not entered: never hoist a workgroup barrier out of a loop. */
    }
}

static void hoist_imageblock_flushes(nir_shader *s, const uint32_t local[3]) {
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    struct ib_hoist_ctx hc = {
        .s = s,
        .local = {local[0], local[1], local[2]},
        .have_mailbox = false,
        .mailbox_base = 0,
    };
    hoist_ib_flushes_list(&hc, &impl->body, true);
    nir_progress(true, impl, nir_metadata_none);
    NIR_PASS(_, s, nir_opt_dce);
}

static bool decode_ib_flush_fmt(enum pipe_format fmt, unsigned *count, unsigned *bits, bool *is_float) {
    switch (fmt) {
    case PIPE_FORMAT_R16_UINT:
        *count = 1;
        *bits = 16;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R16G16_UINT:
        *count = 2;
        *bits = 16;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R16G16B16_UINT:
        *count = 3;
        *bits = 16;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R16G16B16A16_UINT:
        *count = 4;
        *bits = 16;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R32_UINT:
        *count = 1;
        *bits = 32;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R32G32_UINT:
        *count = 2;
        *bits = 32;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R32G32B32_UINT:
        *count = 3;
        *bits = 32;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R32G32B32A32_UINT:
        *count = 4;
        *bits = 32;
        *is_float = false;
        return true;
    case PIPE_FORMAT_R16_FLOAT:
        *count = 1;
        *bits = 16;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R16G16_FLOAT:
        *count = 2;
        *bits = 16;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R16G16B16_FLOAT:
        *count = 3;
        *bits = 16;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R16G16B16A16_FLOAT:
        *count = 4;
        *bits = 16;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R32_FLOAT:
        *count = 1;
        *bits = 32;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R32G32_FLOAT:
        *count = 2;
        *bits = 32;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R32G32B32_FLOAT:
        *count = 3;
        *bits = 32;
        *is_float = true;
        return true;
    case PIPE_FORMAT_R32G32B32A32_FLOAT:
        *count = 4;
        *bits = 32;
        *is_float = true;
        return true;
    default:
        return false;
    }
}

static void emit_ib_pixel_copy(nir_builder *b, const struct fmt_desc *f, unsigned slot, unsigned count,
                               unsigned bits, bool is_float, uint32_t ib_w, uint32_t ib_shared_base,
                               uint32_t ib_pixel_bytes, nir_def *tex_w, nir_def *tex_h, nir_def *tex_pitch,
                               nir_def *tex_base, bool have_base, nir_def *ox, nir_def *oy, bool ox_zero,
                               bool oy_zero, nir_def *dx, nir_def *dy, nir_def *member_off, bool member_zero,
                               nir_def *x, nir_def *y, nir_def *linear_i, bool linear_ib_match) {
    nir_def *tx = nir_iadd(b, dx, x);
    nir_def *ty = nir_iadd(b, dy, y);
    nir_def *in = nir_iand(b, nir_ult(b, tx, tex_w), nir_ult(b, ty, tex_h));
    nir_push_if(b, in);
    {
        nir_def *ib_idx;
        if (linear_ib_match && linear_i) {
            ib_idx = linear_i;
        } else {
            nir_def *ix = ox_zero ? x : nir_iadd(b, ox, x);
            nir_def *iy = oy_zero ? y : nir_iadd(b, oy, y);
            ib_idx = nir_iadd(b, nir_imul_imm(b, iy, (int)ib_w), ix);
        }
        nir_def *off = nir_iadd_imm(b, nir_imul_imm(b, ib_idx, (int)ib_pixel_bytes), (int)ib_shared_base);
        if (!member_zero) off = nir_iadd(b, off, member_off);

        nir_def *addr = nir_iadd(b, nir_imul(b, ty, tex_pitch), nir_imul_imm(b, tx, f->bpp));
        if (have_base) addr = nir_iadd(b, tex_base, addr);
        nir_def *ssbo_idx = nir_imm_int(b, MFCS_TEX_SSBO_BASE + (int)slot);

        /* Raw bit-exact copy fast paths (zero f16<->f32 conversion round-trip). */
        if (count == 4 && bits == 16 && is_float && f->id == F_RGBA16F) {
            nir_def *raw = nir_load_shared(b, 2, 32, off, .align_mul = 8, .align_offset = 0);
            nir_store_ssbo(b, raw, ssbo_idx, addr, .align_mul = 8, .write_mask = 3);
        } else if (count == 4 && bits == 32 && is_float && f->id == F_RGBA32F) {
            nir_def *raw = nir_load_shared(b, 4, 32, off, .align_mul = 8, .align_offset = 0);
            nir_store_ssbo(b, raw, ssbo_idx, addr, .align_mul = 16, .write_mask = 0xf);
        } else if (count == 2 && bits == 16 && is_float && f->id == F_RG16F) {
            nir_def *raw = nir_load_shared(b, 1, 32, off, .align_mul = 4, .align_offset = 0);
            nir_store_ssbo(b, raw, ssbo_idx, addr, .align_mul = 4, .write_mask = 1);
        } else {
            const unsigned align = (count * (bits / 8)) >= 8 ? 8 : 4;
            nir_def *v = nir_load_shared(b, count, bits, off, .align_mul = align, .align_offset = 0);
            if (bits == 16) v = is_float ? nir_f2f32(b, v) : nir_u2u32(b, v);
            store_texel_at(b, f, ssbo_idx, addr, nir_pad_vec4(b, v));
        }
    }
    nir_pop_if(b, NULL);
}

static bool lower_imageblock_flushes(nir_shader *s, struct lower_ctx *lc, uint32_t phys_wg_size,
                                     uint32_t ib_shared_base, uint32_t ib_pixel_bytes) {
    NIR_PASS(_, s, nir_opt_constant_folding);
    NIR_PASS(_, s, nir_opt_algebraic);

    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    nir_intrinsic_instr **flushes = NULL;
    uint32_t nfl = 0, cap = 0;
    nir_foreach_block(blk, impl) {
        nir_foreach_instr(instr, blk) {
            if (is_ib_flush(instr)) {
                if (nfl == cap) {
                    cap = cap ? cap * 2 : 8;
                    flushes = realloc(flushes, cap * sizeof(*flushes));
                }
                flushes[nfl++] = nir_instr_as_intrinsic(instr);
            }
        }
    }
    if (!nfl) {
        free(flushes);
        return true;
    }

    const uint32_t ib_w = lc->ib_w ? lc->ib_w : 1u;
    for (uint32_t fi = 0; fi < nfl; fi++) {
        nir_intrinsic_instr *in = flushes[fi];
        const unsigned slot = nir_src_as_uint(in->src[0]);
        const struct fmt_desc *f = slot_fmt(lc, slot);
        if (!f) {
            snprintf(lc->err, lc->err_size,
                     "texture %u (write): no texture bound or unsupported pixel format", slot);
            lc->failed = true;
            free(flushes);
            return false;
        }
        unsigned count = 4, bits = 16;
        bool is_float = true;
        if (!decode_ib_flush_fmt(nir_intrinsic_format(in), &count, &bits, &is_float)) {
            snprintf(lc->err, lc->err_size, "imageblock flush: unsupported slice format");
            lc->failed = true;
            free(flushes);
            return false;
        }

        const bool parallel = is_parallel_ib_flush(&in->instr) && phys_wg_size > 1u;
        nir_builder b = nir_builder_at(nir_before_instr(&in->instr));

        nir_def *dst_sz = in->src[1].ssa;
        nir_def *member_off = in->src[2].ssa;
        nir_def *orig = in->src[3].ssa;
        nir_def *lod = in->src[4].ssa;

        nir_def *dx = nir_channel(&b, dst_sz, 0), *dy = nir_channel(&b, dst_sz, 1);
        nir_def *sx = nir_channel(&b, dst_sz, 2), *sy = nir_channel(&b, dst_sz, 3);
        nir_def *ox = nir_channel(&b, orig, 0), *oy = nir_channel(&b, orig, 1);

        uint32_t sx_c = 0, sy_c = 0, ox_c = 0, oy_c = 0, mo_c = 0;
        const bool sx_const = extract_const_u32(dst_sz, 2, &sx_c, 0);
        const bool sy_const = extract_const_u32(dst_sz, 3, &sy_c, 0);
        const bool ox_zero = extract_const_u32(orig, 0, &ox_c, 0) && ox_c == 0;
        const bool oy_zero = extract_const_u32(orig, 1, &oy_c, 0) && oy_c == 0;
        const bool mo_zero = extract_const_u32(member_off, 0, &mo_c, 0) && mo_c == 0;
        const bool sx_pow2 = sx_const && sx_c > 0 && (sx_c & (sx_c - 1u)) == 0;
        const unsigned sx_shift = sx_pow2 ? (unsigned)__builtin_ctz(sx_c) : 0u;
        const bool linear_ib_match = ox_zero && oy_zero && sx_const && sx_c == ib_w;

        /* Hoist loop-invariant texture mip parameters once before the flush loop. */
        nir_def *pr = mip_param(&b, lc, slot, lod);
        nir_def *tex_w = nir_channel(&b, pr, 0);
        nir_def *tex_h = nir_channel(&b, pr, 1);
        nir_def *tex_pitch = nir_channel(&b, pr, 2);
        nir_def *tex_base = nir_channel(&b, pr, 3);
        const bool have_base = !def_is_const_zero(tex_base);

        if (parallel && sx_const && sy_const && (uint64_t)sx_c * sy_c <= phys_wg_size) {
            /* Fast path: every physical thread copies at most 1 pixel (zero loop overhead). */
            const uint32_t total_c = sx_c * sy_c;
            if (total_c > 0) {
                nir_def *tid = nir_load_local_invocation_index(&b);
                nir_if *guard = NULL;
                if (total_c < phys_wg_size) guard = nir_push_if(&b, nir_ult_imm(&b, tid, total_c));
                nir_def *x, *y;
                if (sx_pow2) {
                    x = nir_iand_imm(&b, tid, (int)(sx_c - 1u));
                    y = nir_ushr_imm(&b, tid, (int)sx_shift);
                } else {
                    y = nir_udiv_imm(&b, tid, sx_c);
                    x = nir_isub(&b, tid, nir_imul_imm(&b, y, (int)sx_c));
                }
                emit_ib_pixel_copy(&b, f, slot, count, bits, is_float, ib_w, ib_shared_base, ib_pixel_bytes,
                                   tex_w, tex_h, tex_pitch, tex_base, have_base, ox, oy, ox_zero, oy_zero, dx,
                                   dy, member_off, mo_zero, x, y, tid, linear_ib_match);
                if (guard) nir_pop_if(&b, guard);
            }
        } else {
            /* Flat parallel loop (stride = phys_wg_size) or serial fallback (stride = 1). */
            nir_def *total =
                (sx_const && sy_const) ? nir_imm_int(&b, (int)(sx_c * sy_c)) : nir_imul(&b, sx, sy);
            nir_def *start = parallel ? nir_load_local_invocation_index(&b) : nir_imm_int(&b, 0);
            const uint32_t step = parallel ? phys_wg_size : 1u;

            nir_variable *ri = nir_local_variable_create(impl, glsl_uint_type(), "ib_i");
            nir_store_var(&b, ri, start, 1);
            nir_push_loop(&b);
            {
                nir_def *i = nir_load_var(&b, ri);
                nir_push_if(&b, nir_uge(&b, i, total));
                nir_jump(&b, nir_jump_break);
                nir_pop_if(&b, NULL);
                nir_def *x, *y;
                if (sx_pow2) {
                    x = nir_iand_imm(&b, i, (int)(sx_c - 1u));
                    y = nir_ushr_imm(&b, i, (int)sx_shift);
                } else if (sx_const && sx_c > 0) {
                    y = nir_udiv_imm(&b, i, sx_c);
                    x = nir_isub(&b, i, nir_imul_imm(&b, y, (int)sx_c));
                } else {
                    y = nir_udiv(&b, i, sx);
                    x = nir_isub(&b, i, nir_imul(&b, y, sx));
                }
                emit_ib_pixel_copy(&b, f, slot, count, bits, is_float, ib_w, ib_shared_base, ib_pixel_bytes,
                                   tex_w, tex_h, tex_pitch, tex_base, have_base, ox, oy, ox_zero, oy_zero, dx,
                                   dy, member_off, mo_zero, x, y, i, linear_ib_match);
                nir_store_var(&b, ri, nir_iadd_imm(&b, i, (int)step), 1);
            }
            nir_pop_loop(&b, NULL);
        }

        nir_instr_remove(&in->instr);
    }

    free(flushes);
    nir_progress(true, impl, nir_metadata_none);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
    return true;
}
