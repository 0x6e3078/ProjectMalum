/* SPDX-License-Identifier: MIT */
/* Imageblock writes in the NIR of air2nir.c. This is the part of the shared runtime's mfcs/imageblock.inc that
 * doesn't depend on V3D; that file is one unit with the V3D back end, so it can't be included here.
 *
 * air2nir.c marks each write of an imageblock slice to a texture as an image_store with
 * GLSL_SAMPLER_DIM_SUBPASS. No GPU compiler knows that form: every back end has to replace it, or the
 * result is lost. hoist_imageblock_flushes() first moves the marked writes out of `if (tid == 0)`, so that
 * all threads of the group can share the work (ACCESS_COHERENT).
 */
#ifndef MALUM_IMAGEBLOCK_FLUSH_H
#define MALUM_IMAGEBLOCK_FLUSH_H

#include <stdbool.h>
#include <stdint.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_control_flow.h"

static bool is_ib_flush(const nir_instr *instr) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    return in->intrinsic == nir_intrinsic_image_store &&
           nir_intrinsic_image_dim(in) == GLSL_SAMPLER_DIM_SUBPASS;
}

static bool is_parallel_ib_flush(const nir_instr *instr) {
    if (!is_ib_flush(instr)) return false;
    return (nir_intrinsic_access(nir_instr_as_intrinsic(instr)) & ACCESS_COHERENT) != 0;
}

static bool cf_list_has_wg_barrier(struct exec_list *list, bool *in_loop, bool inside_loop,
                                   bool *if_bad_jump) {
    bool found = false;
    foreach_list_typed(nir_cf_node, node, node, list) {
        switch (node->type) {
        case nir_cf_node_block: {
            nir_block *b = nir_cf_node_as_block(node);
            nir_foreach_instr(instr, b) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                const bool is_bar =
                    in->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(in) != SCOPE_NONE;
                if (is_bar || is_parallel_ib_flush(instr)) {
                    found = true;
                    if (inside_loop && in_loop) *in_loop = true;
                }
            }
            break;
        }
        case nir_cf_node_if: {
            nir_if *nif = nir_cf_node_as_if(node);
            bool tb = cf_list_has_wg_barrier(&nif->then_list, in_loop, inside_loop, if_bad_jump);
            bool eb = cf_list_has_wg_barrier(&nif->else_list, in_loop, inside_loop, if_bad_jump);
            if (tb || eb) {
                found = true;
                if (if_bad_jump) {
                    nir_block *tl = nir_if_last_then_block(nif);
                    nir_block *el = nir_if_last_else_block(nif);
                    if (nir_block_ends_in_jump(tl) || nir_block_ends_in_jump(el)) *if_bad_jump = true;
                }
            }
            break;
        }
        case nir_cf_node_loop: {
            nir_loop *loop = nir_cf_node_as_loop(node);
            if (cf_list_has_wg_barrier(&loop->body, in_loop, true, if_bad_jump)) found = true;
            break;
        }
        default:
            break;
        }
    }
    return found;
}

static bool is_wg_barrier(const nir_instr *instr) {
    if (instr->type != nir_instr_type_intrinsic) return false;
    const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
    return in->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(in) != SCOPE_NONE;
}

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

#endif
