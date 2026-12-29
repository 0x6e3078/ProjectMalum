# Mali-G610 (experimental)

Kernel driver for the Arm Mali-G610 GPU on RK3588. Off unless `malum_mali=1` is passed in
boot-args and a verified arch10.8 `mali_csffw.bin` image is packed via `--mali-firmware`.

## What it does

Runs command streams for up to seven programs at a time, each in its own address space. A job that
faults or takes too long is stopped alone, and if that fails the GPU is reset. `malum_mali_test=1` runs
a small self-test at boot. Programs can't reach the GPU yet.

## Where it comes from

The GPU's registers, its firmware's interface and the way to use them follow Linux v6.14's Panthor driver,
which is "GPL-2.0 or MIT" and used here under MIT. [`panthor.txt`](panthor.txt) has the copyright lines
and the license.

An early AI session took Arm's firmware apart. Two request bits came from that, and part of the idea that waiting
for the shader cores doesn't count against a job's time limit. Both are gone.

| File | Follows |
|---|---|
| `g610_gpu.hpp` | `panthor_gpu.c`, `panthor_regs.h`, `panthor_device.h` (Linux v6.14, MIT) |
| `g610_mcu.hpp` | `panthor_fw.c`, `panthor_fw.h`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_as.hpp` | `panthor_mmu.c`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_tables.hpp` | Arm DDI 0487B.a D4.3/D4.4; memory attributes from `panthor_mmu.c` (Linux v6.14, MIT) |
| `rk3588_mali_csf_proto.hpp` | `panthor_fw.h`, `panthor_sched.c` (Linux v6.14, MIT), Mesa 26.3.2 `v10.xml` (MIT), 0x6e3078 (`5322ce30`, MIT) |
| `rk3588_mali_queue.hpp` | `panthor_sched.c`, `panthor_mmu.c` (Linux v6.14, MIT): starting, suspending and ending groups and detaching the AS before the group on page fault; slot assignment differs (no run lists or tick) |
| `g610_stream.hpp`, `g610_queue.cpp` | `panthor_sched.c`, `panthor_fw.c`, `panthor_fw.h`, `panthor_regs.h` (Linux v6.14, MIT) |
| `g610_device.hpp`, `g610_interrupts.cpp`, `g610_boot.cpp`, `g610_queue.hpp`, `g610_selftest.hpp`, `g610_firmware.py` | Project Malum IOKit/loader/test integration (MIT) |
| `../rk3588/rk3588_gpu_power.hpp` | Rockchip RK3588 TRM Part 1 V1.0 (page numbers in code). Written by Codex, memory repair step by Gemini, without Linux's clock or power code |
| `../rk3588/rk3588_gpu.cpp` | Project Malum RK3588 glue (MIT) |
