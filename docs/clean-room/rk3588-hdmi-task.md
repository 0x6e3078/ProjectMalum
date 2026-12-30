# The task for the fixes in the HDMI display code

The first version of `rk3588_hdmi_hw.hpp` and `connect()` gave no picture on the board. A new session of Claude, an AI model, got that
version, this text, the TRM and Rockchip's four edk2 files, and nothing else. It had seen neither Linux nor an earlier driver.

You work only in this folder. `tree/` has the driver as its first author left it, `sources/` has all you may use:
- `part1.txt`, `part2.txt`: Rockchip's RK3588 TRM as text, pages separated by form feeds. `python3 -I reg.py NAME` prints a register.
- `Vop2Dxe.c`, `Vop2Regs.h`, `DwHdmiQpLib.c`, `DwHdmiQpLib.h`: Rockchip's edk2 code, BSD-2-Clause-Patent. Adapting from it is fine.
Plus the measurements below, which were taken on the board.

Don't open anything outside this folder: no other tree of this project, no git history, no notes, no web, no Linux or U-Boot. Don't use what
you remember of Linux's or U-Boot's drivers for this chip either. If the sources here don't settle something, say so in the report. Don't guess.

## What was measured on the board

The first version doesn't give a picture. This is what happens, in the order in which it shows up:
1. HPD: `SOC_STATUS1` reads 0x240, bits 16 to 20 are all 0, with a monitor connected that answers over DDC and can show a picture. So the
   driver waits forever. `start_display(bool hpd_optional)` is true for this board: then try without HPD. If HPD was high once in this run, low
   means unplugged from then on. With `false` nothing changes. Log bits 16 to 20 of `SOC_STATUS1` once, so that we can see if another bit moves.
2. The write to 0xbe0 (AVI packet) ends in an external abort, which panics the kernel. At that moment 0xb8 and 0xb4 of the transmitter read 0,
   the link clock's counter reads 0x9105. After VP0 is running all three read 0x9105.
3. With that solved: PHY locked, clocks right, frame interrupts come, and the monitor stays dark, as if there were no usable signal.
4. With that solved: the monitor syncs and shows an even grey. RAM holds the test pattern. 0xc2c of VOP reads 0xa0080200 after reset.
   VOP reads only the first lines of the window (seen with a page table that has holes: lines 0, 1 and 4 are read, line 16 and later never).
   Then the window's transfer stays open and the port's buffer runs empty. There may be more than one reason at once.
5. With that solved: the picture is right but sits about 24 pixels too far to the right.

## What to do

1. Find the reason of each from `sources/`, and change `rk3588_hdmi_hw.hpp` and `connect()` in `rk3588_display.cpp`. Check the whole order of steps
   in `connect()`, and `power_up`, `route`, `scan` and `window`, against the sources while you are there. Leave what is right. Every wait bounded.
2. EDID: Rockchip's code says that reads of more than one byte may not work. Keep the reads as they are. If a block fails (not when unplugged),
   read that block once more byte by byte, inside the same total time, before going on.
3. The bus ID of the pointer's window (12) has no source in the comment. Find one, or write in the comment that there is none and what the manual
   gives as the reset values.
4. Measure the CPU's copy of one desktop frame in `present()`, and log the time in microseconds once, for the first one. Nothing per frame.
5. Extend `tests/rk3588_hdmi_model.cpp` for each of these. Each new check must fail without its change.
   Run `python3 -m unittest tests/test_rk3588_hdmi.py` in `tree/`.

Every register write you add gets a page or a function of the edk2 code in a short comment. Comments say why, in plain words. Same style as the
file, 120 columns. No other cleanups. `rk3588_display.cpp` can't be linked here; check it with
`clang++ -std=c++20 -fsyntax-only -target arm64-apple-macos -ffreestanding -Igen -Icore/kext -Idrivers/experimental/rk3588` as far as the headers here allow.

Report in `REPORT.md` next to this file, at most 60 lines: per point the reason, the source with its page, what you changed, what stays open,
and the list of files that you opened.

## Second round

With 0xc2c set to 0 and nothing else changed, the window still reads only the first six lines. Its transfer stays open. So there is a second
reason, and solving only that one with the background left on doesn't give a picture either. Other scaler settings, output modes, clocks, delays,
windows and ports made no difference. VOP's MMUs are idle and paging is off. Compare every write of `window()` with Rockchip's code.
