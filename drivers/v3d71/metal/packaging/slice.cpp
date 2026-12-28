// The output is an intermediate. The build signs the finished universal bundle.
#include "slice.hpp"
#include <fstream>
#include <iostream>

int main(int argc, char **argv) try {
    if (argc != 3) throw std::runtime_error("expected arm64 input and arm64e output");
    std::ifstream input(argv[1], std::ios::binary | std::ios::ate);
    input.exceptions(std::ios::failbit | std::ios::badbit);
    std::vector<std::byte> bytes(input.tellg());
    input.seekg(0);
    input.read(reinterpret_cast<char *>(bytes.data()), bytes.size());
    malum::metal::prepare_slice(bytes);
    std::ofstream output(argv[2], std::ios::binary);
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    output.close();
} catch (const std::exception &e) {
    std::cerr << "Metal slice preparation failed: " << e.what() << '\n';
    return 1;
}
