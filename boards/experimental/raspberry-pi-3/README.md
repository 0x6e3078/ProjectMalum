<!-- SPDX-License-Identifier: MIT -->
# Raspberry Pi 3 Model B (experimental)

Owner [@msfbeast](https://github.com/msfbeast). This step of [#115](https://github.com/Cam396/ProjectMalum/issues/115)
boots the macOS 27.2.1 (26B131) vma2 restore RAM disk to a single-user shell.
QEMU models four CPUs. Only CPU 0 runs XNU. No guest SD writes, USB input or desktop.
Typing on a real Pi 3 has not been tested for this port. The HDMI console is output only.

## Reproduce the shell

Run from the repository root with a local restore IPSW. Tested with Python 3.11.8,
Apple clang 21 and QEMU 11.1.2 on macOS. See the [input guide](../../../core/kernel/README.md#preparing-the-kernelcache-from-a-local-ipsw).
Keep the extracted files and boot images private.

```sh
export MALUM_WORK_DIR="$PWD/build/pi3" MALUM_TOOLS=clang
boot=boards/experimental/raspberry-pi-3/boot
python3 core/kernel/extract_ipsw.py /path/to/UniversalMac_27.2.1_26B131_Restore.ipsw --ramdisk
python3 "$boot/pi3_el1_shim.py"
python3 "$boot/boot_vma2_pi3_qemu.py" --timeout 120
```

Each run saves serial.log and SHA256SUMS under build/pi3/boot-*. The check waits for a root
prompt, runs uname, lists /, verifies hw.ncpu and hw.activecpu are both 1, and waits for the
prompt again. The revision printed by QEMU is simulated. The restore environment logs
missing shared-cache and service warnings. A shell does not establish normal system startup.

```sh
python3 tests/test_pi3_shell.py
python3 core/kext/build_malum_kext.py --board raspberry-pi-3 --experimental --compile-only --synthetic-kpi --build-dir build/pi3/kext
```

With clang and qemu-system-aarch64 installed, the test suite also boots small synthetic
payloads without Apple inputs: `pi3_traps.S` checks guest register readback, a live
block-to-table remap, recycled shadow tables, page fault forwarding and retry for kernel atomics,
PAR_EL1 preservation on rejection and success, writable atomic tracking under EL2, the atomic HVC (including full-width IPA checks)
and both synchronous exception vectors; `pi3_vgic_qemu.c` exercises `vgic_bcm2837.c`
with the virtual timer alone, unexpected local sources alone and both together.
Host C tests model D-cache clean/barrier ordering for fresh and recycled shadow pages
and interrupt masking, including a mailbox arriving during the handler. Only these synthetic tests use
semihosting to report exit status. QEMU and host models cannot prove physical A53 cache ordering.

The driver entry is compile-tested separately. The RAM disk needs no injected driver.
Its EL1 trap handler and erratum veneers occupy 16 KiB at 0xfffffe0008d68000 in RX2.
The build rejects far_text sources on this board. The normal RX entry at
0xfffffe0008d88000 stays available.

## Hardware verification

On a Pi 3 Model B (revision 0xa02082), build `e930e6b7b6f2` displayed
`localhost:/ root#` over HDMI. The recording starts on the firmware splash.
Only QEMU has been tested with shell commands. This hardware run predates the
exception forwarding, register trapping, block split and atomic range fixes.

With bootcode.bin, start_cd.elf and fixup_cd.dat in a local firmware directory,
`python3 "$boot/build_sd_pi3.py" --console screen --firmware /path/to/firmware --out build/pi3/hdmi`
prepares files only. Use a new output folder. The builder checks all three files against the
pinned firmware revision below and publishes the folder only after a successful build. Record a continuous shot from power-on through the build commit,
firmware board revision and shell prompt. Use a clean checkout and rebuild both stages
before recording.

## Sources and limits

The starting point is the MIT-licensed [Pumila single-core tree at 66de8f0](https://github.com/msfbeast/pumila/tree/66de8f08825b163cf621d1380e757e00918e619d/malum-xlate/pi3).
The table records the source of each change and the limits of the available development history.

| Change | Source and review |
| --- | --- |
| Shared ARMv8.0 support | [#129](https://github.com/Cam396/ProjectMalum/pull/129) changes Malum's instruction translation, atomics, PAN and FP16 handling. It removes an unused translation helper. No shadow page-table, fault retry or TLB invalidation changes. |
| EL2 entry, shadow MMU, layout and virtual interrupts | Pumila's original single-core implementation. The virtual interrupt controller retains [Pumila’s GICD_IIDR](https://github.com/msfbeast/pumila/blob/66de8f08825b163cf621d1380e757e00918e619d/malum-xlate/pi3/vgic_bcm2837.c#L99) and [GICC_IIDR](https://github.com/msfbeast/pumila/blob/66de8f08825b163cf621d1380e757e00918e619d/malum-xlate/pi3/vgic_bcm2837.c#L139). These are synthetic guest IDs. The available history gives no earlier source for the values. After an EL2 data abort on the Pi, the shadow MMU gained bounds and alignment checks before walking guest tables. EL2 now prints the build and firmware board revision and stops on an unhandled system register trap. |
| LSE, vector and crypto helpers | Pumila’s EL1 trampoline now branches directly to XNU and checks EL2’s atomic status before changing the saved frame. The crypto implementation cites the Arm architecture pseudocode. Its original comparison test is [in Pumila](https://github.com/msfbeast/pumila/blob/66de8f08825b163cf621d1380e757e00918e619d/tests/test_pi3_crypto.c). |
| Kernel and userspace traps | Pumila's injector and Cortex-A53 erratum 843419 workaround. This port checks the input digest and RX2 allocation and adds pi3_el0.c using Malum's saved-state ABI and Pumila's operation helpers. |
| Firmware, UART and HDMI | Pumila's bcm2837_hw and SD boot builder. The original work consulted Malum's malum_pack.py, Raspberry Pi boot and UART documentation, [armstub8.S](https://github.com/raspberrypi/tools/blob/master/armstubs/armstub8.S) and the [mailbox properties](https://github.com/raspberrypi/firmware/wiki/Mailbox-property-interface). The [LCDWiki display page](https://www.lcdwiki.com/5inch_HDMI_Display) and [LCD-show](https://github.com/goodtft/LCD-show) were consulted for numeric settings (800×480 at 60 Hz, CVT parameters, group 2, mode 87, hotplug, drive and boost). The builder writes its own firmware configuration. No LCD-show installer code or prose is included. The earlier 5×7 bitmap has been removed. |
| Boot lettering | Original MIT stroke lettering in boot_glyph.h. A two-pixel pen traces paths in each 12×16 cell. No external font file or generator is used. tests/pi3_glyph.c checks all byte values and case folding. |
| Board build and verification | New board manifest and driver entry use Malum's build and KPI contracts. The QEMU launcher and host tests adapt Pumila's launcher and tests/test_pi3_sd.py. Serial command checks, image hashes and slot regression tests are new. |

The firmware used for testing matches [raspberrypi/firmware 12eeaa1](https://github.com/raspberrypi/firmware/tree/12eeaa12865869b07db760f4bbb7507ec6f1976c/boot).
Firmware and Apple images are local inputs only.

The recorded Linux and QEMU source lookups for multicore mailboxes and page faults
postdate 66de8f0. This port excludes Pumila's 9df4c40 multicore changes, ebf33b4
shared tables and 3f1091f refetch fixes. SD storage, USB and VideoCore work are
also excluded. This review traces the available history, without claiming a clean-room implementation.

* The shadow MMU has 256 root slots. Switching away from a root does not reclaim it.
  EL2 reclaims an inactive root when it detects reuse of its guest page. A long session
  can exhaust the slots and stop with `OUT OF SHADOW ROOTS`.
* The board links Malum's shared shim with the ARMv8.0 options from #129.
  The EL0 adapter uses the saved-state ABI in core/kernel/el0_translate.h and Pumila's
  atomic and SIMD register helpers. It handles aligned, normal-memory accesses on one
  core only. Do not enable secondary cores with this mapping lifetime assumption.
* This uses Malum's experimental kernel patches and inherits their security limitations.
  The Cortex-A53 lacks PAN and UAO. Returning the PAN bit expected by XNU gives no hardware
  protection. The software crypto instruction fallback is not constant time.
  Use an isolated test environment without sensitive data.
