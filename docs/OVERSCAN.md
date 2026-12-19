# Overscan and underscan on HDMI TVs

Many TVs overscan HDMI: they crop a few percent off every edge, so on Malum the menu bar, the Dock and the
screen corners end up outside the panel. Malum has two ways to shrink the desktop back inside it:

- **System Settings > Displays > Underscan**, the slider macOS shows for overscanning TVs. Malum now offers it
  on every HDMI timing.
- **`malum_underscan`**, a setting read at boot. It works without WindowServer, for when the slider cannot be
  reached or does not apply.

Both scale the desktop plane in the HVS (the Pi 5 display compositor) and position it inside the unchanged
HDMI timing. The HVS fills the border with black. The GPU does no extra work, and the TV keeps the same
mode.

## Using it

### The Displays slider

Open System Settings > Displays and select the TV. It has an **Underscan** slider. WindowServer remembers
the value for that display across reboots (it keeps an `Underscan` entry in its display preferences). No
Malum setting is needed.

`malum_underscan_ui=0` in the kernel's boot-args hides the slider again (see below for why it is shown).

### The boot setting

Put one of these in `cmdline.txt` on the boot partition, on the same line as `root=PARTUUID=...`, or in the
kernel's packed boot-args (`malum_pack.py --extra-args`). If both have it, `cmdline.txt` wins, because it can be
edited from any computer:

| Value | Meaning |
| --- | --- |
| `malum_underscan=5` | Shrink the picture by 5 % in each dimension, centred. Tenths are allowed (`2.5`), up to `25`. |
| `malum_underscan=48,27` | Hide 48 output pixels on the left and right, 27 at the top and bottom. |
| `malum_underscan=10,20,30,40` | Left, top, right, bottom in output pixels, for a TV that is off-centre. |

`malum_underscan1` takes the same values for the second display. Pixel values are in the output timing's
pixels (1920 x 1080 for a 1080p mode), not in desktop points. The picture keeps the output's aspect ratio:
with uneven edges it is centred in what the edges leave visible. An invalid value is ignored and logged as
`[malum:hvs] malum_underscan ignored`. Values that would leave less than half the width or height are
ignored, because the HVS cannot scale a plane below one half.

Editing `cmdline.txt` makes it differ from the hash `malum-install.json` recorded, as with `quiet` (see
[uart.md](uart.md)).

The slider and the boot setting multiply. With `malum_underscan=5`, the slider shrinks the desktop further
inside the 95 % area. The pointer follows the boot setting.

## Limits

- The HVS cannot scale a plane below one half. If the desktop's backing store is more than twice the size
  of the area it would be scaled into (for example a 2x HiDPI 3840 x 2160 store on a 1080p TV), the desktop
  stays full-size and no underscan is applied.
- Underscan needs Malum's own HVS display lists (`MalumHvsCursorReady = 1` on the platform expert). Without
  them, for example when the firmware left the channel stopped, neither the slider nor the boot setting has
  an effect.
- The slider changes what the display controller is asked to do; it is honoured only when that request is a
  centred rectangle no smaller than 75 % in each dimension, which is the slider's range.

## Why the slider was "hit or miss"

Every step below was traced in the 26B131 (macOS 27.2.1) binaries. The names are Apple's symbols, the
addresses are from the 26B131 kernelcache, and no Apple code is used.

1. **DisplaysExt** (`DisplaysExt.appex`) shows its `UnderscanModule` only when
   `-[MPDisplay supportsUnderscan]` is true.
2. **MonitorPanel**: `-[MPDisplay supportsUnderscan]` has two branches. With an `IODisplay` service attached
   (`MPDisplay+0x10`, the Intel framebuffer path) it asks for the `pscn` parameter through
   `IODisplayGetIntegerRangeParameter`. Otherwise it reads `DisplaySupportsUnderscan` from SkyLight's display
   info. The range comes from `SLSDisplayGetUnderscanParameters`: 0.75 to 1.0, the fraction of the picture kept.
3. **SkyLight**: `WS::Displays::SLCADisplay::display_info()` sets `DisplaySupportsUnderscan` to
   `-[CADisplay isOverscanned]`.
4. **QuartzCore**: `CA::WindowServer::IOMFBDisplay::update_digital_modes` reads `IsOverscanned` from each
   dictionary in the framebuffer's `TimingElements` property. The environment variable
   `CA_DISPLAY_OVERSCANNED` overrides it.
5. **IOAVFamily** (kernel): `IOAVVideoTimingElement::copyProperties` (`0xfffffe000918896c`) publishes
   `IsOverscanned` as true only when the element's `IOAVVideoScanInformation` is 1. That field is the word at
   offset 76 of the 80-byte `IOAVVideoTimingData` the element is created from (`setScanInformation`,
   `0xfffffe0009143d50`, stores it at `+108` of the object, the embedded data starting at `+32`). The values
   are 0 none, 1 Overscan, 2 Underscan, 3 Selectable (string table at `0xfffffe0007d06f28`).

On Apple hardware that field comes from the EDID: a CEA-861 Video Capability Data Block that says the sink
overscans. Many TVs do not send one, or say "selectable", so macOS shows the slider only for some of them.
Malum built its timing elements with the field left 0, so the slider never appeared.

Malum now sets the field to 1 ("Overscan") on every timing (`modes::ScanInformation`,
`display_modes.hpp`). All Pi 5 outputs are HDMI, and offering the slider costs nothing when it is left at
"Off".

### How macOS applies the slider

QuartzCore keeps the amount (`CA::WindowServer::Server::set_overscan_amounts`) and insets the display's
bounds by it (`Display::update_geometry`, `update_actual_bounds`). On Apple silicon its IOMFB swaps carry a
source and a destination rectangle per layer (`swap_set_layer`), and the display controller does the
scaling. Malum reads layer 0's destination from the 26B131 swap record (`+0x10c`, the rectangle array the
cursor layer also uses at `+0x11c`) and has the HVS scale the desktop into it. The last destination seen is
published as `MalumSwapDestination` (`MalumSwapDestination1` for the second display) on the platform
expert, packed as `x << 48 | y << 32 | width << 16 | height`.

## Checking it

```sh
ioreg -l -w0 | grep -E 'IsOverscanned|MalumSwapDestination|MalumHvsCursorReady'
```

With the slider at its smallest setting, `MalumSwapDestination` holds the full output (`0x7800438` for
1920 x 1080). An ignored `malum_underscan` value is logged on the UART and in the kernel log.

The pure arithmetic (parsing, areas, slider rectangles, pointer mapping, plane words) is in
`malum-kext/display_underscan.hpp` and is tested by `tests/drivers/underscan_host_test.cpp`.
