# Mali-G610 (experimental)

Kernel driver for the Arm Mali-G610 GPU on RK3588. Off unless `malum_mali=1` is passed in
boot-args and a verified arch10.8 `mali_csffw.bin` image is packed via `--mali-firmware`.

## What it does

Loads Arm's firmware into 10 MiB that the loader keeps free, starts the GPU's microcontroller and pings
it. Work for the GPU can't be submitted yet.

## Where it comes from

The GPU's registers, its firmware's interface and the way to use them follow Linux v6.14's Panthor driver,
which is "GPL-2.0 or MIT" and used here under MIT. [`panthor.txt`](panthor.txt) has the copyright lines
and the license.

| File | Follows |
|---|---|
| `g610_gpu.hpp` | `panthor_gpu.c`, `panthor_regs.h`, `panthor_device.h` (Linux v6.14, MIT) |
| `g610_mcu.hpp` | `panthor_fw.c`, `panthor_fw.h`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_as.hpp` | `panthor_mmu.c`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_tables.hpp` | Arm DDI 0487B.a D4.3/D4.4; memory attributes from `panthor_mmu.c` (Linux v6.14, MIT) |
| `g610_device.hpp`, `g610_interrupts.cpp`, `g610_boot.cpp`, `g610_firmware.py` | Project Malum IOKit/loader integration (MIT) |
| `../rk3588/rk3588_gpu_power.hpp` | Rockchip RK3588 TRM Part 1 V1.0 (page numbers in code). Written by Codex, memory repair step by Gemini, without Linux's clock or power code |
| `../rk3588/rk3588_gpu.cpp` | Project Malum RK3588 glue (MIT) |
