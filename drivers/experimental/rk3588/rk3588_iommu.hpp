// SPDX-License-Identifier: MIT
/* The memory unit (MMU) in front of the RK3588's video decoder, display controller and 2D engine.
 *
 * Written from TASK.md and from the manual only: Rockchip RK3588 TRM Part 1, V1.0, 9 March 2022.
 * "p. 541" is a page of it, as printed at its foot. "[M]" is a measurement that TASK.md reports. */
#pragma once
#include <stdint.h>

namespace malum::iommu {

/* ---- The words of the tables: section 5.4.1 and figure 5-9, pp. 372-373 ---- */

namespace word {
inline constexpr uint32_t present = 1u << 0;         /* p. 373: "Page table present", "Page present" */
inline constexpr uint32_t may_write = 1u << 1;       /* p. 373: "write permission", second level only */
inline constexpr uint32_t may_read = 1u << 2;        /* p. 373: "read permission", second level only */
                                                     /* p. 373: bit 3, "Sercurity???", stays 0 [M] */
inline constexpr uint32_t low_address = 0xFFFFF000u; /* p. 373: address bits 31:12 are in bits 31:12 */
/* p. 373 has address bits 34:32 in bits 11:9. That is wrong on the board; these two are measured [M]. */
inline constexpr uint32_t address_32 = 1u << 8;
inline constexpr uint32_t address_33 = 1u << 9;

constexpr uint32_t pack(uint64_t pa) noexcept {
    uint32_t w = static_cast<uint32_t>(pa) & low_address;
    if (pa & (uint64_t{1} << 32)) w |= address_32;
    if (pa & (uint64_t{1} << 33)) w |= address_33;
    return w;
}
} // namespace word

/* Where the addresses end that a word can name [M]. */
inline constexpr uint64_t address_end = uint64_t{1} << 34;

/* One word of a first-level table, for the second-level table at `pa`; one of a second-level table, for the
 * page at `pa`. `pa` is a multiple of 4096 below 2^34. For any other address the word is 0, "not present": with its
 * upper bits dropped it would name somebody else's memory. */
constexpr uint32_t table_entry(uint64_t pa) noexcept {
    return pa < address_end ? word::pack(pa) | word::present : 0;
}
constexpr uint32_t page_entry(uint64_t pa) noexcept {
    return pa < address_end ? word::pack(pa) | word::may_read | word::may_write | word::present : 0;
}
/* `pa` again, of either */
constexpr uint64_t entry_address(uint32_t entry) noexcept {
    uint64_t pa = entry & word::low_address;
    if (entry & word::address_32) pa |= uint64_t{1} << 32;
    if (entry & word::address_33) pa |= uint64_t{1} << 33;
    return pa;
}

/* ---- The registers: sections 5.5.15 and 5.5.16, pp. 541-543 ---- */

namespace reg {
inline constexpr uint32_t first_table = 0x00;  /* p. 541, RKVDEC_MMU_DTE_ADDR */
inline constexpr uint32_t status = 0x04;       /* p. 541, RKVDEC_MMU_STATUS */
inline constexpr uint32_t command = 0x08;      /* p. 542, RKVDEC_MMU_COMMAND */
inline constexpr uint32_t fault_at = 0x0C;     /* p. 542, RKVDEC_MMU_PAGE_FAULT_ADDR */
inline constexpr uint32_t raw_events = 0x14;   /* p. 542, RKVDEC_MMU_INT_RAWSTAT */
inline constexpr uint32_t clear_events = 0x18; /* p. 542, RKVDEC_MMU_INT_CLEAR */
} // namespace reg

namespace state {                            /* bits of the status register, p. 541 */
inline constexpr uint32_t paging = 1u << 0;  /* paging_enabled */
inline constexpr uint32_t faulted = 1u << 1; /* page_fault_active */
inline constexpr uint32_t stalled = 1u << 2; /* "stail_active" */
} // namespace state

namespace order {                         /* values of the command register, p. 542 */
inline constexpr uint32_t paging_on = 0;  /* MMU_ENABLE_PAGING */
inline constexpr uint32_t stall_on = 2;   /* MMU_ENABLE_STALL */
inline constexpr uint32_t stall_off = 3;  /* MMU_DISABLE_STALL */
inline constexpr uint32_t drop_cache = 4; /* MMU_ZAP_CACHE */
inline constexpr uint32_t reset = 6;      /* MMU_FORCE_RESET */
} // namespace order

namespace event {                               /* bits of the raw status and of the clear register, p. 542 */
inline constexpr uint32_t page_fault = 1u << 0; /* page_fault */
inline constexpr uint32_t bus_error = 1u << 1;  /* read_bus_error */
} // namespace event

/* It forgets every entry that it has kept: after the tables have changed.
 * p. 542, MMU_ZAP_CACHE. The manual names no sign that it is done, so nothing is waited for (QUESTIONS.md, 3). */
template <class Registers> void forget(Registers &regs, uint32_t at) noexcept {
    regs.wr32(at + reg::command, order::drop_cache);
}

/* The unit whose registers begin at `at` uses the first-level table at `pa` from now on. It may be in use
 * already, with another table, or fresh from a reset. No access of the device is going on. False: it did not do
 * as it was told, within a millisecond for each thing that is waited for, or `pa` is 2^34 or more.
 *
 * p. 541, at RKVDEC_MMU_DTE_ADDR: the table's address "is only can be written when MMU state is disable or page
 * fault or mmu enable stall state". So: a unit whose paging is off takes it at once. One that is in use is
 * stalled first; paging stays on, so nothing can go out untranslated meanwhile. One that stands in a page fault
 * would take the address too, but it still holds the access that failed, and that must not reach a page of the
 * new table: it is reset, which leaves its paging off. */
template <class Registers, class Env>
bool start(Registers &regs, uint32_t at, uint64_t pa, Env &env) noexcept {
    const uint32_t table = table_entry(pa);
    if (!table) return false;              /* no word for this address: nothing is touched */
    constexpr uint32_t patience_us = 1000; /* TASK.md, section 1 */
    const auto tell = [&](uint32_t what) { regs.wr32(at + reg::command, what); }; /* p. 542 */
    const auto becomes = [&](uint32_t bits,
                             uint32_t value) { /* p. 541 */
                                               return env.wait(patience_us, [&] {
                                                   return (regs.rd32(at + reg::status) & bits) == value;
                                               });
    };

    uint32_t now = regs.rd32(at + reg::status); /* p. 541 */
    if (now & state::faulted) {
        tell(order::reset); /* p. 542, MMU_FORCE_RESET */
        /* p. 541: the status register's reset value is 0x18, which has these three bits 0. */
        if (!becomes(state::paging | state::faulted | state::stalled, 0)) return false;
        now = 0;
    }
    const bool in_use = (now & (state::paging | state::stalled)) != 0;
    if (in_use) {
        if (!(now & state::stalled)) tell(order::stall_on); /* p. 542, MMU_ENABLE_STALL */
        if (!becomes(state::stalled, state::stalled)) return false;
    }

    /* p. 541. The register has 32 bits; it takes the word that a first-level entry for this address would be [M].
     * Read back, because a reset that is still going on could swallow it. Bits 31:12 only: whether the low
     * bits can be read again, the manual does not say (QUESTIONS.md, 2). */
    regs.wr32(at + reg::first_table, table);
    if (!env.wait(patience_us,
                  [&] { return ((regs.rd32(at + reg::first_table) ^ table) & word::low_address) == 0; }))
        return false;

    /* p. 542, RKVDEC_MMU_INT_CLEAR: what went wrong with the table before is not a fault of this one. */
    regs.wr32(at + reg::clear_events, event::page_fault | event::bus_error);

    if (!(now & state::paging)) {
        tell(order::paging_on); /* p. 542, MMU_ENABLE_PAGING */
        if (!becomes(state::paging, state::paging)) return false;
    }
    forget(regs, at); /* p. 542, MMU_ZAP_CACHE: entries of the table before; ahead of the first access */
    if (in_use) {
        tell(order::stall_off); /* p. 542, MMU_DISABLE_STALL */
        if (!becomes(state::stalled, 0)) return false;
    }
    return true;
}

/* What went wrong, and whether there was a fault at all. `address` is the one that had no page; it is 0 unless
 * `page` is true, as the register only knows page faults (p. 542). */
struct Fault {
    bool page, bus;
    uint32_t address;
};

/* ... and clears it. A unit that stands in a page fault goes on standing there, with the access that failed:
 * start() gets it out (QUESTIONS.md, 5). */
template <class Registers> Fault take_fault(Registers &regs, uint32_t at) noexcept {
    /* p. 542, RKVDEC_MMU_INT_RAWSTAT: the raw state, which does not depend on the interrupt mask. */
    const uint32_t seen = regs.rd32(at + reg::raw_events) & (event::page_fault | event::bus_error);
    Fault f{(seen & event::page_fault) != 0, (seen & event::bus_error) != 0, 0};
    if (f.page) f.address = regs.rd32(at + reg::fault_at); /* p. 542, before the event is cleared */
    if (seen) regs.wr32(at + reg::clear_events, seen); /* p. 542, RKVDEC_MMU_INT_CLEAR: only what was seen */
    return f;
}

} // namespace malum::iommu
