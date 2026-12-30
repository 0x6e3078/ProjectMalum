# The task for the HDPTX PHY driver

As given to Gemini, an AI model, that wrote `hdptx_rk3588.hpp` and [its notes](rk3588-hdptx.md).

You are the clean author. Your only sources: this folder and `trm/` (Rockchip RK3588 TRM, part1.txt and part2.txt, pages are split by form feeds; the PDFs are next to them).
Do NOT open or search for: anything else on this computer, Linux, U-Boot, BSP, edk2, BSD or other drivers, blog posts with register lists. Don't use what you remember of them.
If a value is not in the manual, don't guess: leave it out, and list it under "Open". No web, no git, no board, no other agents.

Read first: Part 2 chapter 27 (HDPTX PHY, pp. 3161-3230; 27.6.1 is the maker's HDMI TMDS example, 27.6.3 is for eDP and not for us), Part 1 for the CRU (clocks, resets),
the PMU (power domain) and HDPTXPHY0_GRF (6.23.2). Bases, Part 1 pp. 16-19: PHY 0xFED60000, its GRF 0xFD5E0000. The index in the register table and the byte offset differ by 4.

Goal: TMDS for 1920x1080 at 60 Hz, pixel clock and TMDS clock 148.5 MHz, 8 bits per colour, no FRL. Reference 24 MHz. Also 74.25 MHz (720p60) and 25.175/27 MHz if the manual is
enough for the PLL. The PLL's dividers are calculated by a function from the target rate, with the manual's limits checked, not copied as a table. 297/594 MHz: only if the manual covers it.

Files, here:
1. `hdptx_rk3588.hpp`: freestanding C++20, header only, no allocation, no exceptions, in the style of `style-example.hpp`: a template over an accessor with
   `uint32_t read(uint32_t offset)`, `write`, `delay_us(uint32_t)` for the PHY, GRF and CRU separately, so that it runs against a model.
   API: `pll_for(tmds_khz, Pll&)`, `start(tmds_khz)`, `locked()`, `stop()`, errors as an enum that says which step failed. All waits bounded. On failure the PHY ends up off.
   Every register constant with its page. First line `/* SPDX-License-Identifier: MIT */`.
2. `hdptx_test.cpp` + `run.sh`: a register model with clang++ -std=c++20 -Wall -Wextra -Werror and the address and undefined behavior sanitizers. PLL limits, order of steps, no lock,
   lane not ready, stop, second start. The model must fail if a step is missing, not only repeat the code.
3. `hdptx.md`: what each step does and why, with pages; what of the example you left out; "Open": everything the manual doesn't settle, and what to measure on a board.

Files under 800 lines. Finish with `REPORT.md`, at most 30 lines: what works in the model, what is open, how sure you are of each PLL value.
