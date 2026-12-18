# UART debugging

Malum writes its boot log to a serial port at 115200 baud, 8N1, no flow control. Which port it uses
and how much it logs are fixed when the kernel is packed. `cmdline.txt` on BOOT only names the root
partition.

## Capture a boot log

1. With the Pi off, connect a 3.3 V USB serial adapter, for example the
   [Raspberry Pi Debug Probe](https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html),
   to the port the kernel was packed for (see below).
2. On the other computer, set the serial terminal to **115200 baud, 8N1, no flow control**. Start
   recording before you power on the Pi.
3. For the firmware's own messages before the kernel starts, keep
   [`uart_2ndstage=1`](https://www.raspberrypi.com/documentation/computers/config_txt.html#uart_2ndstage)
   in `BOOT/config.txt`. `config/pi5-usb.txt` and `config/cm5-nvme.txt` set it. Set it to `0` to
   turn those messages off. [Changing BOOT later](INSTALL.md#changing-boot-later) says how to edit
   the file.

## Choose the port

| Packed with | Port | Wiring |
| --- | --- | --- |
| `--console rp1` (default) | RP1 UART0 on the 40-pin header | Pin 8 (GPIO14, TX) to the adapter's RX, pin 10 (GPIO15, RX) to its TX, pin 6 to GND |
| `--console debug` | The 3-pin debug connector (J14) | The Debug Probe's 3-pin JST cable. It needs `BOOT_UART=1` in the bootloader config; check with `rpi-eeprom-config`. |

`--console` is an option of `malum-xlate/malum_pack.py`. To change the port, repack the kernel and
copy the new `kernel_2712.img` to BOOT. The rp1 console uses GPIO14 and GPIO15, so they are not free
for other uses. [malum-xlate/README.md](../malum-xlate/README.md#booting-from-raspberry-pi-os-with-tryboot)
has the Debug Probe colours.

## How much is logged

The packer always passes `debug=0x14e serial=3 -v` to XNU, so the macOS log is verbose: the kernel
log, then early userspace. There is no brief mode yet. Pectin picks its log level with `console=`
and `quiet` in `cmdline.txt`. Malum ignores both; keep `root=PARTUUID=...` in that file unchanged.

Verbose output costs boot time, because the kernel waits for the UART at 115200 baud.
[BOOT_PROFILE.md](BOOT_PROFILE.md) puts the serial traffic in early userspace at about 1.2 to 2.0 s.

This guide follows Pectin's `docs/uart.md` (github.com/Cosmo/pectin, `f49f198`) by Cosmo.
