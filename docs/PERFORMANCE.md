# Numbers

All from an 8 GB Raspberry Pi 5 with macOS 27.2.1 (`26B131`). A few of the older rows were probably measured on a weak
power supply, which makes them low.

| What | Result |
|---|---|
| CPU | 2.4 GHz stock, 3.1 GHz sustained overclocked (`arm_freq=3100`, big cooler, fan driven by the kext) |
| Geekbench 7, 3.4 GHz, fan at full speed | [936 single-core, 2097 multi-core](https://browser.geekbench.com/v7/cpu/1140590). Only 3 % more than at 3.1 GHz. A 30 minute render with the GPU at 1.4 GHz as well switched the Pi off, so this is a setting for benchmarks. |
| Geekbench 7, stock, fan off | [728 single-core, 1777 multi-core](https://browser.geekbench.com/v7/cpu/1140693) |
| Desktop, 120 Hz monitor | up to 120 fps, best case, seen by a tester. Our own test screen stops at 60 Hz. |
| GPU blit (TFU) | 3.2 to 3.4 GB/s |
| SkyLight shaders | 33 of 33 compile through `malum-air2v3d` |
| SD card | 55 to 59 MiB/s reading files with the desktop running. The driver's own raw read test at startup gave 82 to 83 MiB/s. |
| NVMe, large files | Up to 893 MB/s reading, 826 MB/s writing. [How we measured it](#nvme) |
| NVMe, 4 KB random reads | 12,700 a second one at a time, 85,100 with 8 at once, 162,900 with 32 |
| Ethernet | 941 Mbit/s one way, about 910 Mbit/s each way at once |
| Wi-Fi | 113 to 135 Mbit/s, WPA2 |
| Instruction traps during boot | about 1.7 million, down from about 59 million, now that corecrypto's PAC instructions are rewritten instead of emulated on every call ([details](../core/kernel/README.md#preserving-the-userspace-corecrypto-self-test-on-26b131)) |

## Taken back

- **GPU compute, 246 and 296 GFLOPS.** That is more than the GPU can do: 16 QPUs reach 128 GFLOPS at 1.0 GHz and
  153.6 at 1.2 GHz. The test did less work than it counted.
- **3D benchmark, 226 FPS at 720p and 116 FPS at 1080p.** It timed 60 and 30 frames, a fraction of a second, with
  shaders an old version of the plug-in had built in. The plug-in no longer has them.

Both come back when a corrected test has run on a Pi. This is a frame of the 3D benchmark, drawn by the Pi's GPU at the
time:

![A magenta ring, a textured cube and two spheres](assets/malum-v3d-3d-hw.png)

## Desktop frame rate

Frames per second that WindowServer put together at 1080p, before and after its render jobs on the desktop
picture were merged. All of it is from one boot on 2026-12-21, overclocked (`malum_perf_sustain=3100/1250`), with a
diagnostics build of the Metal plug-in that switches the change on and off. Each number is one run of 8 seconds,
old and new in turn.

| Workload | Before | After |
|---|---|---|
| 200 moving Core Animation layers | 45.0, 53.4 | 58.7, 58.7, 57.2 |
| The same under a blurred view | 30.0, 29.6 | 42.6, 45.1 |
| Scrolling a long page in Safari | 45.2 | 41.4, 53.4 |
| A window redrawn with Core Graphics | 59.2, 57.6 | 55.1, 59.8 |
| Dragging a window | 26.8, 24.2 | 29.6, 29.6, 27.7 |

Core Graphics shows no gain, and scrolling varies too much between runs to say how much it gained. The first scroll
run (9.7 before the change) is left out because Safari was still starting. Dragging a window is the slowest case and
doesn't reach 60.

## Minecraft: Java Edition

26.4.1 with Sodium, Pure Metal and other performance mods, render distance 8, in a window of 854×480, on a Pi overclocked
to 3.1 GHz with the GPU at 1.2 GHz: 43 frames a second on average, 27.5 in the slowest 1 %. One run on 2026-12-22, a
flight through a fixed scene. We changed Pure Metal so that it accepts the Pi's GPU, and that version isn't published yet.

## NVMe

Samsung PM991, 512 GB, PCIe Gen 3 x1, on a Raspberry Pi 5 with 8 GB, macOS running from the same drive, 27 December 2026. Each number is
the median of three runs of 30 seconds. The programs read and wrote an 8 GB file with caching off (`F_NOCACHE`), and every
write test ends with a full flush to the drive (`F_FULLFSYNC`). The Pi ran at 3.1 GHz (stock is 2.4 GHz) with a cooler.

4 KB random reads:

| At once | Reads a second | Half are faster than | 99% are faster than | 99.9% are faster than |
|---|---|---|---|---|
| 1 | 12,700 | 0.08 ms | 0.11 ms | 0.13 ms |
| 4 | 47,200 | 0.08 ms | 0.13 ms | 0.15 ms |
| 8 | 85,100 | 0.10 ms | 0.14 ms | 0.17 ms |
| 16 | 133,600 | 0.12 ms | 0.20 ms | 0.26 ms |
| 32 | 162,900 | 0.17 ms | 0.43 ms | 0.59 ms |
| 64 | 162,100 | 0.19 ms | 0.76 ms | 8.13 ms |

- **Large files:** 880 MB/s reading, 826 MB/s writing, 1 MB at a time, four at once (one at a time: 824 and 777 MB/s).
  Reading one long stream reached 893 MB/s in a later run.
- **4 KB random writes:** 5,800 a second one at a time, 17,100 with 8 at once. With a flush after every single write: 545.
- **Under load:** while another program writes 660 MB/s, half of the 4 KB reads take less than 0.22 ms and 99.9% less than 3.6 ms.
  The slowest took 7.3 ms.
- **Not good yet:** with 32 or 64 reads at once, single reads sometimes take far longer. The slowest took 0.14 and 0.39 seconds.

A second Pi, another drive or Gen 2 will give other numbers. We haven't compared this drive with Pectin or Linux.
