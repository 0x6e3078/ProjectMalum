#pragma once

// Host-side adapter for the zero-based bundles produced by our arm64 link.
// Use the SDK wire types throughout. VM addresses select a segment, while
// actual reads and writes are relative to that segment's file-backed range.
#include <mach-o/fixup-chains.h>
#include <mach-o/loader.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace malum::metal {
using Bytes = std::span<std::byte>;

inline void require(bool valid, const char *message) {
    if (!valid) throw std::runtime_error(message);
}

inline Bytes region(Bytes data, size_t offset, size_t length) {
    require(offset <= data.size() && length <= data.size() - offset, "range outside containing record");
    return data.subspan(offset, length);
}

// Load via memcpy because dyld's variable-length records need not be aligned.
template <class T> T read(Bytes data, size_t offset = 0) {
    T value;
    std::memcpy(&value, region(data, offset, sizeof(T)).data(), sizeof(T));
    return value;
}

template <class T> void store(Bytes data, size_t offset, const T &value) {
    std::memcpy(region(data, offset, sizeof(T)).data(), &value, sizeof(T));
}

inline void adapt_page(Bytes page, size_t offset, uint32_t imports) {
    using Binding = dyld_chained_ptr_64_bind;
    using Address = dyld_chained_ptr_64_rebase;
    static_assert(sizeof(Binding) == 8 && sizeof(Address) == 8);
    while (true) {
        const auto word = read<Binding>(page, offset);
        require(offset % 8 == 0 && word.next % 2 == 0, "chain requires an eight-byte stride");
        // Source next is in four-byte units. The destination uses eight.
        if (word.bind) {
            require(!word.reserved && word.ordinal < imports, "invalid Metal import");
            dyld_chained_ptr_arm64e_bind24 out{};
            out.bind = 1;
            out.ordinal = word.ordinal;
            out.addend = word.addend;
            out.next = word.next / 2;
            store(page, offset, out);
        } else {
            const auto address = read<Address>(page, offset);
            require(!address.reserved, "invalid Metal rebase");
            dyld_chained_ptr_arm64e_rebase out{};
            out.target = address.target;
            out.high8 = address.high8;
            out.next = word.next / 2;
            store(page, offset, out);
        }
        if (!word.next) return;
        offset += word.next * 4;
    }
}

using Starts = dyld_chained_starts_in_segment;

inline void adapt_segment(Bytes file, const segment_command_64 &segment, Bytes record, uint32_t imports) {
    constexpr size_t table = offsetof(Starts, page_start);
    Starts starts{};
    std::memcpy(&starts, region(record, 0, table).data(), table);
    require(starts.segment_offset == segment.vmaddr, "chain starts in wrong segment");
    require(starts.pointer_format == DYLD_CHAINED_PTR_64, "unexpected link pointer format");
    require(starts.page_size == 4096 || starts.page_size == 16384, "unknown dyld page size");
    const auto offsets = region(record, table, starts.page_count * sizeof(uint16_t));
    auto contents = region(file, segment.fileoff, segment.filesize);
    for (size_t i = 0; i < starts.page_count; ++i) {
        const auto first = read<uint16_t>(offsets, i * sizeof(uint16_t));
        if (first == DYLD_CHAINED_PTR_START_NONE) continue;
        require(!(first & DYLD_CHAINED_PTR_START_MULTI), "multiple chains in a Metal page");
        const auto base = i * starts.page_size;
        require(base < contents.size(), "chain starts outside file-backed segment");
        auto page = contents.subspan(base);
        adapt_page(page.first(std::min<size_t>(starts.page_size, page.size())), first, imports);
    }
    store(record, offsetof(Starts, pointer_format), uint16_t{DYLD_CHAINED_PTR_ARM64E_USERLAND24});
}

inline void prepare_slice(Bytes file) {
    const auto header = read<mach_header_64>(file);
    require(header.magic == MH_MAGIC_64 && header.filetype == MH_BUNDLE && header.cputype == CPU_TYPE_ARM64 &&
                header.cpusubtype == CPU_SUBTYPE_ARM64_ALL,
            "expected the arm64 Metal bundle");
    auto commands = region(file, sizeof(header), header.sizeofcmds);
    std::vector<segment_command_64> segments;
    Bytes fixups;
    for (size_t i = 0; i < header.ncmds; ++i) {
        auto cmd = read<load_command>(commands);
        require(cmd.cmdsize >= sizeof(cmd) && cmd.cmdsize % 8 == 0, "invalid load command");
        auto payload = region(commands, 0, cmd.cmdsize);
        if (cmd.cmd == LC_SEGMENT_64) {
            segments.push_back(read<segment_command_64>(payload));
        } else if (cmd.cmd == LC_DYLD_CHAINED_FIXUPS) {
            require(fixups.empty(), "duplicate chained fixups");
            auto link = read<linkedit_data_command>(payload);
            fixups = region(file, link.dataoff, link.datasize);
        }
        commands = commands.subspan(cmd.cmdsize);
    }
    require(commands.empty() && !segments.empty() && segments.front().vmaddr == 0,
            "expected a zero-based link");
    const auto info = read<dyld_chained_fixups_header>(fixups);
    require(info.fixups_version == 0 && info.starts_offset >= sizeof(info) &&
                info.starts_offset < info.imports_offset,
            "unexpected chained fixups header");
    const auto starts = region(fixups, info.starts_offset, info.imports_offset - info.starts_offset);
    require(read<uint32_t>(starts) == segments.size(), "chain index differs from segment list");
    constexpr auto table = offsetof(dyld_chained_starts_in_image, seg_info_offset);
    const auto index = region(starts, table, segments.size() * sizeof(uint32_t));
    for (size_t i = 0; i < segments.size(); ++i) {
        size_t pos = read<uint32_t>(index, i * sizeof(uint32_t));
        if (pos == 0) continue;
        require(pos >= table + index.size(), "overlapping chain index");
        auto record = region(starts, pos, read<uint32_t>(starts, pos));
        adapt_segment(file, segments[i], record, info.imports_count);
    }
    const cpu_subtype_t subtype = CPU_SUBTYPE_ARM64E | CPU_SUBTYPE_PTRAUTH_ABI;
    store(file, offsetof(mach_header_64, cpusubtype), subtype);
}
} // namespace malum::metal
