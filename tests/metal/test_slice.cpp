#include "../../drivers/v3d71/metal/packaging/slice.hpp"
#include <array>
#include <cassert>
#include <iostream>

using namespace malum::metal;

template<class F> void rejects(F operation) {
    try {
        operation();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("invalid input accepted");
}

int main() {
    // The test segment lives above 4 GiB in memory but near the start of the file.
    // The low 32 bits also point to a legal file offset. A truncated read could
    // silently change unrelated bytes.
    std::array<std::byte, 96> file{};
    segment_command_64 data{};
    data.vmaddr = 0x100000020ull;
    data.fileoff = 64;
    data.filesize = 24;
    Starts starts{};
    starts.size = sizeof(starts);
    starts.segment_offset = data.vmaddr;
    starts.pointer_format = DYLD_CHAINED_PTR_64;
    starts.page_size = 16384;
    starts.page_count = 1;
    auto record = std::as_writable_bytes(std::span(&starts, 1));
    dyld_chained_ptr_64_bind symbol{};
    symbol.bind = 1;
    symbol.ordinal = 0x10203;
    symbol.addend = 16;
    symbol.next = 4;
    store(file, 64, symbol);
    dyld_chained_ptr_64_rebase address{};
    address.target = 0x123456789;
    address.high8 = 0xAB;
    store(file, 80, address);
    const auto original = file;

    starts.segment_offset = 32;
    rejects([&] { adapt_segment(file, data, record, 70000); });
    assert(file == original);
    starts.segment_offset = data.vmaddr;
    adapt_segment(file, data, record, 70000);
    assert(starts.pointer_format == DYLD_CHAINED_PTR_ARM64E_USERLAND24);
    assert(read<uint64_t>(file, 32) == 0 && read<uint64_t>(file, 72) == 0);
    const auto bound = read<dyld_chained_ptr_arm64e_bind24>(file, 64);
    assert(bound.bind && !bound.auth && bound.ordinal == symbol.ordinal);
    assert(bound.addend == 16 && bound.next == 2);
    const auto target = read<dyld_chained_ptr_arm64e_rebase>(file, 80);
    assert(!target.bind && !target.auth && !target.next);
    assert(target.target == address.target && target.high8 == address.high8);
    rejects([&] { adapt_segment(file, data, record, 70000); });

    starts.pointer_format = DYLD_CHAINED_PTR_64;
    starts.page_start[0] = DYLD_CHAINED_PTR_START_NONE;
    file = original;
    adapt_segment(file, data, record, 70000);
    assert(file == original);
    starts.pointer_format = DYLD_CHAINED_PTR_64;
    starts.page_start[0] = DYLD_CHAINED_PTR_START_MULTI;
    rejects([&] { adapt_segment(file, data, record, 70000); });
    rejects([&] { adapt_page(file, 64, 1); });
    rejects([&] { adapt_page(file, 68, 70000); });
    rejects([&] { adapt_page(Bytes(file).first(80), 64, 70000); });
    symbol.next = 1;
    store(file, 64, symbol);
    rejects([&] { adapt_page(file, 64, 70000); });
    rejects([&] { prepare_slice(Bytes(file).first(8)); });
    rejects([&] { prepare_slice(file); });
    std::cout << "PASS Metal slice offsets, bindings, rebases, empty pages and invalid records\n";
}
