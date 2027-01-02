# malum-bmc

A Raspberry Pi Pico WH that watches a Pi 5 and can press its power button. It records everything the kernel prints, notices
crashes and can switch the Pi off and on when nothing else answers. You reach it over USB or Wi-Fi.

![All ten wires between a Pico WH and a Raspberry Pi 5: where each one starts and ends](wiring-diagram.png)

- **Four wires** give you the serial console and the power button: [picture](wiring-diagram-basic.png)
- **Six more** add a heartbeat, so a frozen Mac looks different from one that is off, and carry live numbers and crash reports

## Host tools

| File | What it does |
|---|---|
| [`host/pico_pi5_bmc.py`](host/pico_pi5_bmc.py) | JSON-first CLI over USB or Wi-Fi: persistent config, 6-layer `state`/`doctor`, blocking or `--async` power cycling, UART tailing, panic detection, and automated `boot` runs. |
| [`host/pi5_dhcp_server.py`](host/pi5_dhcp_server.py) | RFC 2131 DHCP server for netbooting a Pi 5 wired straight to the host. Filters to Raspberry Pi MAC OUIs or an exact `--mac`, with optional `--unicast` replies. |
| [`host/pi5_tftp_server.py`](host/pi5_tftp_server.py) | RFC 1350/2348/2349/7440 TFTP server serving `kernel_2712.img` and `config.txt` over gigabit, with multi-IP `--bind`, `--allow-ip` filtering, and root containment. |
| [`host/pi5_netdisk_server.py`](host/pi5_netdisk_server.py) | Serves a disk image to the Pi for `malum_netdisk`, with an optional copy-on-write overlay. It only binds to the direct cable's 192.168.77.x address. |
| [`host/pi5_grab_screenshot.py`](host/pi5_grab_screenshot.py) / [`host/pi5_hid_send.py`](host/pi5_hid_send.py) | Framebuffer screenshots and UDP HID injection. |

The experimental V3D 7.1.7 Vulkan ICD, the RCL/CSD hardware tests and the GPU clock/thermal tool are in
`drivers/v3d71/metal/`: [`MalumV3DVulkan.c`](../drivers/v3d71/metal/MalumV3DVulkan.c),
[`pi5v3d_rcl_test.c`](../drivers/v3d71/metal/pi5v3d_rcl_test.c) and [`pi5gpu.c`](../drivers/v3d71/metal/pi5gpu.c). The Metal
plug-in is [drivers/v3d71/metal](../drivers/v3d71/metal/README.md).

## Wiring

> [!CAUTION]
> Unplug both boards first. Never put 5 V on a Pico pin: Pi pins 2 and 4 are 5 V. Never drive `J2` high. It is pulled up to
> 3.3 V inside the Pi, and the firmware only ever pulls it low or lets go.

### The first four

| Pico pin | Pi 5 | What it carries |
| --- | --- | --- |
| 1 (`GP0`) | Pin 10 (`GPIO 15`) | Serial to the Pi |
| 2 (`GP1`) | Pin 8 (`GPIO 14`) | Serial from the Pi |
| 3 (`GND`) | Pin 6 (`GND`) | Ground |
| 4 (`GP2`) | `J2`, square hole | Power button |

Serial on the header needs `dtparam=uart0_console` in `config.txt`. The Pi's debug connector `J14` between the HDMI ports works too:
Pico pin 1 to its pin 3, pin 2 to its pin 1, pin 3 to its pin 2.

### `J2`, the power button

![The two J2 holes sit between USB-C and HDMI. The square one is the power button](j2-power-button.png)

Two small holes between the USB-C and the first HDMI port. Only the square one gets a wire. Raspberry Pi's own Active Cooler leaves
them free. A bigger cooler may cover them from above; then solder the wire from below.

### Six more

| Pico pin | Pi 5 | What it carries |
| --- | --- | --- |
| 6 (`GP4`) | Pin 11 (`GPIO 17`) | Heartbeat: toggles while macOS runs |
| 7 (`GP5`) | Pin 13 (`GPIO 27`) | Request: the Pico asks for a report |
| 8 (`GND`) | Pin 14 (`GND`) | Second ground |
| 9 (`GP6`) | Pin 15 (`GPIO 22`) | Panic: goes high when macOS crashes |
| 10 (`GP7`) | Pin 16 (`GPIO 23`) | Data 1 |
| 11 (`GP8`) | Pin 18 (`GPIO 24`) | Data 2 |

In v0.3.7 the kernel doesn't drive these six wires by itself. Add `malum_header=1` to `cmdline.txt` and run
[`target/malum-bmc-signals.c`](target/malum-bmc-signals.c) on the Pi: it sends the heartbeat and answers requests
([how](DIAGNOSTICS.md)). The panic and data wires stay quiet until the kernel has its own driver for them.

The Pico's side is on by default. With only the first four wires, set `EXPANSION_ENABLED = False` in `firmware/config.py` before you
install. Restarting a crashed Pi by itself is off until you turn it on (`auto-restart`). Pico pin 5 stays empty. It can measure
the Pi's 3.3 V through a 10 kΩ resistor from Pi pin 1, if you also set `PWR_SENSE_ENABLED = True`.

### Transistor on `J2`

This stops the Pico backpowering the Pi if the Pico's USB is unplugged.

```text
Pico WH GP2 (Pin 4) ──[ 1 kΩ ]──► Base (2N2222 / BC547 NPN)
                                   Collector ──► Pi 5 J2 Square Pad (PWR_BTN)
                                   Emitter   ──► Common GND (Pico Pin 3 & Pi 5 J2 Round Pad)
```

With an NPN transistor (or a 2N7000 N-MOSFET), set `PWR_BTN_ACTIVE_HIGH_DRIVER = True` in `firmware/config.py`.
Wired directly with no transistor, leave it at `False` (strict open-drain) and keep both boards powered together.

## Buttons

### Pi 5 `J2` power button, driven by the Pico

- Short tap (`250 ms`) while off: powers on and boots the Pi 5.
- Short tap (`250 ms`) while on: sends a power-button press to the running OS. Linux shuts down cleanly. On
  Malum, `pi5_pwrbtn` in [drivers/README.md](../drivers/README.md#pi-5-boot-arguments) decides what macOS gets.
- Long hold (`6,500 ms`, `PWR_HARD_OFF_MS`): the DA9091 PMIC's hardware power-off. It works even when XNU is
  deadlocked at EL1/EL2 with interrupts masked.
- `power cycle`: holds `J2` for 6.5 s, releases it for 1.8 s, then taps for 250 ms. That's a cold boot.

### Pico WH `BOOTSEL` button (read at runtime with `rp2.bootsel_button()`)

- Short tap (`< 1.2s`): blinks the Pi 5's state in Morse on the Pico LED. `ON`, `OFF`, or `PNC` if it saw a
  kernel panic on the UART; UNK if the rail-sense circuit is absent.
- Double tap: a soft power-button tap (`250 ms`) on `J2`.
- Long hold (`>= 2.8s`): hard power-cycles the Pi 5 and blinks `RST`.

## Flashing the Pico WH

Takes about 60 seconds.

1. Download the MicroPython UF2 for the Raspberry Pi Pico W (`RPI_PICO_W-*.uf2`) from micropython.org.
2. Hold `BOOTSEL` on the Pico WH, plug it into your Windows PC over micro-USB, and drag the `.uf2` onto the
   `RPI-RP2` drive.
3. Using a transistor on `J2`? Set `PWR_BTN_ACTIVE_HIGH_DRIVER = True` in `firmware/config.py`.
4. Install the firmware onto the Pico WH with `host/install_pico.py` (precompiles modules with `mpy-cross` into A/B slots so later updates can roll back):
   ```powershell
   pip install mpremote pyserial mpy-cross
   python host/install_pico.py --port COM5
   ```
   Add `--dry-run` to build the bundle without touching a serial port, or `--no-compile` to copy plain `.py` files instead.

### Wi-Fi

```powershell
python host/pico_pi5_bmc.py --usb COM5 wifi set --ssid "Your network"
```

It asks for the password and stores it on the Pico only. The Pico W has 2.4 GHz Wi-Fi, so pick that network if yours has two names.

## Persistent config and unattended runs

Save your bench settings once in `~/.malum-bmc.json` (or `--config PATH` / `MALUM_BMC_CONFIG`) so every command stays short. Replace the example values below with your own port, MAC, interface, TFTP IPs, and directory:

```powershell
# Example values (replace with your bench addresses and paths)
python host/pico_pi5_bmc.py config set `
  --usb COM5 --pi-ip 192.168.77.2 --pi-mac 2c:cf:67:aa:bb:cc `
  --iface "Ethernet 2" --tftp-ip 192.0.2.10 --tftp-ip 192.168.77.1 `
  --tftp-root C:\path\to\pi5-tftp `
  --boot-wait MALUM-
```

## Using it

Interactive and automated test runs use the same JSON-first CLI. Every JSON-RPC call echoes an integer `id` so stale serial replies after a timeout are discarded cleanly. Exit codes are `0` (success), `1` (runtime error or kernel panic), `2` (preflight or config failure), and `3` (wait timeout).

```powershell
# Unified 6-layer state (Pico, DHCP/TFTP host listeners, UART age/tail, GPIO diag, ping/TCP, inferred stage)
python host/pico_pi5_bmc.py state

# Raw Pico BMC status JSON (includes uart_rx_age_ms and nonblocking power_job state)
python host/pico_pi5_bmc.py --usb COM5 status

# Cold power-cycle the Pi 5 (blocking, or nonblocking with --async + power status)
python host/pico_pi5_bmc.py --usb COM5 power cycle
python host/pico_pi5_bmc.py power cycle --async
python host/pico_pi5_bmc.py power status

# Follow the Pi 5 kernel serial console (optional elapsed timestamps)
python host/pico_pi5_bmc.py --usb COM5 uart tail --follow --timestamps

# Preflight DHCP/TFTP, atomically stage + SHA-256 verify kernel, cycle, and save boot evidence JSON
python host/pico_pi5_bmc.py boot --kernel kernel_2712.img --stop-on-panic --timestamps --log-out pi5-boot.log --evidence-out pi5-boot.json

# Scoped netboot servers (example MAC/IPs: exact-MAC unicast DHCP + multi-IP TFTP for EEPROM static TFTP_IP)
python host/pi5_dhcp_server.py --mac 2c:cf:67:aa:bb:cc --unicast
python host/pi5_tftp_server.py --root pi5-tftp --bind 192.0.2.10,192.168.77.1 --allow-ip 192.168.77.2

# Blink a Morse message on the Pico WH LED (USB or Wi-Fi HTTP)
python host/pico_pi5_bmc.py --usb COM5 morse "OK"
python host/pico_pi5_bmc.py --http http://192.0.2.50 status

# Watch live events, inspect the blackbox/timeline, or save a diagnostic report
python host/pico_pi5_bmc.py watch
python host/pico_pi5_bmc.py timeline
python host/pico_pi5_bmc.py blackbox
python host/pico_pi5_bmc.py report

# Manage Pico Wi-Fi, firmware A/B updates, rollback, or auto-restart
python host/pico_pi5_bmc.py wifi status
python host/pico_pi5_bmc.py update --help
python host/pico_pi5_bmc.py rollback
python host/pico_pi5_bmc.py auto-restart status
```

## More

[DIAGNOSTICS.md](DIAGNOSTICS.md) has the details of the six extra wires, the 1 MHz timing capture, and how to check them.
