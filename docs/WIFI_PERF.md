# Wi-Fi speed

This covers the default Wi-Fi driver: `wifi_sdio_bcm2712.cpp`, `wifi_sdio_dat1.cpp`, `cyw43455_link.cpp` and
`wifi_native_boot.cpp`. Three of the options below are on by default.

**Target:** faster than Linux on the same Pi 5, which published tests put at about
[217 Mbit/s](https://www.tomshardware.com/news/raspberry-pi-5-wi-fi-faster) at 5 GHz.

## The SDIO link

An earlier version of this page said that 50 MHz High-Speed (200 Mbit/s on the wire) is the most the Pi 5 can do,
because the board has no 1.8 V switch. That was wrong. 217 Mbit/s of real traffic does not fit in it.

| Source | What it says |
| :--- | :--- |
| Pi 5 firmware device tree, `mmc@1100000` (C0 and D0) | `sd-uhs-ddr50`, 4 bits, no `sd-uhs-sdr50`, no `sd-uhs-sdr104`, no `vqmmc-supply` |
| CYW43455 datasheet (002-15051) | SDIO 3.0 with DDR50 at 50 MHz and SDR104 up to 208 MHz. The UHS modes use 1.8 V signalling. The I/O rail may be 1.8 to 3.3 V |

There is no voltage switch because the I/O rail is fixed. DDR50 does not need one here: the board maker declares
it for this wiring.

| Mode | On the wire | Pi 5 onboard radio |
| :--- | :--- | :--- |
| High-Speed / SDR25, 50 MHz | 200 Mbit/s | fallback, or `malum_wifi_fast` without bit 1 |
| DDR50, 50 MHz, both edges | 400 Mbit/s | default |
| SDR50, 100 MHz | 400 Mbit/s | not declared for this board, and no faster than DDR50 |
| SDR104, up to 208 MHz | 832 Mbit/s | the chip has it, the board does not declare it. Not attempted |

The radio's highest rate is 433.3 Mbit/s (one stream, 80 MHz, 256-QAM). 802.11 overhead usually leaves 65 to 75%
of that for TCP, so DDR50 is not expected to be the limit.

At every start the driver logs what the chip and the host report (`SDIO modes:`). With DDR50 on, it first moves
64 KiB of test data each way through the chip's RAM, then loads the firmware, which is also read back and
compared. If either fails, the link goes back to 50 MHz High-Speed. A data error later restarts the radio without
DDR50 until the next boot.

## Options

`malum_wifi_fast=<sum>` in the boot arguments. Without it the sum is 13: DDR50, the DAT1 interrupt and no sleep under
load. `malum_wifi_fast=0` turns everything off, which is how the driver worked before.

| Value | Option | Without it |
| ---: | :--- | :--- |
| 1 | DDR50 | 50 MHz High-Speed |
| 2 | ADMA2 for transfers of 512 bytes and more | the CPU copies every word from the FIFO |
| 4 | The worker sleeps until the chip raises DAT1 or macOS queues a packet | it polls every 1 ms |
| 8 | No sleep while frames are moving, FIFO copies without a barrier per word, one bus command per sent frame, and received frames handed to macOS in groups of up to 32 | 1 ms sleep after at most 32 frames, two commands per full-size frame, one hand-over per frame |
| 16 | Block Ack receive window of 64 frames | the firmware's default, which is logged |
| 32 | 802.11 power save off | the firmware's default, which is logged. On the Pi 5 it is already off, so this changes nothing there |
| 64 | 2048 packet buffers shared with macOS | 512. Worth trying only if `MalumWifiRxNoBuffer` counts up |
| 128 | Packets marked as voice, video or background go into the radio's own queues for them (RFC 8325) | everything is best effort |

255 turns on everything. When sending, 32 frames of 1500 bytes per pass and a sleep of at least 1 ms cost a good
part of the bus time, so option 8 matters even with a faster link.

Measured on one Pi 5 with iperf3 over TCP, 5 GHz, 80 MHz channel, signal -58 dBm, one boot per row, median of up to
five runs of 10 s. The other end was a PC on the same Wi-Fi, so every packet crossed the air twice:

| `malum_wifi_fast` | Down, Mbit/s | Up, Mbit/s |
| ---: | ---: | ---: |
| 0 | 84 | 66 |
| 8 | 102 | 98 |
| 14 | 118 | 99 |
| 15 | 134 | 116 |
| 13 | 140 | 111 |
| 31 | 82 | 108 |

15 adds DMA to 13. The two differ by less than the runs of one boot do, so DMA stays off. 31 adds the
larger receive window, which made receiving slower here. DDR50 passed its link check and stayed on during the run. The
delay under load was not measured, and neither was 13 together with the 15 tries below: these boots had the firmware's
own retry limits.

Already in the driver: receive aggregation on the SDIO bus (glomming, up to 32 KiB), and no lock held while
waiting for transmit credits. Not there: transmit glomming. The frame format is not in any public document we
have, so it is not implemented.

## Lost frames

The firmware gives up on a frame after 7 tries (6 for long ones). On a Pi 5 in a busy home
that lost 1 to 3% of all pings: 8 to 21 of 800 in six runs. Every lost ping was one frame
in the firmware's own count of frames given up, and none was lost inside the Pi. Leaving out scans, Bluetooth,
coexistence and the noise query changed nothing. Sending at 24 Mbit/s lost 2 of 800, and 15 tries lost none.

So the driver asks for 15 tries for both limits. The limits in use are in the I/O registry as `MalumWifiShortTries`
and `MalumWifiLongTries`. `malum_wifi_diag=4` leaves the firmware's values, for comparison. The firmware has no
separate limit for aggregated frames (`ampdu_retry_limit` is refused).

The cost shows only when nothing gets through. The random wait doubles with each try up to 1023 slots of 9 us, so a
hopeless frame holds the queue for about 50 ms instead of about 10 (calculated). In the test the slowest ping took
60 ms with either limit and the mean stayed at 4 ms. TCP slows down after a lost frame but hardly notices a late one,
so the higher limit helps on a weak link too. An access point that is gone is noticed by its missing beacons, which
does not depend on the limits.

## Delay

One thread owns the SDIO bus. Anything that keeps it waiting delays every packet.

* **Scans.** macOS scans in the background while connected. A full passive scan visits 36 channels for about 110 ms
  each. Traffic used to stop until it was over; now it goes on whenever the radio is back on its own channel. The
  time on the other channels remains, and so do pings of up to about 110 ms during a scan. A scan ends early when
  macOS asks to join, leave or switch Wi-Fi off.
* **Questions to the firmware** (signal, noise, rate) are asked one at a time, 200 ms apart, and the first
  millisecond of each is spent checking for the answer instead of sleeping.
* **Requests from macOS** wake the thread when option 4 is on, instead of waiting for its next look.

## Counters

The Wi-Fi interface in the IORegistry has `MalumWifi...` counters, refreshed once a second:

    ioreg -r -c MalumCYW43455Infrastructure -d 1 -w0 | grep MalumWifi

`Restarts` and `LinksLost` should stay 0. `RxNoBuffer` and `RxRefused` are received frames that were lost between the
driver and macOS. `TxBlocked` is how often the chip had no room for a frame. `FastInUse` shows which options are
really in effect after the link checks.

## Transmit power and rate in macOS

macOS shows the firmware's transmit power setting, but never more than the board's calibrated maximum from the NVRAM
file (`maxp2ga0`, `maxp5ga0`). The real output can be lower: it also depends on the rate, the country and the
temperature. The driver only reads these values. MCS index, streams and guard interval are those of the last frame.

## Joining

A join first looks only on the channels where macOS last saw the network, then on all channels by listening, then on
all channels where the country rules allow sending, asking for the network by name. The last step is what finds a
hidden network. Channels with radar detection are only ever listened to.

WPA3-Personal is written but off until it has been tried on a Pi: `malum_wifi_wpa3=1` turns it on. The kext does the
password exchange (SAE, both ways of turning the password into a curve point), the firmware only carries its frames.
Management frames are then protected. macOS decides whether a mixed WPA2/WPA3 network is joined with WPA2 or WPA3.
Without the option WPA3-only networks are refused at once and mixed ones are joined with WPA2. If macOS hands over
the password itself for a WPA2 join, the driver makes the WPA2 key from it. A WPA3 connection does
not roam by itself: when the access point changes, the network is joined again. Password identifiers are not supported.

Not there yet: WPA-TKIP, 802.1X, and moving to a stronger access point of the same network without a new join.

## Radio settings that are left alone

Transmit power, country and calibration come from the board's NVRAM file and the CLM file. The driver checks that
the CLM loaded. It does not change the power limits. The 5 GHz channels that need radar detection are scanned
passively and left to the firmware. `btc_mode`, the Wi-Fi and Bluetooth coexistence setting, comes from the NVRAM
file and is logged.

## Bluetooth

The UART runs at 3 Mbaud, which is more than Bluetooth EDR's 2.1 Mbit/s. The chip accepts up to 4 Mbaud, but the
96 MHz UART clock divided by 16 gives 6, 3 or 2 Mbaud, not 4.

The driver fills the UART's whole transmit FIFO at a time and works from its interrupt (GIC SPI 276, the
`/arm-io/bt-uart` node that `malum_pack.py` adds). If the interrupt fails its test at start, or the image has no such
node, it polls. `malum_bt_irq=0` forces polling.

`ioreg -r -n BLTH -l` shows what the controller reports about itself (`MalumHci*`, `MalumLe*`: the status byte, then the
return parameters as the Bluetooth specification lists them), the UART's error counters, and the commands from macOS that
the controller refused (`MalumHciRefused`: 16-bit opcode, 16-bit status, 32-bit count, little-endian). macOS gets the
controller's own answers; only the chip number is replaced.

With the pinned firmware the controller reports LE features `0x0800003f`: data length extension, but no 2M or Coded PHY,
no extended advertising and no address resolution in the controller.

A kext built with `MALUM_BT_TEST=1` measures the UART at start: the controller loops 512 packets back, once with
interrupts and once polling. The result, in kB/s each way, is in `MalumUartTestInterrupts` and `MalumUartTestPolling`;
0 means packets were lost or changed.

## The older driver

`malum_wifi=legacy` (`sdio_bcm2712.cpp`, `wifi_bcm43455.cpp`) stays at 50 MHz High-Speed with CPU copies and
polling. It is kept for comparison only.
