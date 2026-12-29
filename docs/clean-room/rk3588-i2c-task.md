# Write the RK3588's I2C controller driver from the manual

You are the clean author. Your only sources: this folder and `trm/` (Rockchip RK3588 TRM V1.0; part1.txt, pages are split by form feeds, PDFs next to it; `trm/reg.py NAME` prints a register).
Do NOT open or search for anything else: no other folder on this computer, no Linux, U-Boot, BSP, BSD or other I2C driver, no web, no git, no board, no other agents. Don't use what you remember of such drivers.
If the manual doesn't settle something, choose yourself, say that it is a choice and why, and list it under "Open". `style-example.hpp` is an Ethernet driver, only there for the style.

What is needed: talk to one clock chip (7-bit address 0x51, one byte register numbers, up to 400 kbit/s) on I2C6 of an Orange Pi 5, polling, before interrupts work. One caller at a time.
From the board: SDA is GPIO4_B0, SCL is GPIO4_B1, both on the function the manual calls I2C6 ... M3. Nothing else on that bus may be addressed. Take the working clock from the 200 MHz source, SCL 100 kHz.
Read in Part 1: chapter 21 (I2C), the CRU (clock source, gates, soft resets of I2C6), BUS_IOC (pin function), the address map (pp. 16-19), power domains (p. 1097).
Watch out: chapter 21 contradicts itself in places (the clock formula, the mode numbers in the figures). Say which text you followed.

Files, here:
1. `i2c_rk3588.hpp`: freestanding C++20, header only, no allocation, no exceptions, `/* SPDX-License-Identifier: MIT */` first. Namespace `malum::i2c`.
   - `template <typename Regs, void (*Delay)(uint32_t us)> class Master` with a public member `Regs regs{}` that has `uint32_t rd32(uint32_t offset)` and `void wr32(uint32_t offset, uint32_t value)`;
     `void init()`; `template <unsigned N> bool read(uint8_t reg, uint8_t (&data)[N])`; `template <unsigned N> bool write(uint8_t reg, const uint8_t (&data)[N])`. N from 1 to 7 is enough, checked when compiling.
     True only if every byte was acknowledged and the transfer ended properly. Every wait has a limit. After an error the bus is released as well as the hardware allows, and the next transfer works.
   - `template <typename Ioc, typename Cru> bool connect_i2c6(Ioc &, Cru &)`: pins, clock source, gates, resets, in an order you give a reason for, each one read back. Same `rd32`/`wr32`. Offsets from the
     block's base; the three physical bases as constants. Only the bits of I2C6 change.
   - Page numbers next to the constants. Comments short, only where the reason isn't obvious. Target: under 200 lines.
2. `i2c_test.cpp`, `run.sh`: a model of the controller and of a chip with 16 registers, written from the manual and not from your driver, clang++ -std=c++20 -Wall -Wextra -Werror, address and undefined behaviour
   sanitizers. Cases: read 1 and 7 bytes, write 1 and 7 bytes, wrong address, NAK in the middle, a chip that holds SCL for ever, STOP that never ends, a transfer after each error, old event flags left over,
   connect_i2c6 with a bit that doesn't stick, and that nothing but I2C6's bits changed.
3. `i2c.md`, under 70 lines: which registers and fields, with pages; the order of steps and which of them the manual gives and which are your choice; "Open".

Finish with `REPORT.md`, at most 15 lines.

## Second round
One requirement is missing: a NAK that the controller reports only together with or after "transfer complete", up to the end of STOP, must also make the transfer fail, for reads and writes. A caller must
never be told that a write worked when the chip refused its last byte. Make sure no step clears that flag unseen. Add the case to the model (it has to fail with today's driver), update `i2c.md` and write `REPORT.md` again.
Format with 4 spaces, lines up to 110 columns.
