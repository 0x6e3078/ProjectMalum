#include "air2v3d/air2v3d.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

void print_usage(const char *argv0) {
    std::cerr << "Usage: " << argv0 << " <input.air|input.ll|input.metallib> [options]\n"
              << "Options:\n"
              << "  --entry <name>      Select Metal entry point name\n"
              << "  --stage <vs|fs|cs>  Force shader stage (default: auto from !air.* metadata)\n"
              << "  --bgra              Enable BGRA8Unorm R/B channel swap\n"
              << "  --dump-nir          Print translated Mesa NIR before V3D lowering\n"
              << "  --disasm            Print Broadcom V3D 7.1.7 QPU disassembly\n"
              << "  --out-bin <path>    Write raw 64-bit QPU binary instructions\n";
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    std::string input_path = argv[1];
    std::string out_bin;
    Air2V3DCompileOptions opts = air2v3d_default_options();

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--entry" && i + 1 < argc) {
            opts.entry_name = argv[++i];
        } else if (arg == "--stage" && i + 1 < argc) {
            std::string st = argv[++i];
            if (st == "vs")
                opts.stage = AIR2V3D_STAGE_VERTEX;
            else if (st == "fs")
                opts.stage = AIR2V3D_STAGE_FRAGMENT;
            else if (st == "cs")
                opts.stage = AIR2V3D_STAGE_COMPUTE;
        } else if (arg == "--bgra") {
            opts.swap_color_rb = true;
        } else if (arg == "--dump-nir") {
            opts.emit_nir_text = true;
        } else if (arg == "--disasm") {
            opts.emit_disassembly = true;
        } else if (arg == "--out-bin" && i + 1 < argc) {
            out_bin = argv[++i];
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    std::ifstream ifs(input_path, std::ios::binary);
    if (!ifs) {
        std::cerr << "Error: cannot open " << input_path << "\n";
        return 1;
    }
    std::vector<char> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

    Air2V3DDeviceTarget target = air2v3d_default_pi5_target();
    Air2V3DContext *ctx = air2v3d_context_create(&target);
    if (!ctx) {
        std::cerr << "Error: failed to create V3D 7.1.7 compiler context\n";
        return 1;
    }

    Air2V3DProgram *prog = nullptr;
    char err[1024]{};
    Air2V3DStatus st = air2v3d_compile(ctx, bytes.data(), bytes.size(), &opts, &prog, err, sizeof(err));
    if (st != AIR2V3D_OK) {
        std::cerr << "Compile failed [" << air2v3d_status_string(st) << "]: " << err << "\n";
        air2v3d_context_destroy(ctx);
        return 2;
    }

    std::cout << "[air2v3d] Compiled '" << prog->entry_name << "' -> V3D 7.1.7 QPU: " << prog->qpu_inst_count
              << " insns (" << prog->qpu_code_bytes << " bytes), " << static_cast<unsigned>(prog->threads)
              << "x threads, " << prog->uniform_count << " uniforms, " << prog->tmu_count << " TMU ops, "
              << prog->binding_count << " bindings\n";

    if (prog->nir_text) {
        std::cout << "\n--- Mesa NIR ---\n" << prog->nir_text << "\n";
    }
    if (prog->disassembly) {
        std::cout << "\n" << prog->disassembly << "\n";
    }

    if (!out_bin.empty()) {
        std::ofstream ofs(out_bin, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(prog->qpu_code), prog->qpu_code_bytes);
        std::cout << "[air2v3d] Wrote " << prog->qpu_code_bytes << " bytes -> " << out_bin << "\n";
    }

    air2v3d_program_destroy(prog);
    air2v3d_context_destroy(ctx);
    return 0;
}
