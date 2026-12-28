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

Open System Settings > Displays and select the TV. It has an **Underscan** slider. WindowServer saves the
value for that display while the slider moves and applies it at the next boot, before the login window.

macOS alone keeps the value for **one** restart only: at the login after it, it saves "Off" in its place. A small
launchd job of ours corrects that. New images have it; on a running install, once:

```sh
./scripts/malum-display-keep.sh --build   # on a Mac with the command line tools; then copy scripts/ to the Pi
sudo ./scripts/malum-display-keep.sh      # on the Pi. --undo removes it
```

See [How macOS remembers the slider](#how-macos-remembers-the-slider).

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

### How macOS remembers the slider

Also traced in the binaries, in SkyLight.

`SLSDisplaySetUnderscan` has WindowServer save the display configuration at once and permanently. The factor
goes into the dictionary `Underscan`, one number per display UUID (1 is "Off", 0.75 the smallest picture), in
`/Library/Preferences/com.apple.windowserver.displays.plist` under `DisplayAnyUserSets`. When a display is
connected, also at boot, `SLCADisplay::process_display_connect` looks its UUID up there.

**The UUID is random.** WindowServer makes one for each new display and finds it again through
`DisplayUUIDMappings_v3` in the same file. The key there is a hash (XXH3) of five numbers of the framebuffer's
`ProductAttributes`: vendor, product, serial number, year and week, with a second hash for the port. If one of
the five changes, the display is a new one for macOS and starts with default settings; the old ones stay in the
file under the old UUID. The mode, the colour depth and the size do not matter.

Malum published the vendor only as letters (`ManufacturerID`) until December 2026. macOS reads the number
`LegacyManufacturerID`, so every display had vendor 0. Now the number is there, and each display is a new one
**once**: set the slider again after that update. All five come from `product_identity` in
`drivers/bcm2712/display_edid.hpp`, which reads only the EDID; its test pins them.

**At login macOS replaces the value with "Off".** This is a bug in macOS and not of the Pi: it happens the same way on
an M1 MacBook Air. WindowServer keeps a configuration in memory, with the factor of each display in it, and saves that
whole configuration. If it was made from the displays (`config_set::create_config_set`) or by the slider, the factor in
it is right. If it was made from the saved sets (`stored_config_sets`), which happens at boot and when a saved
arrangement comes back, the factor in it is 1, because that function reads the mode, the position and the rotation, but
not `Underscan`. At login, loginwindow hands WindowServer the user's display settings
(`SLSSetPerUserConfigurationData`), WindowServer saves, and the 1 lands in the file. The picture still has the right
size, since the display itself got its factor from the file earlier. The next boot reads the 1.

`local.malum.display-keep` is a launchd daemon that starts a small program, `scripts/malum-display-keep.c`, at boot and
when the file changes. It keeps no value of its own and ends each time.

- **The first run of a boot** does nothing if every saved factor is 1. Otherwise it waits until WindowServer has given the
  display its factor, and calls `SLSDisplaySetUnderscan` with it, as the slider would. That puts the factor into
  WindowServer's configuration, so the login saves the right one. `/var/run/malum-display-keep` says that this was done.
- **Later runs** compare the factor in use with the saved one and set it again if they differ, for the other occasions
  where macOS goes back to a saved arrangement, and for a login that was faster than the first run.

While the file says 1, a restart or a power cut loses the value: the next start shows the full picture, and the slider has
to be set again. The job used to be a script of the signed-in user, for `osascript`. It could only start after the login,
and there `osascript` alone needed up to 36 s to start on a Pi.

**There is a second copy per user**, `DisplaySets` in
`~/Library/Preferences/ByHost/com.apple.windowserver.displays.<UUID>.plist`. A client writes it after a permanent
change of resolution, arrangement or rotation, but the Underscan slider does not. After login every save starts from
the user's copy, adds the display that is connected and replaces the machine-wide set with the result. So the value of
any *other* display that the user's copy does not have is gone after a login. One login with an older Malum (vendor 0)
removes in this way what a newer one had saved.

## Checking it

```sh
ioreg -l -w0 | grep -E 'IsOverscanned|MalumSwapDestination|MalumHvsCursorReady'
```

With the slider at "Off", `MalumSwapDestination` holds the full output (`0x7800438` for
1920 x 1080). An ignored `malum_underscan` value is logged on the UART and in the kernel log.

The saved values and the five numbers in WindowServer's log (`v` vendor, `m` product, `s` serial, `y` year,
`w` week, `p` port):

```sh
plutil -p /Library/Preferences/com.apple.windowserver.displays.plist | grep -A8 Underscan
log show --last boot --predicate 'process == "WindowServer" AND eventMessage CONTAINS "Display:Persist"'
```

The pure arithmetic (parsing, areas, slider rectangles, pointer mapping, plane words) is in
`drivers/bcm2712/display_underscan.hpp` and is tested by `tests/drivers/underscan_host_test.cpp`.
