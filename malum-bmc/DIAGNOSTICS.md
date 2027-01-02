# Experimental GPIO diagnostics

This optional extension separates board observation from power control. It is not
a replacement for the UART, J2, or a properly isolated supply monitor. No new kernel
or NVMe code is enabled by this change.

## Pin contract (physical header pins, 3.3 V logic)

| Signal | Pico pin / GPIO | Pi 5 pin / GPIO | Direction |
|---|---|---|---|
| Heartbeat | 6 / GP4 | 11 / GPIO17 | Pi to Pico |
| Diagnostic request | 7 / GP5 | 13 / GPIO27 | Pico low or high impedance; Pi input with pull-up |
| Extra common ground | 8 / GND | 14 / GND | Ground |
| Marker | 9 / GP6 | 15 / GPIO22 | Pi to Pico |
| Trace A | 10 / GP7 | 16 / GPIO23 | Pi to Pico |
| Trace B | 11 / GP8 | 18 / GPIO24 | Pi to Pico |

Do **not** connect a voltage rail or 5 V to a GPIO. Disconnect power from both
boards before wiring. Verify pin numbering, end-to-end continuity, no shorts,
and correct direction before energizing. Bare direct connections do not guarantee
isolation when either board loses power; use a properly rated isolation or buffering
circuit for independent power sequencing or unattended hardware. The optional
GP3 power-sense circuit is separate. Leave it disabled when absent.

In the current ten-wire firmware (`firmware/config.py`), `EXPANSION_ENABLED`, `EXPANSION_REQUEST_ENABLED`, `EXPANSION_TRACE_ENABLED`, and `LINK_ENABLED` are `True` by default, while `PWR_SENSE_ENABLED` and `AUTO_RESTART_ENABLED` are `False`. If you are using only the four base wires, set `EXPANSION_ENABLED = False` before flashing. The Pico never drives GP5 high, and no diagnostic input automatically triggers a power action unless `AUTO_RESTART_ENABLED` is turned on.

## Bring-up

1. Save the running Pico firmware and configuration; do not overwrite Wi-Fi
   credentials or local settings. Copy the new modules from the firmware directory.
   With expansion still disabled, test UART, status and explicit J2 button operation.
2. On Malum, turn on the RP1 header service with `malum_header=1` in `cmdline.txt`, then build and run the target tool as root:
   ```sh
   clang -O2 -Wall -Wextra -Werror malum-bmc/target/malum-bmc-signals.c \
       -framework IOKit -framework CoreFoundation -o malum-bmc-signals
   sudo ./malum-bmc-signals --check
   sudo ./malum-bmc-signals --monitor
   ```
   The inventory check does not drive GPIOs and reports whether RP1 edge
   interrupts are active. Claims are exclusive through the existing driver. The
   monitor owns only GPIO17/27, prefers hardware `RP1Watch`/`RP1Edges`
   interrupts (falling back cleanly to 50 ms `RP1Read` polling when interrupts
   are offline), and emits JSON on stdout; route stdout to the desired
   diagnostic log. A request is acknowledged only by the target's
   diagnostic_request event, not by the Pico reporting a pulse. A low line at
   startup does not count as a request. Stop with SIGINT/SIGTERM.
3. With `EXPANSION_ENABLED = True` (the default for the ten-wire harness), a ~500 ms toggle is
   observed at ~50 ms polling cadence. Two observed transitions are required for
   active; a stale/unknown heartbeat must not be called powered off. A high marker
   is latched as an observed electrical signal, not proof of an XNU panic.
4. `EXPANSION_REQUEST_ENABLED`, `EXPANSION_TRACE_ENABLED`, and `LINK_ENABLED` are also on by default in `firmware/config.py`. The five-wire data link (`LINK_ENABLED`) works over both USB and Wi-Fi. High-rate PIO `trace` capture still requires USB-only operation (when `WIFI_SSID` is set, trace capture stays off with `trace_requires_usb_only`).
5. From the host (replace PORT):
   ```sh
   python malum-bmc/host/pico_pi5_bmc.py --usb PORT diag status
   python malum-bmc/host/pico_pi5_bmc.py --usb PORT diag request --confirm
   python malum-bmc/host/pico_pi5_bmc.py --usb PORT diag trace --out capture.json
   python malum-bmc/host/pico_pi5_bmc.py --usb PORT diag cancel
   python malum-bmc/host/pico_pi5_bmc.py diag decode capture.json
   ```
   In a separate target session run `sudo ./malum-bmc-signals --marker-test`
   after arming a capture. It is a synthetic marker and toggle fixture, not a
   panic or a storage benchmark. Clear the marker with `diag panic-clear` after
   the test. Do not run a marker fixture concurrently with a real producer using
   those GPIOs.

## Capture semantics

An RP2040 state machine samples GP7/GP8 together at nominal 1 MHz using a two-
instruction loop. DMA drains the RX FIFO into an 8 KiB maximum buffer: 32,768
samples or a 32.768 ms window. No per-edge Python callbacks, no Pi-side polling
needed for capture, and no trace streaming during the window. The capture starts
immediately or on a low-to-high A transition; the host fetches 128-word chunks
after capture. Sample index, not USB arrival time, is the timebase. Fractional
divider jitter, GPIO synchronizers, cable signal integrity and the RP2040 clock
must be characterized on hardware. Sub-microsecond pulses can be missed. An RX
stall, DMA error, timeout or incomplete transfer invalidates the entire capture.

The USB protocol uses request `id` correlation, a nonblocking capture start,
status polling, optional `diag_trace_cancel`, explicit capture IDs, bounded
request sizes and a versioned diagnostic status schema. PIO instruction memory
is removed and RX FIFOs drained on every capture exit, and BOOTSEL XIP polling
pauses while a trace capture is active. The raw encoding is little-endian 32-bit words with
16 two-bit samples (A bit 0, B bit 1), earliest sample in the least significant
bits. The decoder reports transitions; QD1 matching is opt-in. Only alternating
A/B toggles with the same single outstanding operation are valid for matching.
Concurrent I/O needs identity-bearing instrumentation or a different encoding;
do not infer latency distributions from arbitrary two-wire edge sequences.

Primary implementation references:
- [MicroPython v1.24 RP2 PIO](https://docs.micropython.org/en/v1.24.0/library/rp2.html)
- [StateMachine](https://docs.micropython.org/en/v1.24.0/library/rp2.StateMachine.html)
- [DMA](https://docs.micropython.org/en/v1.24.0/library/rp2.DMA.html)
- [RP2040 datasheet](https://datasheets.raspberrypi.com/rp2040/rp2040-datasheet.pdf)

## Validation and limits

Run the existing BMC test suite plus tests/test_bmc_diagnostics.py. Host checks
cover disabled pins, claims, stale observation, open-drain release on cancellation,
bounded DMA and read paths, errors, stalls and decoder ambiguity. The target
utility must be built with the macOS SDK. These checks do not establish board
electrical or timing behavior.

### Physical verification before any performance claim

- Validate powered/off/standby states independently (do not infer power from
  Ethernet or heartbeat alone), and GPIO continuity, level, direction and
  isolation. Confirm USB RPC and UART byte/panic capture under full 115200-baud
  traffic. Capture known low/high/toggle patterns with an independent pulse
  source or logic analyzer, repeat at varying phase, compare count and timestamps,
  intentionally exercise timeout and stalled/invalid capture paths.
- Start with baseline firmware and old wiring; preserve kernel/SSD/firmware,
  power, clock and benchmark hashes. Then run (1) wiring connected, diagnostics
  disabled; (2) monitor enabled; (3) trace capture actively running. Keep marker
  and request tests separate from performance runs. Distinguish capture from fetch.
- Use randomized AB/BA pairs with at least 20 pairs per workload, same SSD,
  temperature and clocks, no throttle, same data and run lengths. Use at least
  100,000 operations per run for p99.9; test 4K QD1, QD32, mixed foreground
  reads/background writes and sequential read/write separately. Preserve raw
  samples, SMART/checksum/fsync errors, maximum and frame stalls; report thermal
  difference and all failures. Do not claim universal zero overhead.
- For each workload/mode save a JSONL input to host/compare_bench.py. One line:
  pair (unique ID), order (AB/BA), candidate_mode (wired_disabled/monitor_on/
  trace_capture), control (kernel_sha256, ssd, workload, clock_config,
  benchmark_sha256), baseline and candidate objects each with ops, errors,
  throttled, temp_start_c, temp_end_c, throughput_mb_s, p50_us, p99_us, p999_us.
  The predeclared example margins are 1% throughput, 2% p50, 3% p99 and 5% p99.9;
  the script requires conservative one-sided bootstrap bounds within the margins,
  not merely a non-significant difference. Collect enough runs to resolve noise;
  reject mismatched experiments rather than dropping individual unfavorable pairs.

### Future kernel producers

The first version does not inject MMIO into a storage hot path or register an
XNU panic callback. Existing UART milestones/panic evidence remain the real
boot/panic sources. GPIO17's userspace heartbeat is only evidence that the
monitor and RP1 responded. GPIO22 is a generic latched marker until a safe
kernel producer is implemented. In a separately built diagnostic configuration,
consider compile-time-elided event hooks and explicit pin ownership through RP1.
The normal build must remain bit-for-bit identical for affected kernel objects.
RP1 is behind PCIe, so marker MMIO adds latency and can be unavailable during
controller failure; never depend on it for correctness or attempt unsafe MMIO
from a panic context. Use on-board A/B evidence before making claims about any
active trace instrumentation, and keep benchmark runs with all producer hooks off
for published performance numbers.
