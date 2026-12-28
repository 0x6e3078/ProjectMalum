#include "air_to_nir.hpp"

#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/PostDominators.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Type.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#include "../runtime/air_funnel_shift.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace air2v3d {

namespace {

mesa_shader_stage to_mesa_stage(Air2V3DStage s) {
    switch (s) {
    case AIR2V3D_STAGE_VERTEX:
        return MESA_SHADER_VERTEX;
    case AIR2V3D_STAGE_FRAGMENT:
        return MESA_SHADER_FRAGMENT;
    case AIR2V3D_STAGE_COMPUTE:
        return MESA_SHADER_COMPUTE;
    default:
        return MESA_SHADER_FRAGMENT;
    }
}

const glsl_type *llvm_type_to_glsl(const llvm::Type *ty) {
    if (!ty) return glsl_vec4_type();
    unsigned elems = 1;
    const llvm::Type *elem = ty;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        elems = std::min<unsigned>(vt->getNumElements(), 4u);
        elem = vt->getElementType();
    }
    if (elem->isHalfTy()) return glsl_vector_type(GLSL_TYPE_FLOAT16, elems);
    if (elem->isFloatTy() || elem->isDoubleTy()) return glsl_vector_type(GLSL_TYPE_FLOAT, elems);
    if (elem->isIntegerTy(1)) return glsl_vector_type(GLSL_TYPE_BOOL, elems);
    if (elem->isIntegerTy(16)) return glsl_vector_type(GLSL_TYPE_UINT16, elems);
    return glsl_vector_type(GLSL_TYPE_UINT, elems);
}

unsigned llvm_scalar_bits(const llvm::Type *ty) {
    if (!ty) return 32;
    const llvm::Type *elem = ty;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        elem = vt->getElementType();
    }
    if (elem->isHalfTy()) return 16;
    if (elem->isFloatTy()) return 32;
    if (elem->isDoubleTy()) return 32; /* V3D 7.1 operates in FP32/FP16 */
    if (elem->isIntegerTy()) {
        unsigned w = elem->getIntegerBitWidth();
        if (w == 1) return 1;
        if (w <= 8) return 8;
        if (w <= 16) return 16;
        return 32;
    }
    return 32;
}

unsigned llvm_num_components(const llvm::Type *ty) {
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        return std::min<unsigned>(vt->getNumElements(), 4u);
    }
    return 1;
}

struct PtrBinding {
    enum class Kind { Invalid, ConstantUbo, DeviceSsbo, LocalAlloca, Texture, Sampler, ConstGlobal };
    Kind kind = Kind::Invalid;
    uint32_t slot = 0;
    nir_def *byte_offset = nullptr;
    int64_t const_byte_offset = 0;
    bool has_const_offset = true;
    nir_variable *local_var = nullptr;
    const llvm::GlobalVariable *global_var = nullptr;
};

class AirToNirTranslator {
  public:
    AirToNirTranslator(const AirEntryPoint &entry, const Air2V3DCompileOptions &opts,
                       const nir_shader_compiler_options *nir_opts)
        : entry_(entry), dl_(entry.function->getParent()->getDataLayout()) {
        b_ = nir_builder_init_simple_shader(to_mesa_stage(entry.stage), nir_opts, "%s", entry.name.c_str());
        shader_ = b_.shader;
        if (entry.stage == AIR2V3D_STAGE_COMPUTE) {
            shader_->info.workgroup_size[0] = opts.workgroup_size[0] ? opts.workgroup_size[0] : 16;
            shader_->info.workgroup_size[1] = opts.workgroup_size[1] ? opts.workgroup_size[1] : 1;
            shader_->info.workgroup_size[2] = opts.workgroup_size[2] ? opts.workgroup_size[2] : 1;
        }
    }

    Air2V3DStatus run(TranslatedNir &out, std::string &err) {
        if (!setup_entry_bindings(err)) {
            ralloc_free(shader_);
            shader_ = nullptr;
            return AIR2V3D_ERR_UNSUPPORTED_IR;
        }

        /* Pre-allocate NIR local variables for every PHINode (demoted at predecessor edges,
         * then promoted back into optimal SSA by Mesa's nir_lower_vars_to_ssa). */
        for (llvm::BasicBlock &bb : *entry_.function) {
            for (llvm::PHINode &phi : bb.phis()) {
                if (phi.getType()->isPointerTy()) continue;
                nir_variable *v = nir_local_variable_create(nir_shader_get_entrypoint(shader_),
                                                            llvm_type_to_glsl(phi.getType()), "phi");
                phi_vars_[&phi] = v;
            }
        }

        /* Build DominatorTree, PostDominatorTree, and LoopInfo for structured NIR CFG emission */
        dt_.recalculate(*entry_.function);
        pdt_.recalculate(*entry_.function);
        li_.analyze(dt_);

        if (!translate_region(&entry_.function->getEntryBlock(), nullptr, nullptr, nullptr, err)) {
            ralloc_free(shader_);
            shader_ = nullptr;
            return AIR2V3D_ERR_UNSUPPORTED_IR;
        }

        nir_lower_vars_to_ssa(shader_);
        nir_shader_gather_info(shader_, nir_shader_get_entrypoint(shader_));
        nir_validate_shader(shader_, "air2v3d initial translation");

        out.shader = shader_;
        out.bindings = std::move(bindings_);
        out.vs_output_locations = std::move(vs_out_locs_);
        out.num_inputs = num_inputs_;
        out.sampler_32b_mask = sampler_32b_mask_;
        return AIR2V3D_OK;
    }

  private:
    const AirEntryPoint &entry_;
    const llvm::DataLayout &dl_;
    nir_builder b_{};
    nir_shader *shader_ = nullptr;

    llvm::DominatorTree dt_;
    llvm::PostDominatorTree pdt_;
    llvm::LoopInfo li_;
    std::unordered_map<const llvm::Value *, nir_def *> values_;
    std::unordered_map<const llvm::Value *, std::vector<nir_def *>> structs_;
    std::unordered_map<const llvm::Value *, PtrBinding> ptrs_;
    std::unordered_map<const llvm::PHINode *, nir_variable *> phi_vars_;
    std::vector<Air2V3DBinding> bindings_;
    std::vector<uint32_t> vs_out_locs_;
    uint32_t next_ubo_slot_ = 0;
    uint32_t next_ssbo_slot_ = 0;
    uint32_t next_tex_slot_ = 0;
    uint32_t next_sampler_slot_ = 0;
    uint32_t num_inputs_ = 0;
    uint32_t sampler_32b_mask_ = 0;

    void record_binding(Air2V3DBindingKind kind, uint32_t metal_index, uint32_t v3d_slot, uint32_t components,
                        const std::string &name) {
        Air2V3DBinding b{};
        b.kind = kind;
        b.metal_index = metal_index;
        b.v3d_slot = v3d_slot;
        b.components = components;
        std::strncpy(b.name, name.c_str(), sizeof(b.name) - 1);
        bindings_.push_back(b);
    }

    const AirParamBinding *find_param_meta(uint32_t arg_idx) const {
        for (const auto &p : entry_.params) {
            if (p.arg_index == arg_idx) return &p;
        }
        return nullptr;
    }

    bool setup_entry_bindings(std::string &err) {
        uint32_t auto_attr = 0;
        for (unsigned i = 0; i < entry_.function->arg_size(); ++i) {
            const llvm::Argument *arg = entry_.function->getArg(i);
            const AirParamBinding *meta = find_param_meta(i);
            ArgSemantic sem = meta ? meta->semantic : ArgSemantic::Unknown;
            uint32_t metal_idx = meta ? meta->metal_index : i;
            uint32_t loc = meta ? meta->location : auto_attr;
            std::string pname = meta ? meta->name : arg->getName().str();
            if (pname.empty()) pname = "arg" + std::to_string(i);

            /* Infer semantic if metadata was omitted (e.g., standalone LLVM IR tests) */
            if (sem == ArgSemantic::Unknown) {
                if (const auto *pt = llvm::dyn_cast<llvm::PointerType>(arg->getType())) {
                    sem = (pt->getAddressSpace() == 2) ? ArgSemantic::BufferConstant
                                                       : ArgSemantic::BufferDevice;
                } else {
                    sem = ArgSemantic::StageIn;
                }
            }

            switch (sem) {
            case ArgSemantic::StageIn: {
                const glsl_type *gty = llvm_type_to_glsl(arg->getType());
                nir_variable *var = nir_variable_create(shader_, nir_var_shader_in, gty, pname.c_str());
                if (entry_.stage == AIR2V3D_STAGE_VERTEX) {
                    var->data.location = VERT_ATTRIB_GENERIC0 + loc;
                    var->data.driver_location = num_inputs_++;
                } else {
                    var->data.location = VARYING_SLOT_VAR0 + loc;
                    var->data.driver_location = num_inputs_++;
                    var->data.interpolation = INTERP_MODE_SMOOTH;
                }
                values_[arg] = nir_load_var(&b_, var);
                record_binding(AIR2V3D_BIND_STAGE_IN, loc, var->data.driver_location,
                               llvm_num_components(arg->getType()), pname);
                auto_attr++;
                break;
            }
            case ArgSemantic::VertexId:
                values_[arg] = nir_load_vertex_id(&b_);
                break;
            case ArgSemantic::InstanceId:
                values_[arg] = nir_load_instance_id(&b_);
                break;
            case ArgSemantic::Position: {
                nir_variable *pos =
                    nir_variable_create(shader_, nir_var_shader_in, glsl_vec4_type(), "frag_coord");
                pos->data.location = VARYING_SLOT_POS;
                values_[arg] = nir_load_var(&b_, pos);
                break;
            }
            case ArgSemantic::FrontFacing:
                values_[arg] = nir_load_front_face(&b_, 1);
                break;
            case ArgSemantic::SampleId:
                values_[arg] = nir_load_sample_id(&b_);
                break;
            case ArgSemantic::ThreadPosInGrid: {
                nir_def *gid = nir_load_global_invocation_id(&b_, 32);
                unsigned nc = llvm_num_components(arg->getType());
                values_[arg] = (nc == 3) ? gid : nir_trim_vector(&b_, gid, nc);
                break;
            }
            case ArgSemantic::ThreadPosInThreadgroup: {
                nir_def *lid = nir_load_local_invocation_id(&b_);
                unsigned nc = llvm_num_components(arg->getType());
                values_[arg] = (nc == 3) ? lid : nir_trim_vector(&b_, lid, nc);
                break;
            }
            case ArgSemantic::ThreadgroupPosInGrid: {
                nir_def *wid = nir_load_workgroup_id(&b_);
                unsigned nc = llvm_num_components(arg->getType());
                values_[arg] = (nc == 3) ? wid : nir_trim_vector(&b_, wid, nc);
                break;
            }
            case ArgSemantic::ThreadIndexInThreadgroup:
                values_[arg] = nir_load_local_invocation_index(&b_);
                break;
            case ArgSemantic::BufferConstant: {
                uint32_t slot = next_ubo_slot_++;
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::ConstantUbo;
                pb.slot = slot;
                pb.byte_offset = nir_imm_int(&b_, 0);
                ptrs_[arg] = pb;
                shader_->info.num_ubos = std::max<uint32_t>(shader_->info.num_ubos, slot + 1);
                record_binding(AIR2V3D_BIND_BUFFER_CONSTANT, metal_idx, slot, 4, pname);
                break;
            }
            case ArgSemantic::BufferDevice: {
                uint32_t slot = next_ssbo_slot_++;
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::DeviceSsbo;
                pb.slot = slot;
                pb.byte_offset = nir_imm_int(&b_, 0);
                ptrs_[arg] = pb;
                shader_->info.num_ssbos = std::max<uint32_t>(shader_->info.num_ssbos, slot + 1);
                record_binding(AIR2V3D_BIND_BUFFER_DEVICE, metal_idx, slot, 4, pname);
                break;
            }
            case ArgSemantic::Texture2D: {
                uint32_t slot = next_tex_slot_++;
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::Texture;
                pb.slot = slot;
                ptrs_[arg] = pb;
                BITSET_SET(shader_->info.textures_used, slot);
                sampler_32b_mask_ |= (1u << slot);
                record_binding(AIR2V3D_BIND_TEXTURE_2D, metal_idx, slot, 4, pname);
                break;
            }
            case ArgSemantic::Sampler: {
                uint32_t slot = next_sampler_slot_++;
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::Sampler;
                pb.slot = slot;
                ptrs_[arg] = pb;
                record_binding(AIR2V3D_BIND_SAMPLER, metal_idx, slot, 1, pname);
                break;
            }
            default:
                err = "Unsupported parameter semantic on argument " + pname;
                return false;
            }
        }
        return true;
    }

    nir_def *get_value(const llvm::Value *v, std::string &err) {
        auto it = values_.find(v);
        if (it != values_.end()) return it->second;

        if (const auto *cf = llvm::dyn_cast<llvm::ConstantFP>(v)) {
            float fv = cf->getValueAPF().convertToFloat();
            return (v->getType()->isHalfTy()) ? nir_imm_float16(&b_, fv) : nir_imm_float(&b_, fv);
        }
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
            unsigned bits = llvm_scalar_bits(v->getType());
            if (bits == 1) return nir_imm_bool(&b_, !ci->isZero());
            return nir_imm_intN_t(&b_, ci->getZExtValue(), bits);
        }
        if (const auto *cdv = llvm::dyn_cast<llvm::ConstantDataVector>(v)) {
            unsigned n = std::min<unsigned>(cdv->getNumElements(), 4u);
            nir_def *elems[4]{};
            for (unsigned i = 0; i < n; ++i) {
                if (cdv->getElementType()->isFloatingPointTy()) {
                    float fv = cdv->getElementAsAPFloat(i).convertToFloat();
                    elems[i] =
                        cdv->getElementType()->isHalfTy() ? nir_imm_float16(&b_, fv) : nir_imm_float(&b_, fv);
                } else {
                    elems[i] = nir_imm_intN_t(&b_, cdv->getElementAsInteger(i),
                                              llvm_scalar_bits(cdv->getElementType()));
                }
            }
            return nir_vec(&b_, elems, n);
        }
        if (const auto *cv = llvm::dyn_cast<llvm::ConstantVector>(v)) {
            unsigned n = std::min<unsigned>(cv->getNumOperands(), 4u);
            nir_def *elems[4]{};
            for (unsigned i = 0; i < n; ++i) {
                elems[i] = get_value(cv->getOperand(i), err);
                if (!elems[i]) return nullptr;
            }
            return nir_vec(&b_, elems, n);
        }
        if (llvm::isa<llvm::ConstantAggregateZero>(v) || llvm::isa<llvm::UndefValue>(v)) {
            unsigned n = llvm_num_components(v->getType());
            unsigned bits = llvm_scalar_bits(v->getType());
            return nir_imm_zero(&b_, n, bits);
        }

        err = "Unresolved LLVM SSA value in AIR translation";
        return nullptr;
    }

    PtrBinding resolve_ptr(const llvm::Value *v) {
        if (!v) return {};
        auto it = ptrs_.find(v);
        if (it != ptrs_.end()) return it->second;

        if (const auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(v)) {
            if (gv->getName().starts_with("__air_sampler_state")) {
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::Sampler;
                pb.slot = next_sampler_slot_++;
                ptrs_[v] = pb;
                record_binding(AIR2V3D_BIND_SAMPLER, pb.slot, pb.slot, 1, gv->getName().str());
                return pb;
            }
            if (gv->hasInitializer()) {
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::ConstGlobal;
                pb.global_var = gv;
                pb.byte_offset = nir_imm_int(&b_, 0);
                pb.const_byte_offset = 0;
                pb.has_const_offset = true;
                return pb;
            }
        }

        if (const auto *ce = llvm::dyn_cast<llvm::ConstantExpr>(v)) {
            if (ce->getOpcode() == llvm::Instruction::GetElementPtr) {
                PtrBinding base = resolve_ptr(ce->getOperand(0));
                if (base.kind != PtrBinding::Kind::Invalid) {
                    const auto *gep_op = llvm::cast<llvm::GEPOperator>(ce);
                    llvm::APInt ap_off(64, 0);
                    if (gep_op->accumulateConstantOffset(dl_, ap_off)) {
                        int64_t delta = ap_off.getSExtValue();
                        base.const_byte_offset += delta;
                        base.byte_offset = base.byte_offset ? nir_iadd_imm(&b_, base.byte_offset,
                                                                           static_cast<uint32_t>(delta))
                                                            : nir_imm_int(&b_, static_cast<uint32_t>(delta));
                        return base;
                    }
                }
            }
        }

        const llvm::Value *stripped = v->stripPointerCasts();
        if (stripped != v) return resolve_ptr(stripped);
        return {};
    }

    nir_def *load_from_const_global(const PtrBinding &pb, const llvm::Type *load_ty, std::string &err) {
        if (!pb.global_var || !pb.global_var->hasInitializer()) {
            err = "Constant global has no initializer";
            return nullptr;
        }
        const llvm::Constant *init = pb.global_var->getInitializer();
        const unsigned nc = llvm_num_components(load_ty);
        const unsigned bits = llvm_scalar_bits(load_ty);
        const llvm::Type *elem_ty = load_ty;
        if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(load_ty)) {
            elem_ty = vt->getElementType();
        }

        /* Flatten constant initializer bytes */
        const uint64_t total_bytes = dl_.getTypeAllocSize(init->getType());
        std::vector<uint8_t> bytes(total_bytes, 0);
        auto write_const = [&](auto &self, const llvm::Constant *c, uint64_t off) -> void {
            if (!c || llvm::isa<llvm::ConstantAggregateZero>(c) || llvm::isa<llvm::UndefValue>(c)) return;
            if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(c)) {
                uint64_t v = ci->getZExtValue();
                uint64_t sz = dl_.getTypeStoreSize(ci->getType());
                if (off + sz <= bytes.size()) std::memcpy(bytes.data() + off, &v, std::min<uint64_t>(sz, 8));
            } else if (const auto *cf = llvm::dyn_cast<llvm::ConstantFP>(c)) {
                if (cf->getType()->isFloatTy() && off + 4 <= bytes.size()) {
                    float fv = cf->getValueAPF().convertToFloat();
                    std::memcpy(bytes.data() + off, &fv, 4);
                } else if (cf->getType()->isHalfTy() && off + 2 <= bytes.size()) {
                    uint16_t hv = static_cast<uint16_t>(cf->getValueAPF().bitcastToAPInt().getZExtValue());
                    std::memcpy(bytes.data() + off, &hv, 2);
                }
            } else if (const auto *cds = llvm::dyn_cast<llvm::ConstantDataSequential>(c)) {
                llvm::StringRef raw = cds->getRawDataValues();
                if (off + raw.size() <= bytes.size()) {
                    std::memcpy(bytes.data() + off, raw.data(), raw.size());
                }
            } else if (const auto *ca = llvm::dyn_cast<llvm::ConstantArray>(c)) {
                uint64_t stride = dl_.getTypeAllocSize(ca->getType()->getElementType());
                for (unsigned i = 0; i < ca->getNumOperands(); ++i) {
                    self(self, ca->getOperand(i), off + i * stride);
                }
            } else if (const auto *cs = llvm::dyn_cast<llvm::ConstantStruct>(c)) {
                const llvm::StructLayout *sl = dl_.getStructLayout(cs->getType());
                for (unsigned i = 0; i < cs->getNumOperands(); ++i) {
                    self(self, cs->getOperand(i), off + sl->getElementOffset(i));
                }
            } else if (const auto *cv = llvm::dyn_cast<llvm::ConstantVector>(c)) {
                uint64_t stride = dl_.getTypeAllocSize(cv->getType()->getElementType());
                for (unsigned i = 0; i < cv->getNumOperands(); ++i) {
                    self(self, cv->getOperand(i), off + i * stride);
                }
            }
        };
        write_const(write_const, init, 0);

        auto decode_elem = [&](uint64_t byte_off) -> nir_def * {
            if (elem_ty->isFloatTy() && byte_off + 4 <= bytes.size()) {
                float fv = 0.0f;
                std::memcpy(&fv, bytes.data() + byte_off, 4);
                return nir_imm_float(&b_, fv);
            }
            if (elem_ty->isHalfTy() && byte_off + 2 <= bytes.size()) {
                uint16_t hv = 0;
                std::memcpy(&hv, bytes.data() + byte_off, 2);
                return nir_imm_intN_t(&b_, hv, 16);
            }
            uint64_t iv = 0;
            uint64_t esz = dl_.getTypeStoreSize(const_cast<llvm::Type *>(elem_ty));
            if (byte_off + esz <= bytes.size()) {
                std::memcpy(&iv, bytes.data() + byte_off, std::min<uint64_t>(esz, 8));
            }
            if (bits == 1) return nir_imm_bool(&b_, iv != 0);
            return nir_imm_intN_t(&b_, iv, bits);
        };

        const uint64_t elem_stride = dl_.getTypeAllocSize(const_cast<llvm::Type *>(elem_ty));
        if (pb.has_const_offset) {
            nir_def *comps[4]{};
            for (unsigned i = 0; i < nc; ++i) {
                comps[i] = decode_elem(static_cast<uint64_t>(pb.const_byte_offset) + i * elem_stride);
            }
            return (nc == 1) ? comps[0] : nir_vec(&b_, comps, nc);
        }

        /* Dynamic index into constant array: select chain over elements (clean, works on V3D!) */
        const uint64_t item_stride = dl_.getTypeAllocSize(const_cast<llvm::Type *>(load_ty));
        const uint64_t count = (item_stride > 0) ? (bytes.size() / item_stride) : 0;
        if (count == 0 || count > 256) {
            err = "Unsupported dynamic constant global array size";
            return nullptr;
        }
        nir_def *off_def = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
        auto decode_item = [&](uint64_t idx) -> nir_def * {
            nir_def *comps[4]{};
            for (unsigned c = 0; c < nc; ++c) {
                comps[c] = decode_elem(idx * item_stride + c * elem_stride);
            }
            return (nc == 1) ? comps[0] : nir_vec(&b_, comps, nc);
        };
        nir_def *acc = decode_item(0);
        for (uint64_t i = 1; i < count; ++i) {
            nir_def *cond = nir_ieq_imm(&b_, off_def, static_cast<uint32_t>(i * item_stride));
            acc = nir_bcsel(&b_, cond, decode_item(i), acc);
        }
        return acc;
    }

    nir_def *ensure_f32(nir_def *d) {
        if (!d) return nullptr;
        return (d->bit_size == 16) ? nir_f2f32(&b_, d) : d;
    }

    bool translate_air_call(const llvm::CallInst &ci, std::string &err) {
        const llvm::Function *callee = ci.getCalledFunction();
        if (!callee) {
            err = "Indirect calls are not supported in Metal AIR";
            return false;
        }
        llvm::StringRef fn = callee->getName();

        /* Strip Metal fast-math prefix ("air.fast_" -> "air.") */
        std::string norm = fn.str();
        if (fn.starts_with("air.fast_")) {
            norm = "air." + fn.substr(9).str();
        }
        llvm::StringRef op(norm);

        auto arg = [&](unsigned i) -> nir_def * {
            if (i >= ci.arg_size()) {
                err = "AIR intrinsic " + fn.str() + " missing operand " + std::to_string(i);
                return nullptr;
            }
            return get_value(ci.getArgOperand(i), err);
        };

        /* --- Math Intrinsics (Metal AIR + LLVM Intrinsics) --- */
        if (op.starts_with("air.fma.") || callee->getIntrinsicID() == llvm::Intrinsic::fma ||
            callee->getIntrinsicID() == llvm::Intrinsic::fmuladd) {
            nir_def *a = arg(0), *b = arg(1), *c = arg(2);
            if (!a || !b || !c) return false;
            values_[&ci] = nir_fadd(&b_, nir_fmul(&b_, a, b), c);
            return true;
        }
        if (op.starts_with("air.dot.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fdot(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.sqrt.") || callee->getIntrinsicID() == llvm::Intrinsic::sqrt) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fsqrt(&b_, a);
            return true;
        }
        if (op.starts_with("air.rsqrt.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_frsq(&b_, a);
            return true;
        }
        if (op.starts_with("air.sin.") || callee->getIntrinsicID() == llvm::Intrinsic::sin) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fsin(&b_, a);
            return true;
        }
        if (op.starts_with("air.cos.") || callee->getIntrinsicID() == llvm::Intrinsic::cos) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fcos(&b_, a);
            return true;
        }
        if (op.starts_with("air.exp2.") || callee->getIntrinsicID() == llvm::Intrinsic::exp2) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fexp2(&b_, a);
            return true;
        }
        if (op.starts_with("air.exp.") || callee->getIntrinsicID() == llvm::Intrinsic::exp) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fexp2(&b_, nir_fmul_imm(&b_, a, 1.4426950408889634f));
            return true;
        }
        if (op.starts_with("air.log2.") || callee->getIntrinsicID() == llvm::Intrinsic::log2) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_flog2(&b_, a);
            return true;
        }
        if (op.starts_with("air.log.") || callee->getIntrinsicID() == llvm::Intrinsic::log) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fmul_imm(&b_, nir_flog2(&b_, a), 0.6931471805599453f);
            return true;
        }
        if (op.starts_with("air.pow.") || op.starts_with("air.powr.") ||
            callee->getIntrinsicID() == llvm::Intrinsic::pow) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fpow(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fabs.") || callee->getIntrinsicID() == llvm::Intrinsic::fabs) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fabs(&b_, a);
            return true;
        }
        if (op.starts_with("air.fmin.") || callee->getIntrinsicID() == llvm::Intrinsic::minnum) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fmin(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fmax.") || callee->getIntrinsicID() == llvm::Intrinsic::maxnum) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_fmax(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.fclamp.") || op.starts_with("air.clamp.")) {
            nir_def *x = arg(0), *lo = arg(1), *hi = arg(2);
            if (!x || !lo || !hi) return false;
            values_[&ci] = nir_fclamp(&b_, x, lo, hi);
            return true;
        }
        if (op.starts_with("air.saturate.")) {
            nir_def *x = arg(0);
            if (!x) return false;
            values_[&ci] = nir_fsat(&b_, x);
            return true;
        }
        if (op.starts_with("air.floor.") || callee->getIntrinsicID() == llvm::Intrinsic::floor) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ffloor(&b_, a);
            return true;
        }
        if (op.starts_with("air.ceil.") || callee->getIntrinsicID() == llvm::Intrinsic::ceil) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fceil(&b_, a);
            return true;
        }
        if (op.starts_with("air.fract.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ffract(&b_, a);
            return true;
        }
        if (op.starts_with("air.mix.")) {
            nir_def *x = arg(0), *y = arg(1), *t = arg(2);
            if (!x || !y || !t) return false;
            values_[&ci] = nir_flrp(&b_, x, y, t);
            return true;
        }
        if (op.starts_with("air.dfdx.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ddx(&b_, a);
            return true;
        }
        if (op.starts_with("air.dfdy.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ddy(&b_, a);
            return true;
        }
        if (op == "air.discard_fragment") {
            nir_discard(&b_);
            return true;
        }

        /* --- Additional AIR 2.9 Math / Logic / Convert Intrinsics --- */
        if (op.starts_with("air.all.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            nir_def *res = nir_channel(&b_, a, 0);
            for (unsigned c = 1; c < a->num_components; ++c) {
                res = nir_iand(&b_, res, nir_channel(&b_, a, c));
            }
            values_[&ci] = res;
            return true;
        }
        if (op.starts_with("air.any.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            nir_def *res = nir_channel(&b_, a, 0);
            for (unsigned c = 1; c < a->num_components; ++c) {
                res = nir_ior(&b_, res, nir_channel(&b_, a, c));
            }
            values_[&ci] = res;
            return true;
        }
        if (op.starts_with("air.sign.")) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fsign(&b_, a);
            return true;
        }
        if (op.starts_with("air.round.") || op.starts_with("air.rint.") ||
            callee->getIntrinsicID() == llvm::Intrinsic::round ||
            callee->getIntrinsicID() == llvm::Intrinsic::rint) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_fround_even(&b_, a);
            return true;
        }
        if (op.starts_with("air.trunc.") || callee->getIntrinsicID() == llvm::Intrinsic::trunc) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_ftrunc(&b_, a);
            return true;
        }
        if (op.starts_with("air.step.")) {
            nir_def *edge = arg(0), *x = arg(1);
            if (!edge || !x) return false;
            values_[&ci] = nir_bcsel(&b_, nir_flt(&b_, x, edge), nir_imm_floatN_t(&b_, 0.0, x->bit_size),
                                     nir_imm_floatN_t(&b_, 1.0, x->bit_size));
            return true;
        }
        if (op.starts_with("air.smoothstep.")) {
            nir_def *e0 = arg(0), *e1 = arg(1), *x = arg(2);
            if (!e0 || !e1 || !x) return false;
            nir_def *t = nir_fsat(&b_, nir_fdiv(&b_, nir_fsub(&b_, x, e0), nir_fsub(&b_, e1, e0)));
            nir_def *three = nir_imm_floatN_t(&b_, 3.0, t->bit_size);
            nir_def *two = nir_imm_floatN_t(&b_, 2.0, t->bit_size);
            values_[&ci] = nir_fmul(&b_, nir_fmul(&b_, t, t), nir_fsub(&b_, three, nir_fmul(&b_, two, t)));
            return true;
        }
        if (op.starts_with("air.select.")) {
            nir_def *a = arg(0), *b = arg(1), *c = arg(2);
            if (!a || !b || !c) return false;
            values_[&ci] = nir_bcsel(&b_, c, b, a);
            return true;
        }
        if (op.starts_with("air.convert.")) {
            /* Format: air.convert.<dst_kind>.<dst_ty>.<src_kind>.<src_ty> (f/s/u) */
            nir_def *a = arg(0);
            if (!a) return false;
            unsigned dst_bits = llvm_scalar_bits(ci.getType());
            bool dst_f = op.starts_with("air.convert.f.");
            bool dst_s = op.starts_with("air.convert.s.");
            bool src_f = op.contains(".f.f") || op.contains(".f.v");
            bool src_s = op.contains(".s.i") || op.contains(".s.v");
            if (dst_f && src_f)
                values_[&ci] = nir_f2fN(&b_, a, dst_bits);
            else if (dst_f && src_s)
                values_[&ci] = nir_i2fN(&b_, a, dst_bits);
            else if (dst_f)
                values_[&ci] = nir_u2fN(&b_, a, dst_bits);
            else if (src_f && dst_s)
                values_[&ci] = nir_f2iN(&b_, a, dst_bits);
            else if (src_f)
                values_[&ci] = nir_f2uN(&b_, a, dst_bits);
            else if (src_s)
                values_[&ci] = nir_i2iN(&b_, a, dst_bits);
            else
                values_[&ci] = nir_u2uN(&b_, a, dst_bits);
            return true;
        }
        if (op.starts_with("air.abs.") || callee->getIntrinsicID() == llvm::Intrinsic::abs) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_iabs(&b_, a);
            return true;
        }
        if (callee->getIntrinsicID() == llvm::Intrinsic::smax || op.starts_with("air.max.s.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_imax(&b_, a, b);
            return true;
        }
        if (callee->getIntrinsicID() == llvm::Intrinsic::smin || op.starts_with("air.min.s.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_imin(&b_, a, b);
            return true;
        }
        if (callee->getIntrinsicID() == llvm::Intrinsic::umax || op.starts_with("air.max.u.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_umax(&b_, a, b);
            return true;
        }
        if (callee->getIntrinsicID() == llvm::Intrinsic::umin || op.starts_with("air.min.u.")) {
            nir_def *a = arg(0), *b = arg(1);
            if (!a || !b) return false;
            values_[&ci] = nir_umin(&b_, a, b);
            return true;
        }
        if (op.starts_with("air.clz.") || callee->getIntrinsicID() == llvm::Intrinsic::ctlz) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_uclz(&b_, a);
            return true;
        }
        if (op.starts_with("air.popcount.") || callee->getIntrinsicID() == llvm::Intrinsic::ctpop) {
            nir_def *a = arg(0);
            if (!a) return false;
            values_[&ci] = nir_bit_count(&b_, a);
            return true;
        }
        if (const auto id = callee->getIntrinsicID();
            id == llvm::Intrinsic::fshl || id == llvm::Intrinsic::fshr) {
            nir_def *high = arg(0), *low = arg(1), *count = arg(2);
            if (!high || !low || !count) return false;
            values_[&ci] = air_funnel_shift(&b_, id == llvm::Intrinsic::fshl, high, low, count);
            return true;
        }
        if (op.starts_with("llvm.lifetime.") || op.starts_with("llvm.dbg.") ||
            op.starts_with("llvm.assume")) {
            return true;
        }

        /* --- Metal 1D / 2D / 3D / Cube Texture Sampling (Core for WindowServer & Liquid Glass!) --- */
        if (op.starts_with("air.sample_texture_2d.") || op.starts_with("air.sample_texture_1d.") ||
            op.starts_with("air.sample_texture_2d_grad.") || op.starts_with("air.sample_texture_2d_lod.") ||
            op.starts_with("air.sample_texture_3d.") || op.starts_with("air.sample_texture_cube.")) {
            if (ci.arg_size() < 3) {
                err = "air.sample_texture expects at least (texture, sampler, coord)";
                return false;
            }
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            PtrBinding smp_b = resolve_ptr(ci.getArgOperand(1));
            nir_def *coord = arg(2);
            if (!coord) return false;

            const bool is_1d = op.starts_with("air.sample_texture_1d.");
            const bool is_3d = op.starts_with("air.sample_texture_3d.");
            const bool is_cube = op.starts_with("air.sample_texture_cube.");
            const unsigned coord_comps = is_1d ? 1u : (is_3d || is_cube) ? 3u : 2u;

            nir_tex_instr *tex = nir_tex_instr_create(shader_, 1);
            tex->op = nir_texop_tex;
            tex->sampler_dim = is_1d     ? GLSL_SAMPLER_DIM_1D
                               : is_3d   ? GLSL_SAMPLER_DIM_3D
                               : is_cube ? GLSL_SAMPLER_DIM_CUBE
                                         : GLSL_SAMPLER_DIM_2D;
            tex->dest_type = nir_type_float32;
            tex->coord_components = coord_comps;
            tex->texture_index = tex_b.slot;
            tex->sampler_index = smp_b.slot;
            nir_def *c_f32 = ensure_f32(coord);
            tex->src[0] = nir_tex_src_for_ssa(
                nir_tex_src_coord,
                (c_f32->num_components == coord_comps) ? c_f32 : nir_trim_vector(&b_, c_f32, coord_comps));
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b_, &tex->instr);

            /* AIR 2.9 returns { <4 x float>, i8 } (color + sparse residency flag) */
            if (ci.getType()->isStructTy()) {
                structs_[&ci] = {&tex->def, nir_imm_intN_t(&b_, 1, 8)};
            } else {
                values_[&ci] = &tex->def;
            }
            return true;
        }

        /* --- Metal 2D Texture Fetch (texelFetch / read) --- */
        if (op.starts_with("air.read_texture_2d.")) {
            if (ci.arg_size() < 2) {
                err = "air.read_texture_2d expects at least (texture, coord)";
                return false;
            }
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            nir_def *coord = arg(1);
            if (!coord) return false;
            nir_def *lod = (ci.arg_size() >= 3) ? arg(2) : nir_imm_int(&b_, 0);

            nir_tex_instr *tex = nir_tex_instr_create(shader_, 2);
            tex->op = nir_texop_txf;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->dest_type = nir_type_float32;
            tex->coord_components = 2;
            tex->texture_index = tex_b.slot;
            tex->sampler_index = tex_b.slot;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(&b_, coord, 2));
            tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(&b_, &tex->instr);
            if (ci.getType()->isStructTy()) {
                structs_[&ci] = {&tex->def, nir_imm_intN_t(&b_, 1, 8)};
            } else {
                values_[&ci] = &tex->def;
            }
            return true;
        }

        /* --- Metal 2D Texture Dimensions --- */
        if (op.starts_with("air.get_width_texture_2d.") || op.starts_with("air.get_height_texture_2d.")) {
            PtrBinding tex_b = resolve_ptr(ci.getArgOperand(0));
            nir_tex_instr *txs = nir_tex_instr_create(shader_, 1);
            txs->op = nir_texop_txs;
            txs->sampler_dim = GLSL_SAMPLER_DIM_2D;
            txs->dest_type = nir_type_uint32;
            txs->texture_index = tex_b.slot;
            txs->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b_, 0));
            nir_def_init(&txs->instr, &txs->def, 2, 32);
            nir_builder_instr_insert(&b_, &txs->instr);
            values_[&ci] = nir_channel(&b_, &txs->def, op.starts_with("air.get_width") ? 0 : 1);
            return true;
        }

        /* --- Threadgroup Barrier --- */
        if (op.starts_with("air.wg.barrier")) {
            nir_barrier(&b_, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
                        nir_var_mem_shared | nir_var_mem_ssbo);
            return true;
        }

        err = "Unsupported AIR call: " + fn.str();
        return false;
    }

    bool emit_return_outputs(const llvm::ReturnInst &ri, std::string &err) {
        const llvm::Value *rv = ri.getReturnValue();
        if (!rv) return true;

        auto emit_one = [&](nir_def *val, const AirOutputBinding &ob, const llvm::Type *ty) {
            nir_def *v32 = ensure_f32(val);
            const glsl_type *gty = glsl_vector_type(GLSL_TYPE_FLOAT, v32->num_components);
            nir_variable *var = nir_variable_create(shader_, nir_var_shader_out, gty, ob.name.c_str());
            if (entry_.stage == AIR2V3D_STAGE_VERTEX) {
                if (ob.is_position) {
                    var->data.location = VARYING_SLOT_POS;
                } else if (ob.is_point_size) {
                    var->data.location = VARYING_SLOT_PSIZ;
                } else {
                    var->data.location = VARYING_SLOT_VAR0 + ob.location;
                    vs_out_locs_.push_back(ob.location);
                }
            } else if (entry_.stage == AIR2V3D_STAGE_FRAGMENT) {
                if (ob.is_depth) {
                    var->data.location = FRAG_RESULT_DEPTH;
                } else {
                    var->data.location = FRAG_RESULT_DATA0 + ob.index;
                }
            }
            nir_store_var(&b_, var, v32, (1u << v32->num_components) - 1u);
            record_binding(AIR2V3D_BIND_STAGE_OUT, ob.index, var->data.location, v32->num_components,
                           ob.name);
        };

        if (const auto *st = llvm::dyn_cast<llvm::StructType>(rv->getType())) {
            auto it = structs_.find(rv);
            if (it == structs_.end()) {
                err = "Struct return value has no tracked aggregate elements";
                return false;
            }
            const auto &fields = it->second;
            for (unsigned i = 0; i < st->getNumElements(); ++i) {
                AirOutputBinding ob;
                if (i < entry_.outputs.size()) {
                    ob = entry_.outputs[i];
                } else {
                    ob.is_position = (entry_.stage == AIR2V3D_STAGE_VERTEX && i == 0);
                    ob.is_render_target = (entry_.stage == AIR2V3D_STAGE_FRAGMENT);
                    ob.index = i;
                    ob.location = (entry_.stage == AIR2V3D_STAGE_VERTEX && i > 0) ? (i - 1) : i;
                    ob.name = ob.is_position ? "position" : ("out" + std::to_string(i));
                }
                if (i < fields.size() && fields[i]) {
                    emit_one(fields[i], ob, st->getElementType(i));
                }
            }
            return true;
        }

        /* Direct vector/scalar return value (e.g., fragment returning float4 -> [[color(0)]]) */
        nir_def *val = get_value(rv, err);
        if (!val) return false;
        AirOutputBinding ob;
        if (!entry_.outputs.empty()) {
            ob = entry_.outputs[0];
        } else {
            ob.is_position = (entry_.stage == AIR2V3D_STAGE_VERTEX);
            ob.is_render_target = (entry_.stage == AIR2V3D_STAGE_FRAGMENT);
            ob.index = 0;
            ob.location = 0;
            ob.name = ob.is_position ? "position" : "color0";
        }
        emit_one(val, ob, rv->getType());
        return true;
    }

    bool emit_phi_copies(const llvm::BasicBlock *from_bb, const llvm::BasicBlock *to_bb, std::string &err) {
        if (!to_bb) return true;
        for (const llvm::PHINode &phi : to_bb->phis()) {
            const llvm::Value *inc = phi.getIncomingValueForBlock(from_bb);
            if (phi.getType()->isPointerTy()) {
                ptrs_[&phi] = resolve_ptr(inc);
                continue;
            }
            auto it = phi_vars_.find(&phi);
            if (it == phi_vars_.end()) continue;
            nir_def *val = get_value(inc, err);
            if (!val) return false;
            nir_store_var(&b_, it->second, val, (1u << val->num_components) - 1u);
        }
        return true;
    }

    bool translate_region(llvm::BasicBlock *bb, llvm::BasicBlock *stop_bb, llvm::BasicBlock *loop_header,
                          llvm::BasicBlock *loop_exit, std::string &err) {
        while (bb && bb != stop_bb) {
            /* If entering a new natural loop (not the one we're already inside), emit nir_push_loop */
            if (bb != loop_header && li_.isLoopHeader(bb)) {
                llvm::Loop *loop = li_.getLoopFor(bb);
                llvm::BasicBlock *exit_bb = loop ? loop->getExitBlock() : nullptr;
                if (!exit_bb && loop) {
                    llvm::SmallVector<llvm::BasicBlock *, 4> exits;
                    loop->getExitBlocks(exits);
                    if (!exits.empty()) exit_bb = exits[0];
                }
                nir_push_loop(&b_);
                if (!translate_region(bb, exit_bb, bb, exit_bb, err)) return false;
                nir_pop_loop(&b_, nullptr);
                bb = exit_bb;
                continue;
            }

            if (!translate_block(*bb, err)) return false;

            const llvm::Instruction *term = bb->getTerminator();
            if (!term || llvm::isa<llvm::ReturnInst>(term) || llvm::isa<llvm::UnreachableInst>(term)) {
                return true;
            }

            llvm::BasicBlock *uncond_dst = nullptr;
            llvm::Value *br_cond = nullptr;
            llvm::BasicBlock *t_bb = nullptr;
            llvm::BasicBlock *f_bb = nullptr;
#if LLVM_VERSION_MAJOR >= 23
            if (const auto *ubr = llvm::dyn_cast<llvm::UncondBrInst>(term)) {
                uncond_dst = ubr->getSuccessor();
            } else if (const auto *cbr = llvm::dyn_cast<llvm::CondBrInst>(term)) {
                br_cond = cbr->getCondition();
                t_bb = cbr->getSuccessor(0);
                f_bb = cbr->getSuccessor(1);
            }
#else
            if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term)) {
                if (br->isUnconditional()) {
                    uncond_dst = br->getSuccessor(0);
                } else {
                    br_cond = br->getCondition();
                    t_bb = br->getSuccessor(0);
                    f_bb = br->getSuccessor(1);
                }
            }
#endif

            if (uncond_dst) {
                if (!emit_phi_copies(bb, uncond_dst, err)) return false;
                if (loop_header && uncond_dst == loop_header) {
                    nir_jump(&b_, nir_jump_continue);
                    return true;
                }
                if (loop_exit && uncond_dst == loop_exit) {
                    nir_jump(&b_, nir_jump_break);
                    return true;
                }
                bb = uncond_dst;
                continue;
            }

            if (br_cond && t_bb && f_bb) {
                nir_def *cond = get_value(br_cond, err);
                if (!cond) return false;
                if (cond->bit_size != 1) cond = nir_i2b(&b_, cond);

                /* Find immediate post-dominator merge point inside this region */
                llvm::BasicBlock *merge = nullptr;
                if (const auto *node = pdt_.getNode(bb)) {
                    if (const auto *idom = node->getIDom()) {
                        merge = idom->getBlock();
                    }
                }
                if (!merge) merge = stop_bb;

                auto emit_edge_or_region = [&](llvm::BasicBlock *succ) -> bool {
                    if (!emit_phi_copies(bb, succ, err)) return false;
                    if (loop_header && succ == loop_header) {
                        nir_jump(&b_, nir_jump_continue);
                        return true;
                    }
                    if (loop_exit && succ == loop_exit) {
                        nir_jump(&b_, nir_jump_break);
                        return true;
                    }
                    if (succ == merge || succ == stop_bb) {
                        return true;
                    }
                    return translate_region(succ, merge, loop_header, loop_exit, err);
                };

                nir_push_if(&b_, cond);
                if (!emit_edge_or_region(t_bb)) return false;
                nir_push_else(&b_, nullptr);
                if (!emit_edge_or_region(f_bb)) return false;
                nir_pop_if(&b_, nullptr);

                if (merge == loop_exit) {
                    return true;
                }
                bb = merge;
                continue;
            }

            err = std::string("Unsupported CFG terminator: ") + term->getOpcodeName();
            return false;
        }
        return true;
    }

    /* NIR ALU vectors here top out at 4 components and the helpers above clamp wider LLVM
     * vectors to 4; translating one would silently drop lanes, so refuse it instead. */
    static bool too_wide(const llvm::Type *ty) {
        const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty);
        return vt && vt->getNumElements() > 4u;
    }

    bool translate_block(llvm::BasicBlock &bb, std::string &err) {
        for (llvm::Instruction &inst : bb) {
            bool wide = too_wide(inst.getType());
            for (const llvm::Use &op : inst.operands())
                wide = wide || too_wide(op->getType());
            if (wide) {
                err = "Vectors wider than 4 components are not supported (in '" +
                      std::string(inst.getOpcodeName()) + "')";
                return false;
            }
            if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
                if (phi->getType()->isPointerTy()) continue;
                auto it = phi_vars_.find(phi);
                if (it != phi_vars_.end()) {
                    values_[phi] = nir_load_var(&b_, it->second);
                }
                continue;
            }
            if (llvm::isa<llvm::UnreachableInst>(&inst)) {
                continue;
            }
            if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
                nir_def *lhs = get_value(bo->getOperand(0), err);
                nir_def *rhs = get_value(bo->getOperand(1), err);
                if (!lhs || !rhs) return false;
                switch (bo->getOpcode()) {
                case llvm::Instruction::FAdd:
                    values_[&inst] = nir_fadd(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::FSub:
                    values_[&inst] = nir_fsub(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::FMul:
                    values_[&inst] = nir_fmul(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::FDiv:
                    values_[&inst] = nir_fdiv(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::FRem:
                    values_[&inst] = nir_frem(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Add:
                    values_[&inst] = nir_iadd(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Sub:
                    values_[&inst] = nir_isub(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Mul:
                    values_[&inst] = nir_imul(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::UDiv:
                    values_[&inst] = nir_udiv(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::SDiv:
                    values_[&inst] = nir_idiv(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::URem:
                    values_[&inst] = nir_umod(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::SRem:
                    values_[&inst] = nir_irem(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::And:
                    values_[&inst] = nir_iand(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Or:
                    values_[&inst] = nir_ior(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Xor:
                    values_[&inst] = nir_ixor(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::Shl:
                    values_[&inst] = nir_ishl(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::LShr:
                    values_[&inst] = nir_ushr(&b_, lhs, rhs);
                    break;
                case llvm::Instruction::AShr:
                    values_[&inst] = nir_ishr(&b_, lhs, rhs);
                    break;
                default:
                    err = std::string("Unsupported binary opcode: ") + bo->getOpcodeName();
                    return false;
                }
            } else if (const auto *uo = llvm::dyn_cast<llvm::UnaryOperator>(&inst)) {
                nir_def *src = get_value(uo->getOperand(0), err);
                if (!src) return false;
                if (uo->getOpcode() == llvm::Instruction::FNeg) {
                    values_[&inst] = nir_fneg(&b_, src);
                } else {
                    err = std::string("Unsupported unary opcode: ") + uo->getOpcodeName();
                    return false;
                }
            } else if (const auto *fc = llvm::dyn_cast<llvm::FCmpInst>(&inst)) {
                nir_def *a = get_value(fc->getOperand(0), err);
                nir_def *b = get_value(fc->getOperand(1), err);
                if (!a || !b) return false;
                switch (fc->getPredicate()) {
                case llvm::CmpInst::FCMP_OEQ:
                case llvm::CmpInst::FCMP_UEQ:
                    values_[&inst] = nir_feq(&b_, a, b);
                    break;
                case llvm::CmpInst::FCMP_ONE:
                case llvm::CmpInst::FCMP_UNE:
                    values_[&inst] = nir_fneu(&b_, a, b);
                    break;
                case llvm::CmpInst::FCMP_OLT:
                case llvm::CmpInst::FCMP_ULT:
                    values_[&inst] = nir_flt(&b_, a, b);
                    break;
                case llvm::CmpInst::FCMP_OLE:
                case llvm::CmpInst::FCMP_ULE:
                    values_[&inst] = nir_fge(&b_, b, a);
                    break;
                case llvm::CmpInst::FCMP_OGT:
                case llvm::CmpInst::FCMP_UGT:
                    values_[&inst] = nir_flt(&b_, b, a);
                    break;
                case llvm::CmpInst::FCMP_OGE:
                case llvm::CmpInst::FCMP_UGE:
                    values_[&inst] = nir_fge(&b_, a, b);
                    break;
                default:
                    values_[&inst] = nir_imm_false(&b_);
                    break;
                }
            } else if (const auto *ic = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
                nir_def *a = get_value(ic->getOperand(0), err);
                nir_def *b = get_value(ic->getOperand(1), err);
                if (!a || !b) return false;
                switch (ic->getPredicate()) {
                case llvm::CmpInst::ICMP_EQ:
                    values_[&inst] = nir_ieq(&b_, a, b);
                    break;
                case llvm::CmpInst::ICMP_NE:
                    values_[&inst] = nir_ine(&b_, a, b);
                    break;
                case llvm::CmpInst::ICMP_SLT:
                    values_[&inst] = nir_ilt(&b_, a, b);
                    break;
                case llvm::CmpInst::ICMP_SLE:
                    values_[&inst] = nir_ige(&b_, b, a);
                    break;
                case llvm::CmpInst::ICMP_SGT:
                    values_[&inst] = nir_ilt(&b_, b, a);
                    break;
                case llvm::CmpInst::ICMP_SGE:
                    values_[&inst] = nir_ige(&b_, a, b);
                    break;
                case llvm::CmpInst::ICMP_ULT:
                    values_[&inst] = nir_ult(&b_, a, b);
                    break;
                case llvm::CmpInst::ICMP_ULE:
                    values_[&inst] = nir_uge(&b_, b, a);
                    break;
                case llvm::CmpInst::ICMP_UGT:
                    values_[&inst] = nir_ult(&b_, b, a);
                    break;
                case llvm::CmpInst::ICMP_UGE:
                    values_[&inst] = nir_uge(&b_, a, b);
                    break;
                default:
                    values_[&inst] = nir_imm_false(&b_);
                    break;
                }
            } else if (const auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
                nir_def *c = get_value(sel->getCondition(), err);
                nir_def *t = get_value(sel->getTrueValue(), err);
                nir_def *f = get_value(sel->getFalseValue(), err);
                if (!c || !t || !f) return false;
                values_[&inst] = nir_bcsel(&b_, c, t, f);
            } else if (const auto *ee = llvm::dyn_cast<llvm::ExtractElementInst>(&inst)) {
                nir_def *vec = get_value(ee->getVectorOperand(), err);
                const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(ee->getIndexOperand());
                if (!vec || !ci) {
                    err = "Dynamic extractelement index not yet lowered";
                    return false;
                }
                if (ci->getZExtValue() >= vec->num_components) {
                    err = "extractelement index out of range";
                    return false;
                }
                values_[&inst] = nir_channel(&b_, vec, static_cast<unsigned>(ci->getZExtValue()));
            } else if (const auto *ie = llvm::dyn_cast<llvm::InsertElementInst>(&inst)) {
                const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(ie->getOperand(2));
                nir_def *val = get_value(ie->getOperand(1), err);
                if (!val) return false;
                if (!ci) {
                    err = "Dynamic insertelement index not yet lowered";
                    return false;
                }
                unsigned n = llvm_num_components(ie->getType());
                if (ci->getZExtValue() >= n) {
                    err = "insertelement index out of range";
                    return false;
                }
                unsigned idx = static_cast<unsigned>(ci->getZExtValue());
                nir_def *base = llvm::isa<llvm::UndefValue>(ie->getOperand(0))
                                    ? nir_imm_zero(&b_, n, val->bit_size)
                                    : get_value(ie->getOperand(0), err);
                if (!base) return false;
                nir_def *ch[4]{};
                for (unsigned k = 0; k < n; ++k) {
                    ch[k] = (k == idx) ? val : nir_channel(&b_, base, k);
                }
                values_[&inst] = nir_vec(&b_, ch, n);
            } else if (const auto *sv = llvm::dyn_cast<llvm::ShuffleVectorInst>(&inst)) {
                nir_def *v0 = get_value(sv->getOperand(0), err);
                nir_def *v1 =
                    llvm::isa<llvm::UndefValue>(sv->getOperand(1)) ? v0 : get_value(sv->getOperand(1), err);
                if (!v0 || !v1) return false;
                unsigned n0 = v0->num_components;
                auto mask = sv->getShuffleMask();
                unsigned out_n = std::min<unsigned>(static_cast<unsigned>(mask.size()), 4u);
                nir_def *ch[4]{};
                for (unsigned k = 0; k < out_n; ++k) {
                    int m = mask[k];
                    if (m < 0) {
                        ch[k] = nir_imm_zero(&b_, 1, v0->bit_size);
                    } else if (static_cast<unsigned>(m) < n0) {
                        ch[k] = nir_channel(&b_, v0, static_cast<unsigned>(m));
                    } else {
                        ch[k] = nir_channel(&b_, v1, static_cast<unsigned>(m) - n0);
                    }
                }
                values_[&inst] = nir_vec(&b_, ch, out_n);
            } else if (const auto *iv = llvm::dyn_cast<llvm::InsertValueInst>(&inst)) {
                auto *st = llvm::dyn_cast<llvm::StructType>(iv->getType());
                if (!st || iv->getNumIndices() != 1) {
                    err = "Nested insertvalue not supported";
                    return false;
                }
                std::vector<nir_def *> fields(st->getNumElements(), nullptr);
                if (auto it = structs_.find(iv->getAggregateOperand()); it != structs_.end()) {
                    fields = it->second;
                }
                nir_def *elem = get_value(iv->getInsertedValueOperand(), err);
                if (!elem) return false;
                fields[iv->getIndices()[0]] = elem;
                structs_[&inst] = std::move(fields);
            } else if (const auto *ev = llvm::dyn_cast<llvm::ExtractValueInst>(&inst)) {
                auto it = structs_.find(ev->getAggregateOperand());
                if (it == structs_.end() || ev->getNumIndices() != 1) {
                    err = "extractvalue on untracked struct";
                    return false;
                }
                values_[&inst] = it->second[ev->getIndices()[0]];
            } else if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&inst)) {
                if (cast->getType()->isPointerTy()) {
                    ptrs_[&inst] = resolve_ptr(cast->getOperand(0));
                } else {
                    nir_def *src = get_value(cast->getOperand(0), err);
                    if (!src) return false;
                    unsigned dst_bits = llvm_scalar_bits(cast->getType());
                    switch (cast->getOpcode()) {
                    case llvm::Instruction::SIToFP:
                        values_[&inst] = nir_i2fN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::UIToFP:
                        values_[&inst] = nir_u2fN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::FPToSI:
                        values_[&inst] = nir_f2iN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::FPToUI:
                        values_[&inst] = nir_f2uN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::FPExt:
                        values_[&inst] = nir_f2fN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::FPTrunc:
                        values_[&inst] = nir_f2fN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::SExt:
                        values_[&inst] = nir_i2iN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::ZExt:
                        values_[&inst] = nir_u2uN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::Trunc:
                        values_[&inst] = nir_u2uN(&b_, src, dst_bits);
                        break;
                    case llvm::Instruction::BitCast:
                        values_[&inst] = src;
                        break;
                    default:
                        values_[&inst] = src;
                        break;
                    }
                }
            } else if (const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
                PtrBinding base = resolve_ptr(gep->getPointerOperand());
                if (base.kind == PtrBinding::Kind::Invalid) {
                    err = "GEP on untracked pointer base";
                    return false;
                }
                nir_def *off = base.byte_offset ? base.byte_offset : nir_imm_int(&b_, 0);
                llvm::Type *cur_ty = gep->getSourceElementType();
                for (unsigned idx_i = 0; idx_i < gep->getNumIndices(); ++idx_i) {
                    const llvm::Value *idx_val = gep->getOperand(1 + idx_i);
                    if (idx_i == 0) {
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idx_val)) {
                            int64_t delta = ci->getSExtValue() * static_cast<int64_t>(stride);
                            base.const_byte_offset += delta;
                            off = nir_iadd_imm(&b_, off, static_cast<uint32_t>(delta));
                        } else {
                            base.has_const_offset = false;
                            nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                            off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                        }
                    } else if (auto *st = llvm::dyn_cast<llvm::StructType>(cur_ty)) {
                        const auto *ci = llvm::cast<llvm::ConstantInt>(idx_val);
                        unsigned field = static_cast<unsigned>(ci->getZExtValue());
                        uint64_t f_off = dl_.getStructLayout(st)->getElementOffset(field);
                        base.const_byte_offset += static_cast<int64_t>(f_off);
                        off = nir_iadd_imm(&b_, off, static_cast<uint32_t>(f_off));
                        cur_ty = st->getElementType(field);
                    } else if (auto *at = llvm::dyn_cast<llvm::ArrayType>(cur_ty)) {
                        cur_ty = at->getElementType();
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idx_val)) {
                            int64_t delta = ci->getSExtValue() * static_cast<int64_t>(stride);
                            base.const_byte_offset += delta;
                            off = nir_iadd_imm(&b_, off, static_cast<uint32_t>(delta));
                        } else {
                            base.has_const_offset = false;
                            nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                            off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                        }
                    } else if (auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(cur_ty)) {
                        cur_ty = vt->getElementType();
                        uint64_t stride = dl_.getTypeAllocSize(cur_ty);
                        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idx_val)) {
                            int64_t delta = ci->getSExtValue() * static_cast<int64_t>(stride);
                            base.const_byte_offset += delta;
                            off = nir_iadd_imm(&b_, off, static_cast<uint32_t>(delta));
                        } else {
                            base.has_const_offset = false;
                            nir_def *idx_d = nir_u2u32(&b_, get_value(idx_val, err));
                            off = nir_iadd(&b_, off, nir_imul_imm(&b_, idx_d, static_cast<uint32_t>(stride)));
                        }
                    }
                }
                base.byte_offset = off;
                ptrs_[&inst] = base;
            } else if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
                nir_variable *lv =
                    nir_local_variable_create(nir_shader_get_entrypoint(shader_),
                                              llvm_type_to_glsl(alloca->getAllocatedType()), "local");
                PtrBinding pb;
                pb.kind = PtrBinding::Kind::LocalAlloca;
                pb.local_var = lv;
                ptrs_[&inst] = pb;
            } else if (const auto *li = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
                PtrBinding pb = resolve_ptr(li->getPointerOperand());
                unsigned nc = llvm_num_components(li->getType());
                unsigned bits = llvm_scalar_bits(li->getType());
                if (pb.kind == PtrBinding::Kind::LocalAlloca && pb.local_var) {
                    values_[&inst] = nir_load_var(&b_, pb.local_var);
                } else if (pb.kind == PtrBinding::Kind::ConstantUbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    values_[&inst] = nir_load_ubo(&b_, nc, bits, nir_imm_int(&b_, pb.slot), off,
                                                  .align_mul = 4, .align_offset = 0, .range = ~0u);
                } else if (pb.kind == PtrBinding::Kind::DeviceSsbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    values_[&inst] = nir_load_ssbo(&b_, nc, bits, nir_imm_int(&b_, pb.slot), off,
                                                   .align_mul = 4, .align_offset = 0);
                } else if (pb.kind == PtrBinding::Kind::ConstGlobal) {
                    nir_def *loaded = load_from_const_global(pb, li->getType(), err);
                    if (!loaded) return false;
                    values_[&inst] = loaded;
                } else {
                    err = "Load from untracked pointer binding";
                    return false;
                }
            } else if (const auto *si = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                PtrBinding pb = resolve_ptr(si->getPointerOperand());
                nir_def *val = get_value(si->getValueOperand(), err);
                if (!val) return false;
                if (pb.kind == PtrBinding::Kind::LocalAlloca && pb.local_var) {
                    nir_store_var(&b_, pb.local_var, val, (1u << val->num_components) - 1u);
                } else if (pb.kind == PtrBinding::Kind::DeviceSsbo) {
                    nir_def *off = pb.byte_offset ? pb.byte_offset : nir_imm_int(&b_, 0);
                    nir_store_ssbo(&b_, val, nir_imm_int(&b_, pb.slot), off,
                                   .write_mask = (1u << val->num_components) - 1u, .align_mul = 4,
                                   .align_offset = 0);
                } else {
                    err = "Store to read-only or untracked pointer binding";
                    return false;
                }
            } else if (const auto *ci = llvm::dyn_cast<llvm::CallInst>(&inst)) {
                if (!translate_air_call(*ci, err)) return false;
            } else if (const auto *ri = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
                if (!emit_return_outputs(*ri, err)) return false;
            } else if (const auto *fr = llvm::dyn_cast<llvm::FreezeInst>(&inst)) {
                nir_def *v = get_value(fr->getOperand(0), err);
                if (!v) return false;
                values_[&inst] = v;
#if LLVM_VERSION_MAJOR >= 23
            } else if (llvm::isa<llvm::UncondBrInst>(&inst) || llvm::isa<llvm::CondBrInst>(&inst)) {
#else
            } else if (llvm::isa<llvm::BranchInst>(&inst)) {
#endif
                /* Handled by structured CFG walker translate_region() */
                continue;
            } else {
                err = std::string("Unsupported LLVM instruction: ") + inst.getOpcodeName();
                return false;
            }
        }
        return true;
    }
};

} // namespace

Air2V3DStatus translate_air_to_nir(const AirEntryPoint &entry, const Air2V3DCompileOptions &opts,
                                   const nir_shader_compiler_options *nir_opts, TranslatedNir &out,
                                   std::string &error_out) {
    AirToNirTranslator translator(entry, opts, nir_opts);
    return translator.run(out, error_out);
}

} // namespace air2v3d
