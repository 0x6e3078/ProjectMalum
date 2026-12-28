# malum-bmc

Turns a Raspberry Pi Pico WH into a small BMC for bare-metal macOS 27.2.1 / XNU bring-up on a Pi 5 (`BCM2712`).
It sits on the Pi's UART and power button: it logs the console and flags panics, and it can power-cycle the Pi
through `J2`, soft or hard, even when XNU is hung. It also senses the 3.3 V rail, takes commands over USB or
Wi-Fi and blinks status in Morse. [`host/`](host/) has the CLI plus DHCP and TFTP servers for gigabit
netbooting (stdlib Python, no dependencies).

![Pico WH to Pi 5 wiring](wiring-diagram.png)

Wiring through the 40-pin header instead: [wiring-diagram-40pin.png](wiring-diagram-40pin.png). Where the J2
pads are under the Active Cooler: [j2-under-cooler-guide.png](j2-under-cooler-guide.png).

## Host tools

| File | What it does |
|---|---|
| [`host/pico_pi5_bmc.py`](host/pico_pi5_bmc.py) | CLI over USB or Wi-Fi: power cycling, UART tailing, panic detection and automated `boot-test` runs. |
| [`host/pi5_dhcp_server.py`](host/pi5_dhcp_server.py) | RFC 2131 DHCP server for netbooting a Pi 5 wired straight to the host. It only answers Raspberry Pi MAC OUIs. |
| [`host/pi5_tftp_server.py`](host/pi5_tftp_server.py) | RFC 1350/2348/2349/7440 TFTP server that serves `kernel_2712.img` and `config.txt` to the Pi 5 EEPROM over gigabit. |
| [`host/pi5_netdisk_server.py`](host/pi5_netdisk_server.py) | Serves a disk image to the Pi for `malum_netdisk`, with an optional copy-on-write overlay. It only binds to the direct cable's 192.168.77.x address. |
| [`host/pi5_grab_screenshot.py`](host/pi5_grab_screenshot.py) / [`host/pi5_hid_send.py`](host/pi5_hid_send.py) | Framebuffer screenshots and UDP HID injection. |

The experimental V3D 7.1.7 Vulkan ICD, the RCL/CSD hardware tests and the GPU clock/thermal tool are in
`drivers/v3d71/metal/`: [`MalumV3DVulkan.c`](../drivers/v3d71/metal/MalumV3DVulkan.c),
[`pi5v3d_rcl_test.c`](../drivers/v3d71/metal/pi5v3d_rcl_test.c) and [`pi5gpu.c`](../drivers/v3d71/metal/pi5gpu.c). The Metal
plug-in is [malum-metal](../drivers/v3d71/metal/README.md).

## Wiring

> [!CAUTION]
> Never drive `J2` push-pull `HIGH`, and never put 5 V on any Pico WH GPIO pin. `J2` (next to the USB-C and RTC
> battery connectors) has an internal 3.3 V pull-up from the Renesas DA9091 PMIC. Use open-drain (the default in
> `config.py`, `PWR_BTN_ACTIVE_HIGH_DRIVER = False`) or an NPN transistor / N-MOSFET. We strongly recommend the
> transistor: with it, unplugging the Pico WH never loads down `J2`.

Use the Pi 5 debug UART (`J14`, the 3-pin JST-SH between the micro-HDMI ports) if you can. The 40-pin header
works too, with `dtparam=uart0_console`.

| Signal | Pico WH pin | Pico WH GPIO | Pi 5 `J14` (recommended) | Pi 5 40-pin header |
| --- | --- | --- | --- | --- |
| UART TX (Pico → Pi 5) | 1 | GP0 (`UART0 TX`) | `J14` pin 3 (`RX`) | Pin 10 (`GPIO 15 / RXD0`) |
| UART RX (Pi 5 → Pico) | 2 | GP1 (`UART0 RX`) | `J14` pin 1 (`TX`) | Pin 8 (`GPIO 14 / TXD0`) |
| Common ground | 3 | GND | `J14` pin 2 (`GND`) | Pin 6 (`GND`) |
| Pi 5 power button | 4 | GP2 (`OPEN_DRAIN`) | `J2` round pad (`PWR_BTN`), and `J2` square pad to common `GND` | Same `J2` pads |
| Pi 5 3.3 V sense (optional) | 5 | GP3 (`IN`, `PULL_DOWN`) | 40-pin pin 1 (`3V3_SYS`) through a 10 kΩ series resistor | Same |

### Transistor on `J2`

This stops the Pico backpowering the Pi if the Pico's USB is unplugged.

```text
Pico WH GP2 (Pin 4) ──[ 1 kΩ ]──► Base (2N2222 / BC547 NPN)
                                   Collector ──► Pi 5 J2 Round Pad (PWR_BTN)
                                   Emitter   ──► Common GND (Pico Pin 3 & Pi 5 J2 Square Pad)
```

With an NPN transistor (or a 2N7000 N-MOSFET), set `PWR_BTN_ACTIVE_HIGH_DRIVER = True` in `firmware/config.py`.
Wired directly with no transistor, leave it at `False` (strict open-drain) and keep both boards powered together.

## Buttons

### Pi 5 `J2` power button, driven by the Pico

- Short tap (`250 ms`) while off: powers on and boots the Pi 5.
- Short tap (`250 ms`) while on: sends a power-button press to the running OS. Linux shuts down cleanly. On
  Malum, `pi5_pwrbtn` in [malum-kext](../drivers/README.md#pi-5-boot-arguments) decides what macOS gets.
- Long hold (`6,500 ms`, `PWR_HARD_OFF_MS`): the DA9091 PMIC's hardware power-off. It works even when XNU is
  deadlocked at EL1/EL2 with interrupts masked.
- `power cycle`: holds `J2` for 6.5 s, releases it for 1.8 s, then taps for 250 ms. That's a cold boot.

### Pico WH `BOOTSEL` button (read at runtime with `rp2.bootsel_button()`)

- Short tap (`< 1.2s`): blinks the Pi 5's state in Morse on the Pico LED. `ON`, `OFF`, or `PNC` if it saw a
  kernel panic on the UART.
- Double tap: a soft power-button tap (`250 ms`) on `J2`.
- Long hold (`>= 2.8s`): hard power-cycles the Pi 5 and blinks `RST`.

## Flashing the Pico WH

Takes about 60 seconds.

1. Download the MicroPython UF2 for the Raspberry Pi Pico W (`RPI_PICO_W-*.uf2`) from micropython.org.
2. Hold `BOOTSEL` on the Pico WH, plug it into your Windows PC over micro-USB, and drag the `.uf2` onto the
   `RPI-RP2` drive.
3. Optional: edit `firmware/config.py` for Wi-Fi HTTP access (`WIFI_SSID`, `WIFI_PASSWORD`, `API_TOKEN`) or the
   NPN driver mode (`PWR_BTN_ACTIVE_HIGH_DRIVER = True`).
4. Copy the firmware onto the Pico WH with `mpremote`:
   ```powershell
   pip install mpremote pyserial
   mpremote connect COM5 fs cp firmware/config.py :config.py
   mpremote connect COM5 fs cp firmware/main.py :main.py
   mpremote connect COM5 reset
   ```

## Using it

Scripts and agents drive it with the same commands you'd type, and `boot-test` hands back JSON.

```powershell
# Pi 5 power state, UART byte count, panic counter and Wi-Fi IP
python host/pico_pi5_bmc.py --usb COM5 status

# Cold power-cycle the Pi 5 (works even if XNU is hard-hung)
python host/pico_pi5_bmc.py --usb COM5 power cycle

# Follow the Pi 5 kernel serial console
python host/pico_pi5_bmc.py --usb COM5 uart tail --follow

# copy the kernel into the TFTP root, hard reboot, wait for "MALUM-" (bail on panic)
python host/pico_pi5_bmc.py --usb COM5 boot-test --tftp-src kernel_2712.img --tftp-dst \\wsl$\Ubuntu\srv\tftp\kernel_2712.img --wait "MALUM-" --stop-on-panic --log-out pi5-boot.log

# Blink a Morse message on the Pico WH LED (USB or Wi-Fi HTTP)
python host/pico_pi5_bmc.py --usb COM5 morse "OK"
python host/pico_pi5_bmc.py --http http://192.168.1.50 status
```
