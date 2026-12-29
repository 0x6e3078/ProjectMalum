# Where the code comes from

**As the writer delivered it, but for this paragraph.** Changed after the delivery, on 29 December 2026, by the describer, as the review of
[#113](https://github.com/Cam396/ProjectMalum/pull/113) asked: in `rk3588_iommu.hpp`, `table_entry()` and `page_entry()` return 0 for addresses from 2^34 on, and `start()` returns false for such
a table before it touches the unit. `test_addresses_too_high()` in the test is new. No other line of code is different, apart from clang-format.
"TASK.md **[M]**" below: for address bits 32 and 33, the table's register and the speeds see the note at the top of [TASK.md](TASK.md).

Written on 29 December 2026 by Claude (Anthropic, model Claude Opus 5.6), as the writer in the sense of `RULES.md`.
Files: `rk3588_iommu.hpp`, `rk3588_vdec_power.hpp`, `rk3588_vdec_test.cpp`.

## Sources

Only `START.txt`, `RULES.md`, `TASK.md` and `manual/` in this folder. No network, no web search, no repository, no
other thread or session. The project has a GitHub repository attached; it was not opened, listed or searched.

"The manual" is Rockchip RK3588 TRM Part 1, V1.0, 9 March 2022. Pages as printed.

| Part of the code | Pages | Also |
|---|---|---|
| Words of the tables: address bits 31:12, present, read, write | 372-373, figure 5-9 (looked at as a picture) | Address bits 32 and 33: TASK.md **[M]**, against the figure |
| Registers, states and commands of the memory unit | 541-543 | The table register takes `table_entry()`: TASK.md **[M]** |
| `start()`: in which states the table's address may be written | 541, at `RKVDEC_MMU_DTE_ADDR` | 1 ms: TASK.md |
| `start()`: reset out of a page fault, and how its end is seen | 542 `MMU_FORCE_RESET`; 541, reset value of the status | |
| `take_fault()`, `forget()` | 542 | |
| Which domains, in which order | 1092-1093, 1268-1269 (looked at as pictures) | |
| Bits of the power switch and state | 1195-1196, 1204-1207 | |
| Bits of the memory repair and its state | 1238-1239, 1264-1266 | |
| Bits of the bus units' request, answer and state | 1179-1180, 1182-1184, 1185-1187 | |
| Order of steps: power down, power up with and without repair | 1269-1270, section 7.5.3 | 10 ms: TASK.md |
| Sources and dividers of the clocks | 86-87, 89 | Speeds, and what GPLL and CPLL have: TASK.md |
| Gates | 143, 145-146 | |
| Resets, and why they are held while the power comes | 186-187; 31, figure 2-2 | The choice is the writer's: QUESTIONS.md, 8 |
| Base addresses, for comments only | 18, 29 | |
| The models in the test | the same pages, and 385, 37, 1105, 1106, 1108 for offsets and reset values | |

## What else had an influence

The writer is a language model, and its training data included drivers for this hardware: Linux's drivers for
Rockchip's memory unit, power domains, clocks and resets (GPL), and to some extent drivers for this decoder. That was
said to the owner before any code was written. Such knowledge cannot be removed, only not used. So this is **not**
the work of somebody who has never seen such a driver, and the check for copies in `RULES.md` matters.

What was noticed while writing:

- **Table entries.** The places of address bits 32 and 33 looked familiar. The code has them only because TASK.md
  gives them as measured. For bits 34 and up nothing was added; TASK.md excludes them.
- **`start()`.** The writer recalls that the known driver stalls and resets the unit when it attaches a table. The code was
  derived instead from the three states that p. 541 names: a unit in use is stalled and is not reset; only one that stands
  in a page fault is reset. The stall and the reset are commands on p. 542, so some likeness cannot be avoided. The table's
  register is read back to see that the address was taken, which the known driver also does in some form, for another purpose.
- **Power.** The steps on pp. 1269-1270 are also what a driver would do. They were taken from there, with their numbers.
- **Resets around the power.** Decided from p. 31 alone. No memory of another driver was consulted for it.
- **Names** of functions other than those in TASK.md, of constants, and the texts are the writer's own.

## Checks that were run

- `clang++ -std=c++20 -Wall -Wextra -Werror` (clang 18.1.3): no warnings; the test ends with 0
- The headers, with every function instantiated, with `-ffreestanding -fno-exceptions -fno-rtti -mgeneral-regs-only
  --target=aarch64-none-elf` added: no warnings, no undefined symbols
- The test built with g++ and its address and undefined-behaviour sanitizers: no reports
- 27 deliberate mistakes put into copies of the headers, one at a time (a wait left out, a wrong bit, a wrong divider ...):
  the test, or a `static_assert` in it, noticed every one
- Nothing was run on a board
