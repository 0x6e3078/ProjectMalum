# Mali-G610 (experimental)

Kernel driver for the Arm Mali-G610 GPU on RK3588. Off unless `malum_mali=1` is passed in
boot-args.

## What it does

Switches on the GPU's power and clock (GPLL / 12, the voltage stays as U-Boot set it), resets it, reads
its ID, powers the L2 cache and connects its three interrupts. It can't run anything yet.

## Where it comes from

The GPU's registers, its firmware's interface and the way to use them follow Linux v6.14's Panthor driver,
which is "GPL-2.0 or MIT" and used here under MIT. [`panthor.txt`](panthor.txt) has the copyright lines
and the license.

| File | Follows |
|---|---|
| `g610_gpu.hpp` | `panthor_gpu.c`, `panthor_regs.h`, `panthor_device.h` (Linux v6.14, MIT) |
| `g610_device.hpp`, `g610_interrupts.cpp` | Project Malum IOKit/IRQ integration (MIT) |
| `../rk3588/rk3588_gpu_power.hpp` | Rockchip RK3588 TRM Part 1 V1.0 (page numbers in code). Written by Codex, memory repair step by Gemini, without Linux's clock or power code |
| `../rk3588/rk3588_gpu.cpp` | Project Malum RK3588 glue (MIT) |
