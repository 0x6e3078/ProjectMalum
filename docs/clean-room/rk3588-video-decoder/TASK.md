# Task: power, clocks, reset and memory unit of the RK3588's video decoder

For a writer who has not seen the code that this replaces. Read [RULES.md](RULES.md) first: it has the rules.

**Written by** Claude (Anthropic), the assistant that wrote the old version and has read Linux's `rockchip-iommu.c`, `pm-domains.c`, `clk-rk3588.c` and `rst-rk3588.c`. What is
below comes from the manual, with its page, from measurements on an Orange Pi 5 Plus, marked **[M]**, or is a wish of the software around it, marked **[S]**.
Nothing is here because one of those drivers does it that way.

> **Added on 29 December 2026, after the delivery, at the review of [#113](https://github.com/Cam396/ProjectMalum/pull/113).** The sentence above is not true of four facts, which the writer got as
> measurements. They are facts about the hardware, but the describer knew them first from these files:
>
> - **Address bits 32 and 33 in bits 8 and 9 of an entry, and that the table's register takes the same form:** known from Linux's `rockchip-iommu.c` (GPL-2.0), confirmed on the board. The layout of the
>   manual's figure was tried afterwards, to see whether it works as well. It does not
> - **The speeds:** the targets are from Linux's `rk3588-base.dtsi` ("GPL-2.0+ or MIT"): 800 MHz for the bus, 600 for the core and "ca", 1000 for "hevc_ca". Which PLLs can feed them was first
>   looked up in `clk-rk3588.c` (GPL-2.0), and is in the manual as well, pp. 86-89. 750 and 594 MHz are half of what CPLL and GPLL have. That they work is measured
> - **What the boot loader leaves GPLL and CPLL at:** known from U-Boot's clock header for this chip (GPL-2.0+). Read on the board on 29 December with the manual's registers and formula (pp. 54-57, 359):
>   GPLL has m 198, p 2, s 1, k 0, which is 1188 MHz; CPLL has m 250, p 2, s 1, k 0, which is 1500 MHz

**The manual**, [R]: Rockchip RK3588 TRM Part 1, V1.0, 9 March 2022. Page numbers are the printed ones.

## What it is for

The chip has a video decoder, "VDPU381", with two cores. The software uses the first one, RKVDEC0. Before it can work, its power domains have to be on, its clocks have to
run, and its memory unit (MMU) has to know which memory it may reach. When a job goes wrong the core has to be brought back to a state in which the next one works.
Starting jobs and reading their results is not part of this.

Two header files, C++20, no exceptions, no RTTI, no floating point, no dynamic memory, no standard library but `<stdint.h>`. They run in a kernel.

## 1. `rk3588_iommu.hpp`: the memory unit

The same kind of unit is in the display controller and the 2D engine, so this file knows nothing of the decoder.

```cpp
namespace malum::iommu {
/* One word of a first-level table, for the second-level table at `pa`; one of a second-level table, for the page at `pa`. `pa` is a multiple of 4096 below 2^34. */
constexpr uint32_t table_entry(uint64_t pa) noexcept;
constexpr uint32_t page_entry(uint64_t pa) noexcept;      /* the device may read and write it */
constexpr uint64_t entry_address(uint32_t entry) noexcept; /* `pa` again, of either */

/* The unit whose registers begin at `at` uses the first-level table at `pa` from now on. It may be in use already, with another table, or fresh from a reset.
 * No access of the device is going on. False: it did not do as it was told, within a millisecond for each thing that is waited for. */
template <class Registers, class Env> bool start(Registers &regs, uint32_t at, uint64_t pa, Env &env) noexcept;

/* It forgets every entry that it has kept: after the tables have changed. */
template <class Registers> void forget(Registers &regs, uint32_t at) noexcept;

/* What went wrong: the address that had no page, and whether there was a fault at all. */
struct Fault { bool page, bus; uint32_t address; };
template <class Registers> Fault take_fault(Registers &regs, uint32_t at) noexcept; /* and clears it */
}
```

`Registers` has `uint32_t rd32(uint32_t offset)` and `void wr32(uint32_t offset, uint32_t value)`. `Env` has `template <class F> bool wait(uint32_t us, F done)`, which asks `done()` until it
is true or the time is over, and `void delay(uint32_t us)`. Tests bring their own.

| What | Where |
|---|---|
| Two levels of 1024 words, pages of 4 KiB; the permissions, and what the lowest bits mean. **Not how the upper bits of an address are packed: see below** | [R] section 5.4.1 with figure 5-9, pp. 372-373 |
| The registers | [R] sections 5.5.15 and 5.5.16, pp. 541-543 |
| When the address of the first table may be written | [R] p. 541, at `RKVDEC_MMU_DTE_ADDR` |
| The decoder has two of them, at 0x700 of the core for reading and at 0x740 for writing | [R] p. 385 |

- **The figure is wrong about addresses above 4 GiB. [M]**, with a kernel for each layout, on tables and pages between 4 and 16 GiB: as the figure has it (address bits 34:32 in bits 11:9 of the
  word), each job of the decoder ended with a bus error of its memory unit. With address bit 32 in bit 8 and address bit 33 in bit 9, all works, and each picture is right. That goes for both levels.
  Bits 34 and up cannot be measured on a board with 16 GB, so addresses end at 2^34 here
- The figure calls one bit of a page's word "security???". Leave it 0 **[M: works]**
- The register for the first table has 32 bits, and the manual does not say how a table above 4 GiB is named. **[M]:** the register takes the word that `table_entry()` makes for
  that address, and the unit then finds a table above 4 GiB
- Bits that the manual calls reserved stay as they are read, or 0 **[M: works for each register of the unit]**
- The tables lie in memory that is not cached, and every word is written before `start()` or `forget()` is called **[S]**

## 2. `rk3588_vdec_power.hpp`: power, clocks and reset

```cpp
namespace malum::vdec_power {
/* RKVDEC0 can be used from now on. Null, or a short text that says what did not happen. May be called when all or some of it is on already. */
template <class Registers, class Env> const char *on(Registers &pmu, Registers &cru, Env &env) noexcept;
/* After a job that did not end, or ended with an error: afterwards nothing of the old job may write to memory any more, the core has lost all its state, and the next job
 * works. The domains around it stay on, as others use them. Null, or what did not happen. */
template <class Registers, class Env> const char *restart(Registers &pmu, Registers &cru, Env &env) noexcept;
}
```

`pmu` begins at 0xFD8D0000 and `cru` at 0xFD7C0000 ([R] p. 18). The core's own registers are at 0xFDC38000 ([R] p. 19). The two functions do not touch them, and nobody else does before `on()` has returned null.

| What | Where in [R] |
|---|---|
| Which domains there are, what is in them, and which bus unit (BIU) belongs to which | Table 7-1, pp. 1092-1095 |
| Which one has to be on before which | Tables 7-2 and 7-3, pp. 1268-1269, and the text below them |
| Switching a domain on and off, with the memory repair | Section 7.5.3, pp. 1269-1270 |
| Software's switches for power, and their state | `PMU_PWR_GATE_SFTCON0` and `1`, pp. 1194-1197; `PMU_PWR_GATE_STS0`, pp. 1204-1207 |
| The memory repair by hardware, and its state | `PMU_BISR_CON1`, pp. 1238-1240; `PMU_BISR_STS4`, pp. 1264-1266 |
| Requests to a bus unit, its answer, its state | `PMU_BIU_IDLE_SFTCON0`, pp. 1179-1180; `PMU_BIU_IDLE_ACK_STS0`, pp. 1182-1185; `PMU_BIU_IDLE_STS0`, pp. 1185-1187 |
| Clocks: source and divider | `CRU_CLKSEL_CON89`, `90`, `91`, pp. 86-88; `CRU_CLKSEL_CON98`, p. 89 |
| Clocks: gates | `CRU_GATE_CON40`, p. 143; `CRU_GATE_CON44`, pp. 145-146 |
| Resets | `CRU_SOFTRST_CON40`, pp. 186-187 |

Wishes and measurements:

- **[S]** RKVDEC0 is in the voltage domain VD_VCODEC. Find out from the tables which domains it needs, and switch on only those. Others that are on stay on
- **[S]** Speeds: the decoder's core clock and its two bitstream clocks ("ca" and "hevc_ca") at 594 MHz, and the bus clocks of RKVDEC0 and of the domain around it at 750 MHz. The slow register buses ("hclk") from their
  200 MHz source. This is what has run on the board, with this board's supplies, since 24 December **[M]**
- **[M]** The boot loader leaves GPLL at 1188 MHz and CPLL at 1500. The code does not change or check them
- The upper half of these registers says which of the lower bits a write changes. Change only bits that belong to this decoder
- **[M]** Reading a register of a part whose power, clock or bus is off can stop the processor for good, without a message
- **[M]** After a job that hung, putting only the core into reset and taking it out again was not enough: it did not answer to any later job. Switching its power off and on as well was. The manual does
  not explain that
- 10 ms is long enough for each thing that is waited for **[S]**
- The jobs' memory unit forgets everything in `restart()`. The caller calls `iommu::start()` again

The manual leaves open whether a reset is needed around switching the power off, and when. Decide from what it says of resets, clocks and the bus units, and put it into `QUESTIONS.md`.

## 3. Tests that come with it

`rk3588_vdec_test.cpp`, a program for the PC that ends with 0 when all is well. With models of the memory unit, the PMU and the CRU, made from the manual, not from the code under test:

- Entries: addresses below and above 4 GiB, up to 2^34, there and back; address bits 32 and 33 where they were measured; the permissions
- `start()`: from a fresh unit, and from one that is in use; that the model never sees the table's address written in a state in which the manual does not allow it; each wait that
  runs out gives `false`
- `take_fault()`: none, a page fault, a bus error, both; the second call says none
- `on()`: from everything off, from everything on, with only the outer domains on; that no domain is switched on before the one that it needs; that no clock, gate or domain outside of the
  list is changed; each wait that runs out gives a text that names the domain
- `restart()`: that the bus unit is at rest before the power goes; that the outer domains stay on

It has to compile without warnings with `clang++ -std=c++20 -Wall -Wextra -Werror`, and the headers also with `-ffreestanding -fno-exceptions -fno-rtti -mgeneral-regs-only --target=aarch64-none-elf`.

## What to hand in

`rk3588_iommu.hpp`, `rk3588_vdec_power.hpp`, `rk3588_vdec_test.cpp`, `PROVENANCE.md` (which pages were used for what, and what else had any influence) and `QUESTIONS.md`.

## What happens then

The describer puts the headers behind the existing driver and repeats what the old version has passed on the board: all test films against ffmpeg's pictures (H.264, HEVC, VP9, 8 and 10 bits), four films at once, damaged films,
4K for ten minutes, and the display and the 2D engine with the new memory unit.
