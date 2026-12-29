# UART debugging

Malum writes its boot log to a serial port at 115200 baud, 8N1, no flow control. Which port it uses
is fixed when the kernel is packed. `cmdline.txt` on BOOT names the root partition and can turn the
macOS log off with `quiet` (see [How much is logged](#how-much-is-logged)).

## Capture a boot log

1. With the Pi off, connect a 3.3 V USB serial adapter, for example the
   [Raspberry Pi Debug Probe](https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html),
   to the port the kernel was packed for (see below).
2. On the other computer, set the serial terminal to **115200 baud, 8N1, no flow control**. Start
   recording before you power on the Pi.
3. For the firmware's own messages before the kernel starts, keep
   [`uart_2ndstage=1`](https://www.raspberrypi.com/documentation/computers/config_txt.html#uart_2ndstage)
   in `BOOT/config.txt`. `boards/raspberry-pi-5/config/pi5-usb.txt` and `boards/raspberry-pi-5/config/cm5-nvme.txt` set it. Set it to `0` to
   turn those messages off. [Changing BOOT later](INSTALL.md#changing-boot-later) says how to edit
   the file.

## Choose the port

| Packed with | Port | Wiring |
| --- | --- | --- |
| `--console rp1` (default) | RP1 UART0 on the 40-pin header | Pin 8 (GPIO14, TX) to the adapter's RX, pin 10 (GPIO15, RX) to its TX, pin 6 to GND |
| `--console debug` | The 3-pin debug connector (J14) | The Debug Probe's 3-pin JST cable. It needs `BOOT_UART=1` in the bootloader config; check with `rpi-eeprom-config`. |

`--console` is an option of `boards/raspberry-pi-5/boot/malum_pack.py`. To change the port, repack the kernel and
copy the new `kernel_2712.img` to BOOT. The rp1 console uses GPIO14 and GPIO15, so they are not free
for other uses. [core/kernel/README.md](../core/kernel/README.md#booting-from-raspberry-pi-os-with-tryboot)
has the Debug Probe colours.

## How much is logged

The packer passes `debug=0x14a serial=3 -v` to XNU, so by default the macOS log is verbose: the
kernel log, then early userspace.

To turn it off, add the word `quiet` to `cmdline.txt` and keep `root=PARTUUID=...`:

```text
root=PARTUUID=... quiet
```

Stage-1 reads the firmware's `/chosen/bootargs`, which is this file, before macOS starts. When it
finds `quiet` it changes `serial=3` to `serial=0`, prints
`[PI5-SILICON-M27] cmdline.txt says quiet: XNU serial console off (serial=0)` and stops there: the
Stage-1 and EL2 lines before it still appear, macOS writes nothing more to the UART, and `-v` still
shows the log on the screen. Remove `quiet` to get the full log back; no repack is needed. A kernel
packed with its own `serial=` in `--extra-args` ignores `quiet` and says so when it is packed.
`console=` in `cmdline.txt` is still ignored; the port is the one chosen at pack time.
After the edit, `cmdline.txt` no longer matches the hash that `malum-install.json` recorded.
Stage-1 also mixes numbers from the board's RNG200 into `/chosen/random-seed` at every boot, because the
packer draws that seed only once per image. One line says whether it did; if not, the packed seed stays.

Verbose output costs boot time, because the kernel waits for the UART at 115200 baud.
[BOOT_PROFILE.md](BOOT_PROFILE.md) puts the serial traffic in early userspace at about 1.2 to 2.0 s.

## After a kernel panic

The kernel writes its report to the serial port, also with `quiet`. Then the Pi restarts by itself:

- 20 seconds after the report.
- 5 minutes after it, from the third panic in a row on. In a row means that each start lasted less than
  10 minutes. A restart, turning the Pi off, or a power cut begins the count again.

The report is only on the serial port. The screen keeps its last picture until the restart, and macOS doesn't
save the report.

Up to v0.3.6 the Pi stayed in the panic until the power was cut. The setting for it is inside `kernel_2712.img`,
so a newer kernel brings the new behaviour, and nothing in `cmdline.txt` or `config.txt` has to change.

What the packed `debug=0x14a` asks of macOS 27.2.1 (XNU's `osfmk/kern/debug.h`):

| Bit | Name | In the packed kernel |
| --- | --- | --- |
| `0x002` | `DB_PRT` | The panic report goes to the serial port even when the serial console is off |
| `0x008` | `DB_KPRT` | The same for `kprintf()` |
| `0x040` | `DB_ARP` | Network debugger; nothing here uses it |
| `0x100` | `DB_LOG_PI_SCRN` | No effect, it is obsolete |
| `0x004` | `DB_NMI` | **Left out.** With it and SIP off, the kernel waits in a panic for a debugger instead of restarting |

## When macOS freezes

If macOS stops completely, without a panic, the Pi's hardware watchdog restarts it. That is the case when

- no processor core takes an interrupt for 15 seconds, or
- kernel threads don't run for 2 minutes although interrupts still arrive.

A busy Pi does neither. If only the desktop, a program or a drive hangs, the watchdog does nothing. It writes no
report; the serial port has the last lines before the freeze. It starts when the kernel has found the startup disk.

To see whether it runs, look for `[malum:watchdog] on` on the serial port, without `quiet`. `dmesg` usually doesn't have
the line: it comes so early that newer lines have pushed it out by the time you can log in.

`malum_watchdog=0` in `cmdline.txt` turns it off. A kernel debugger that stops the Pi needs that.

This guide follows Pectin's `docs/uart.md` (github.com/Cosmo/pectin, `f49f198`) by Cosmo. The
`quiet` switch follows Pectin's runtime console selection (`f2e29a0`). `debug=0x14a` follows its `dd06800e`,
and the interrupt that feeds the watchdog its `f1f70b59`.
