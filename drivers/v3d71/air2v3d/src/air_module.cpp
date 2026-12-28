#include "air_module.hpp"

#include <llvm/AsmParser/Parser.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Type.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/LoopUnrollPass.h>
#include <llvm/Transforms/Scalar/SCCP.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace air2v3d {

namespace {

std::string md_string(const llvm::Metadata *md) {
    if (const auto *s = llvm::dyn_cast_or_null<llvm::MDString>(md)) {
        return s->getString().str();
    }
    return {};
}

int64_t md_int(const llvm::Metadata *md, int64_t fallback = -1) {
    if (const auto *cam = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(md)) {
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(cam->getValue())) {
            return ci->getSExtValue();
        }
    }
    return fallback;
}

uint32_t type_component_count(const llvm::Type *ty) {
    if (!ty) return 4;
    if (const auto *vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        return vt->getNumElements();
    }
    if (ty->isFloatingPointTy() || ty->isIntegerTy()) {
        return 1;
    }
    return 4;
}

uint16_t read_u16(const uint8_t *p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

uint32_t read_u32(const uint8_t *p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t read_u64(const uint8_t *p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

/* Parse Apple .metallib ("MTLB") function table and locate the bitcode slice for requested_name
 * (or the first function if requested_name is null/empty). */
bool extract_metallib_bitcode(const uint8_t *data, size_t size, const char *requested_name,
                              const uint8_t *&out_ptr, size_t &out_len) {
    if (size < 88 || std::memcmp(data, "MTLB", 4) != 0) {
        return false;
    }

    const uint64_t fn_off = read_u64(data + 0x18);
    const uint64_t fn_sz = read_u64(data + 0x20);
    const uint64_t bc_sec_off = read_u64(data + 0x48);
    const uint64_t bc_sec_sz = read_u64(data + 0x50);

    if (fn_off + 4 <= size && fn_off + fn_sz <= size && bc_sec_off + bc_sec_sz <= size) {
        uint32_t count = read_u32(data + fn_off);
        uint64_t pos = fn_off + 4;
        uint64_t end = std::min<uint64_t>(size, fn_off + 4 + fn_sz);

        const uint8_t *first_ptr = nullptr;
        size_t first_len = 0;

        for (uint32_t i = 0; i < count && pos + 4 <= end; ++i) {
            uint32_t entry_sz = read_u32(data + pos);
            if (entry_sz < 4 || pos + entry_sz > end) break;
            uint64_t p = pos + 4;
            uint64_t e_end = pos + entry_sz;

            std::string name;
            uint64_t bc_off = 0;
            uint64_t bc_sz = 0;
            bool has_off = false;

            while (p + 4 <= e_end) {
                if (std::memcmp(data + p, "ENDT", 4) == 0) break;
                if (p + 6 > e_end) break;
                uint16_t tlen = read_u16(data + p + 4);
                if (p + 6 + tlen > e_end) break;
                const uint8_t *val = data + p + 6;
                if (std::memcmp(data + p, "NAME", 4) == 0 && tlen > 0) {
                    size_t slen = tlen;
                    while (slen > 0 && val[slen - 1] == '\0')
                        --slen;
                    name.assign(reinterpret_cast<const char *>(val), slen);
                } else if (std::memcmp(data + p, "OFFT", 4) == 0 && tlen >= 24) {
                    bc_off = read_u64(val + 16);
                    has_off = true;
                } else if (std::memcmp(data + p, "MDSZ", 4) == 0 && tlen >= 8) {
                    bc_sz = read_u64(val);
                }
                p += 6 + tlen;
            }

            if (has_off && bc_sz > 0 && bc_sec_off + bc_off + bc_sz <= size) {
                const uint8_t *slice = data + bc_sec_off + bc_off;
                if (!first_ptr) {
                    first_ptr = slice;
                    first_len = static_cast<size_t>(bc_sz);
                }
                if (requested_name && requested_name[0] != '\0' && name == requested_name) {
                    out_ptr = slice;
                    out_len = static_cast<size_t>(bc_sz);
                    return true;
                }
            }
            pos = e_end;
        }

        if (first_ptr && (!requested_name || requested_name[0] == '\0')) {
            out_ptr = first_ptr;
            out_len = first_len;
            return true;
        }
    }

    /* Fallback scanner for non-standard MTLB layouts */
    for (size_t i = 16; i + 8 <= size; i += 4) {
        if (data[i] == 0xDE && data[i + 1] == 0xC0 && data[i + 2] == 0x17 && data[i + 3] == 0x0B) {
            uint32_t bc_off = read_u32(data + i + 8);
            uint32_t bc_sz = read_u32(data + i + 12);
            if (bc_off >= 20 && i + bc_off + bc_sz <= size && bc_sz > 0) {
                out_ptr = data + i;
                out_len = bc_off + bc_sz;
                return true;
            }
        }
    }
    return false;
}

void parse_param_node(const llvm::MDNode *node, const llvm::Function *fn, AirEntryPoint &entry) {
    if (!node || node->getNumOperands() < 2) return;

    int64_t argno = md_int(node->getOperand(0));
    if (argno < 0 || static_cast<size_t>(argno) >= fn->arg_size()) return;

    unsigned idx = 1;
    std::string kind = md_string(node->getOperand(idx));
    if (kind == "air.function_constant" && node->getNumOperands() >= 4) {
        idx = 3;
        kind = md_string(node->getOperand(idx));
    }

    AirParamBinding param;
    param.arg_index = static_cast<uint32_t>(argno);
    param.components = type_component_count(fn->getArg(param.arg_index)->getType());

    unsigned kv_start = idx + 1;
    if (kv_start < node->getNumOperands()) {
        int64_t pos_idx = md_int(node->getOperand(kv_start));
        if (pos_idx >= 0) {
            param.metal_index = static_cast<uint32_t>(pos_idx);
            param.location = static_cast<uint32_t>(pos_idx);
            kv_start++;
        }
    }

    for (unsigned i = kv_start; i < node->getNumOperands(); ++i) {
        std::string key = md_string(node->getOperand(i));
        if (key == "air.location_index" && i + 1 < node->getNumOperands()) {
            int64_t loc = md_int(node->getOperand(++i));
            if (loc >= 0) {
                param.location = static_cast<uint32_t>(loc);
                param.metal_index = static_cast<uint32_t>(loc);
            }
        } else if (key == "air.arg_name" && i + 1 < node->getNumOperands()) {
            param.name = md_string(node->getOperand(++i));
        }
    }

    if (param.name.empty()) {
        param.name = fn->getArg(param.arg_index)->getName().str();
    }

    if (kind == "air.buffer") {
        unsigned addrspace = 0;
        if (const auto *pt = llvm::dyn_cast<llvm::PointerType>(fn->getArg(param.arg_index)->getType())) {
            addrspace = pt->getAddressSpace();
        }
        param.semantic = (addrspace == 2) ? ArgSemantic::BufferConstant : ArgSemantic::BufferDevice;
    } else if (kind == "air.texture") {
        param.semantic = ArgSemantic::Texture2D;
    } else if (kind == "air.sampler") {
        param.semantic = ArgSemantic::Sampler;
    } else if (kind == "air.vertex_input" || kind == "air.fragment_input") {
        param.semantic = ArgSemantic::StageIn;
    } else if (kind == "air.vertex_id") {
        param.semantic = ArgSemantic::VertexId;
    } else if (kind == "air.instance_id") {
        param.semantic = ArgSemantic::InstanceId;
    } else if (kind == "air.position") {
        param.semantic = ArgSemantic::Position;
    } else if (kind == "air.front_facing") {
        param.semantic = ArgSemantic::FrontFacing;
    } else if (kind == "air.sample_id") {
        param.semantic = ArgSemantic::SampleId;
    } else if (kind == "air.thread_position_in_grid") {
        param.semantic = ArgSemantic::ThreadPosInGrid;
    } else if (kind == "air.thread_position_in_threadgroup") {
        param.semantic = ArgSemantic::ThreadPosInThreadgroup;
    } else if (kind == "air.threadgroup_position_in_grid") {
        param.semantic = ArgSemantic::ThreadgroupPosInGrid;
    } else if (kind == "air.thread_index_in_threadgroup") {
        param.semantic = ArgSemantic::ThreadIndexInThreadgroup;
    }

    entry.params.push_back(std::move(param));
}

void parse_output_node(const llvm::MDNode *node, uint32_t ordinal, AirEntryPoint &entry) {
    if (!node || node->getNumOperands() < 1) return;

    unsigned idx = 0;
    std::string kind = md_string(node->getOperand(idx));
    if (kind == "air.function_constant" && node->getNumOperands() >= 3) {
        idx = 2;
        kind = md_string(node->getOperand(idx));
    }

    AirOutputBinding out;
    out.index = ordinal;
    out.location = ordinal;

    if (kind == "air.position") {
        out.is_position = true;
        out.name = "position";
        out.components = 4;
    } else if (kind == "air.point_size") {
        out.is_point_size = true;
        out.name = "point_size";
        out.components = 1;
    } else if (kind == "air.render_target") {
        out.is_render_target = true;
        int64_t rt = (idx + 1 < node->getNumOperands()) ? md_int(node->getOperand(idx + 1), 0) : 0;
        out.index = static_cast<uint32_t>(rt >= 0 ? rt : 0);
        out.location = out.index;
        out.name = "color" + std::to_string(out.index);
        out.components = 4;
    } else if (kind == "air.depth") {
        out.is_depth = true;
        out.name = "depth";
        out.components = 1;
    } else {
        for (unsigned i = idx + 1; i < node->getNumOperands(); ++i) {
            std::string key = md_string(node->getOperand(i));
            if (key == "air.location_index" && i + 1 < node->getNumOperands()) {
                int64_t loc = md_int(node->getOperand(++i));
                if (loc >= 0) out.location = static_cast<uint32_t>(loc);
            } else if (key == "air.arg_name" && i + 1 < node->getNumOperands()) {
                out.name = md_string(node->getOperand(++i));
            }
        }
        if (out.name.empty()) {
            out.name = "varying" + std::to_string(out.location);
        }
    }

    entry.outputs.push_back(std::move(out));
}

void collect_stage_entries(const llvm::Module &mod, const char *md_name, Air2V3DStage stage,
                           std::vector<AirEntryPoint> &entries) {
    const llvm::NamedMDNode *nmd = mod.getNamedMetadata(md_name);
    if (!nmd) return;

    for (const llvm::MDNode *fn_md : nmd->operands()) {
        if (!fn_md || fn_md->getNumOperands() < 1) continue;
        const auto *vam = llvm::dyn_cast_or_null<llvm::ValueAsMetadata>(fn_md->getOperand(0));
        auto *fn = vam ? llvm::dyn_cast_or_null<llvm::Function>(vam->getValue()) : nullptr;
        if (!fn || fn->isDeclaration()) continue;

        AirEntryPoint entry;
        entry.stage = stage;
        entry.function = fn;
        entry.name = fn->getName().str();

        if (fn_md->getNumOperands() >= 2) {
            if (const auto *outs = llvm::dyn_cast_or_null<llvm::MDNode>(fn_md->getOperand(1))) {
                for (unsigned i = 0; i < outs->getNumOperands(); ++i) {
                    parse_output_node(llvm::dyn_cast_or_null<llvm::MDNode>(outs->getOperand(i)), i, entry);
                }
            }
        }
        if (fn_md->getNumOperands() >= 3) {
            if (const auto *ins = llvm::dyn_cast_or_null<llvm::MDNode>(fn_md->getOperand(2))) {
                for (unsigned i = 0; i < ins->getNumOperands(); ++i) {
                    parse_param_node(llvm::dyn_cast_or_null<llvm::MDNode>(ins->getOperand(i)), fn, entry);
                }
            }
        }

        entries.push_back(std::move(entry));
    }
}

bool parse_fc_index(llvm::StringRef name, uint32_t &out_idx) {
    size_t pos = name.find(".MTL_FC_INIT_");
    if (pos == llvm::StringRef::npos) return false;
    pos += 13;
    if (pos >= name.size() || name[pos] < '0' || name[pos] > '9') return false;
    uint32_t val = 0;
    while (pos < name.size() && name[pos] >= '0' && name[pos] <= '9') {
        val = val * 10u + static_cast<uint32_t>(name[pos] - '0');
        ++pos;
    }
    out_idx = val;
    return true;
}

llvm::Constant *make_fc_constant(llvm::Type *ty, const Air2V3DFunctionConstant *fc) {
    if (!fc || !fc->data || fc->size == 0) {
        return llvm::Constant::getNullValue(ty);
    }
    if (ty->isIntegerTy()) {
        uint64_t raw = 0;
        std::memcpy(&raw, fc->data, std::min<size_t>(fc->size, sizeof(raw)));
        return llvm::ConstantInt::get(ty, raw);
    }
    if (ty->isFloatTy() && fc->size >= 4) {
        float fv = 0.0f;
        std::memcpy(&fv, fc->data, 4);
        return llvm::ConstantFP::get(ty, fv);
    }
    if (ty->isHalfTy() && fc->size >= 2) {
        uint16_t hv = 0;
        std::memcpy(&hv, fc->data, 2);
        return llvm::ConstantFP::get(ty->getContext(),
                                     llvm::APFloat(llvm::APFloat::IEEEhalf(), llvm::APInt(16, hv)));
    }
    return llvm::Constant::getNullValue(ty);
}

void run_function_cleanup(llvm::Module &mod, llvm::Function &fn) {
    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;

    llvm::PassBuilder pb;
    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    llvm::FunctionPassManager fpm;
    fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
    fpm.addPass(llvm::SCCPPass());
    fpm.addPass(llvm::InstCombinePass());
    fpm.addPass(llvm::SimplifyCFGPass());
    fpm.addPass(llvm::LoopUnrollPass(llvm::LoopUnrollOptions(3, false, false)));
    fpm.addPass(llvm::SCCPPass());
    fpm.addPass(llvm::InstCombinePass());
    fpm.addPass(llvm::SimplifyCFGPass());
    fpm.addPass(llvm::ADCEPass());
    fpm.run(fn, fam);
    (void)mod;
}

} // namespace

Air2V3DStatus parse_air_module(const void *bytes, size_t size, const char *requested_name,
                               ParsedAirModule &out, std::string &error_out) {
    if (!bytes || size < 4) {
        error_out = "Input AIR buffer is empty or truncated";
        return AIR2V3D_ERR_INVALID_ARG;
    }

    const auto *raw = static_cast<const uint8_t *>(bytes);
    const uint8_t *payload = raw;
    size_t payload_len = size;

    extract_metallib_bitcode(raw, size, requested_name, payload, payload_len);

    out.llvm_ctx = std::make_unique<llvm::LLVMContext>();
    llvm::StringRef ref(reinterpret_cast<const char *>(payload), payload_len);
    auto mem_buf = llvm::MemoryBuffer::getMemBuffer(ref, "air_input", /*RequiresNullTerminator=*/false);

    const bool is_bitcode = (payload_len >= 4 && payload[0] == 'B' && payload[1] == 'C' &&
                             payload[2] == 0xC0 && payload[3] == 0xDE) ||
                            (payload_len >= 4 && payload[0] == 0xDE && payload[1] == 0xC0 &&
                             payload[2] == 0x17 && payload[3] == 0x0B);

    if (is_bitcode) {
        auto parsed = llvm::parseBitcodeFile(mem_buf->getMemBufferRef(), *out.llvm_ctx);
        if (!parsed) {
            error_out = "LLVM bitcode parse failed: " + llvm::toString(parsed.takeError());
            return AIR2V3D_ERR_PARSE_FAILED;
        }
        out.module = std::move(*parsed);
    } else {
        llvm::SMDiagnostic diag;
        auto nt_buf = llvm::MemoryBuffer::getMemBufferCopy(ref, "air_input.ll");
        out.module = llvm::parseAssembly(nt_buf->getMemBufferRef(), diag, *out.llvm_ctx);
        if (!out.module) {
            error_out = "LLVM IR assembly parse failed at line " + std::to_string(diag.getLineNo()) + ": " +
                        diag.getMessage().str();
            return AIR2V3D_ERR_PARSE_FAILED;
        }
    }

    collect_stage_entries(*out.module, "air.vertex", AIR2V3D_STAGE_VERTEX, out.entries);
    collect_stage_entries(*out.module, "air.fragment", AIR2V3D_STAGE_FRAGMENT, out.entries);
    collect_stage_entries(*out.module, "air.kernel", AIR2V3D_STAGE_COMPUTE, out.entries);

    if (out.entries.empty()) {
        for (llvm::Function &fn : *out.module) {
            if (fn.isDeclaration()) continue;
            if (fn.getSection() == "air.static_init") continue;
            AirEntryPoint entry;
            entry.stage = AIR2V3D_STAGE_FRAGMENT;
            entry.function = &fn;
            entry.name = fn.getName().str();
            out.entries.push_back(std::move(entry));
        }
    }

    return AIR2V3D_OK;
}

void specialize_air_module(llvm::Module &mod, llvm::Function &entry_fn, const Air2V3DCompileOptions &opts) {
    /* 1. Build lookup map of user-supplied Metal function constants */
    std::unordered_map<uint32_t, const Air2V3DFunctionConstant *> fc_map;
    if (opts.function_constants) {
        for (uint32_t i = 0; i < opts.function_constant_count; ++i) {
            fc_map[opts.function_constants[i].index] = &opts.function_constants[i];
        }
    }

    /* 2. Specialize all air.fc_init globals (MTL_FC_INIT_<idx>_*) */
    for (llvm::GlobalVariable &gv : mod.globals()) {
        uint32_t fc_idx = 0;
        const bool is_fc = (gv.getSection() == "air.fc_init") || parse_fc_index(gv.getName(), fc_idx);
        if (is_fc) {
            const Air2V3DFunctionConstant *fc = nullptr;
            if (parse_fc_index(gv.getName(), fc_idx)) {
                auto it = fc_map.find(fc_idx);
                if (it != fc_map.end()) fc = it->second;
            }
            gv.setExternallyInitialized(false);
            gv.setConstant(true);
            gv.setInitializer(make_fc_constant(gv.getValueType(), fc));
        }
    }

    /* 3. Statically evaluate air.static_init constructors (_GLOBAL__sub_I_*) */
    for (llvm::Function &fn : mod) {
        if (fn.isDeclaration() || fn.getSection() != "air.static_init") continue;

        /* Replace air.normalize_function_constant_predicate.*(x) with zext(icmp ne x, 0) */
        std::vector<llvm::CallInst *> pred_calls;
        for (llvm::BasicBlock &bb : fn) {
            for (llvm::Instruction &inst : bb) {
                if (auto *ci = llvm::dyn_cast<llvm::CallInst>(&inst)) {
                    if (auto *callee = ci->getCalledFunction()) {
                        if (callee->getName().starts_with("air.normalize_function_constant_predicate")) {
                            pred_calls.push_back(ci);
                        }
                    }
                }
            }
        }
        for (llvm::CallInst *ci : pred_calls) {
            if (ci->arg_size() >= 1 && ci->getType()->isIntegerTy()) {
                llvm::Value *arg = ci->getArgOperand(0);
                llvm::Value *zero = llvm::Constant::getNullValue(arg->getType());
                llvm::IRBuilder<> irb(ci);
                llvm::Value *cmp = irb.CreateICmpNE(arg, zero);
                llvm::Value *ext = irb.CreateZExt(cmp, ci->getType());
                ci->replaceAllUsesWith(ext);
                ci->eraseFromParent();
            }
        }

        /* Fold loads of constant globals and optimize the constructor */
        run_function_cleanup(mod, fn);

        /* Propagate constant stores from air.static_init into internal addrspace(2) globals */
        for (llvm::BasicBlock &bb : fn) {
            for (llvm::Instruction &inst : bb) {
                if (auto *si = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
                    auto *gv =
                        llvm::dyn_cast<llvm::GlobalVariable>(si->getPointerOperand()->stripPointerCasts());
                    auto *val = llvm::dyn_cast<llvm::Constant>(si->getValueOperand());
                    if (gv && val && gv->getValueType() == val->getType()) {
                        gv->setExternallyInitialized(false);
                        gv->setConstant(true);
                        gv->setInitializer(val);
                    }
                }
            }
        }
    }

    /* 4. Any remaining internal addrspace(2) global initialized to undef (from unexecuted static_init)
     *    becomes zero-initialized constant so entry shader branches fold cleanly. */
    for (llvm::GlobalVariable &gv : mod.globals()) {
        if (gv.getAddressSpace() == 2 && gv.hasInitializer()) {
            if (llvm::isa<llvm::UndefValue>(gv.getInitializer())) {
                gv.setInitializer(llvm::Constant::getNullValue(gv.getValueType()));
                gv.setConstant(true);
            } else if (!gv.isConstant() && gv.hasLocalLinkage()) {
                gv.setConstant(true);
            }
        }
    }

    /* 5. Inline all internal helper functions called from entry_fn */
    bool changed = true;
    for (unsigned round = 0; changed && round < 16; ++round) {
        changed = false;
        std::vector<llvm::CallBase *> to_inline;
        for (llvm::BasicBlock &bb : entry_fn) {
            for (llvm::Instruction &inst : bb) {
                if (auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
                    llvm::Function *callee = cb->getCalledFunction();
                    if (callee && !callee->isDeclaration() && callee != &entry_fn) {
                        to_inline.push_back(cb);
                    }
                }
            }
        }
        for (llvm::CallBase *cb : to_inline) {
            llvm::InlineFunctionInfo ifi;
            if (llvm::InlineFunction(*cb, ifi).isSuccess()) {
                changed = true;
            }
        }
    }

    /* 6. Run LLVM simplification + dead branch elimination + small-loop unrolling on entry_fn */
    run_function_cleanup(mod, entry_fn);
}

const AirEntryPoint *select_entry_point(const ParsedAirModule &parsed, Air2V3DStage requested_stage,
                                        const char *requested_name) {
    for (const auto &e : parsed.entries) {
        if (requested_name && requested_name[0] != '\0' && e.name != requested_name) {
            continue;
        }
        if (requested_stage != AIR2V3D_STAGE_AUTO && e.stage != requested_stage) {
            continue;
        }
        return &e;
    }
    return nullptr;
}

} // namespace air2v3d
