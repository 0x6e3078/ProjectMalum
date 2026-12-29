// SPDX-License-Identifier: MIT
#include "g610_device.hpp"
#include "g610_as.hpp"
#include "g610_mcu.hpp"
#include "g610_tables.hpp"
#include "g610_stream.hpp"

namespace malum::g610 {
namespace {

// Only the loader's DT entries, never user-client input. OSData is not
// necessarily 64-bit aligned, and is borrowed until the property release.
bool read_cells(const void *entry, const char *name, uint64_t *out, unsigned count) noexcept {
    auto *property = kpi_IORegistryEntry_copyProperty(entry, name);
    if (!property) return false;
    bool ok = false;
    if (kpi_OSMetaClassBase_metaCast(property, "OSData") && kpi_OSData_getLength(property) == 8 * count) {
        auto *bytes = static_cast<const uint8_t *>(kpi_OSData_getBytesNoCopy(property));
        if (bytes) {
            for (unsigned i = 0; i < count; i++) {
                out[i] = 0;
                for (unsigned j = 0; j < 8; j++)
                    out[i] |= uint64_t{bytes[i * 8 + j]} << (j * 8);
            }
            ok = true;
        }
    }
    kpi_OSObject_release(property);
    return ok;
}
} // namespace

bool Device::reserve() noexcept {
    auto *node = kpi_IOBSDRegistryEntryForDeviceTree("/arm-io/mali");
    if (!node) return false;
    uint64_t range[2]{};
    const bool present = read_cells(node, "firmware-region", range, 2);
    kpi_OSObject_release(reinterpret_cast<OSObject *>(node));
    if (!present || range[1] != region_bytes || (range[0] & (kHostPageSize - 1))) return false;
    auto *chosen = kpi_IOBSDRegistryEntryForDeviceTree("/chosen");
    if (!chosen) return false;
    uint64_t base{}, size{};
    const bool found = read_cells(chosen, "dram-base", &base, 1) && read_cells(chosen, "dram-size", &size, 1);
    kpi_OSObject_release(reinterpret_cast<OSObject *>(chosen));
    if (!found || !base || !size || base >= range[0] || range[0] - base != size ||
        range[0] > (36ULL << 30) - region_bytes ||
        (range[0] < 0x100000000ULL && range[0] > 0xf0000000ULL - region_bytes))
        return false;
    if (arena.valid() || !arena.map(range[0], region_bytes)) return false;
    arena_pa = range[0];
    Image image{};
    return parse(reinterpret_cast<volatile uint32_t *>(arena.raw()), blob_bytes, image);
}

bool Device::boot() noexcept {
    if (!arena_pa || !features.id || !nub) return false;
    const unsigned pa_bits = (features.mmu >> 8) & 255;
    constexpr uint32_t table_offset = region_bytes - 0x40000;
    // The reserved tail is Device memory on the CPU, without any cacheable
    // XNU aliases. Only tables and validated section pages are visible in AS0.
    Tables tables(reinterpret_cast<volatile uint64_t *>(arena.raw() + table_offset), arena_pa + table_offset,
                  64, pa_bits);
    auto *control = load_sections(arena.raw(), arena_pa, [&](const Section &s, uint64_t pa) {
        return tables.map(s.va, pa, s.end - s.va, s.flags & Section::write, s.flags & Section::execute,
                          (s.flags & 24) != 8);
    });
    if (!control || !tables.root()) return false;
    if (!tables.map(queue_va, arena_pa + queue_offset, queue_count * queue_bytes, true, false, true) ||
        !tables.map(suspend_va, arena_pa + suspend_offset, suspend_bytes, true, false, false))
        return false;
    __asm__ volatile("dsb sy" ::: "memory");
    AddressSpaces spaces(regs, features, kpi_IODelay);
    if (!spaces.install(0, tables.root())) {
        klog("[MALI] AS0 failed, MMU=%x\n", features.mmu);
        return false;
    }
    auto state = boot_mcu(regs, control, kpi_IODelay);
    if (state != Boot::Ready) {
        Fault f{};
        spaces.fault(0, f);
        klog("[MALI] MCU boot error=%u state=%x fault=%x va=%llx\n", unsigned(state), regs.rd32(0x704),
             f.status, static_cast<unsigned long long>(f.va));
        return false;
    }
    shared = control;
    klog("[MALI] AS0 MCU iface=%x groups=%u stride=%x\n", control[0], control[4], control[5]);
    return true;
}

} // namespace malum::g610
