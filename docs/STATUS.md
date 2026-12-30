# What works, in detail

Tested on an 8 GB Raspberry Pi 5 with macOS 27.2.1 (`26B131`). Speeds are from an overclocked board (3.1 GHz) unless
the row says otherwise. "Works" means that we saw it work on a Pi with the code on `main`. "Built in" means that the
code is there and passes its tests on a PC, but we haven't seen it work on a Pi.

## Desktop and apps

| Feature | Status | Notes |
|---|---|---|
| macOS desktop | Works | 1080p over HDMI, drawn by the GPU. Our test screen runs at 60 Hz; one tester has it at 120 Hz. Dragging windows can still stutter. |
| Xcode | Works | Builds and runs SwiftUI apps. |
| iOS Simulator | Works, slowly | iOS 27.3 with Liquid Glass. Many of the simulated phone's background services have to be off. |
| Metal apps | Partly | SpriteKit, SceneKit and our own test scenes draw. Weather crashes. Other apps are hit and miss. |
| Safari | Partly | Pages, JavaScript and video work. [Safari and the GPU](#safari-and-the-gpu) has the rest. |
| Spotify | Works | Signed in and played music over HDMI with Spotify's own Mac app. Needs `malum_hdmi_audio=1` and a build from 22 December or later. |
| Firefox | Works | Plays Widevine test audio and video. Same build or later. |
| Minecraft: Java Edition | Experimental | 26.4.1 with performance mods, one of them changed by us and not published yet. [Speed](PERFORMANCE.md#minecraft-java-edition) |
| Intel apps (Rosetta 2) | Experimental | You supply Apple's Rosetta. 8 to 80 times slower than native, and some calculations come out wrong unless you patch your copy of it. [Details](ROSETTA.md) |
| Two displays | Partly | Each gets its own desktop. The faster drawing path is off until it's tested with two monitors. |
| TVs that cut off the edges | Works | Underscan slider in System Settings. [Details](OVERSCAN.md) |
| HDMI sound | Off by default | Turn it on with `malum_hdmi_audio=1`. Without a sound device, YouTube videos won't play. |
| Hardware video decoding (HEVC) | Not yet | The processor decodes video. |
| Apple Music streaming, FairPlay video | Doesn't work | See [the known problems](#known-problems). |
| App Store, Apple ID | Untested | Probably won't work. |

### Safari and the GPU

Safari only loads our Metal plug-in from the System volume. New drives have it there. Drives set up before that need
[`scripts/malum-plugin-install.sh`](../scripts/malum-plugin-install.sh). Without it, Safari draws without the GPU and
leaves out some icons and button backgrounds, YouTube's player controls for example.

With the plug-in in that place, our test page showed every icon correctly on a Pi, and WebGL, canvas and video ran. On a
very slow disk, WebKit can report a process as unresponsive or restart its graphics process once when Safari opens its
first page. If the page stays blank, open it again. Google Maps in Safari shows the map, but its controls (search
categories, zoom, layers) don't always appear.

## Network and storage

| Feature | Status | Notes |
|---|---|---|
| Ethernet | Works | 941 Mbit/s one way, about 910 Mbit/s each way at once. |
| Wi-Fi | Works | WPA2 from the normal Wi-Fi menu, 113 to 135 Mbit/s. After a start it joins your saved network by itself, which can take about a minute. [If it doesn't join](#if-wi-fi-doesnt-join-after-a-start). WPA3 is built in, but off until we've tested it (`malum_wifi_wpa3=1`). |
| Bluetooth | Partly | Starts and shows up in macOS. Mice and headsets need more testing. |
| USB | Works | Keyboards, mice, hubs and drives. Last tested with v0.3.3: nothing was plugged in while we tested v0.3.4. |
| SD card | Works | As the system disk. 55 to 59 MiB/s sequential reads. |
| NVMe | Works | Tested with one drive, a Samsung PM991. Up to 63 commands at once, host memory buffer, TRIM and drive health. [More below](#nvme) |
| Start over the network | Experimental | macOS comes from a disk image on another computer over Ethernet. That needs one extra setting, `malum_netdisk=2`. Images built only on a Mac reached the desktop on our Pi 5 in 10 of 11 first starts this way. |

### If Wi-Fi doesn't join after a start

Sometimes macOS is ready before the Wi-Fi driver is, and then it didn't join the saved network by itself. v0.3.3 has a
fix: in 11 test starts, nine of them with the driver late on purpose, Wi-Fi joined by itself every time.

If you still aren't connected two minutes after the desktop appears, switch Wi-Fi off and on in the menu, then try
picking your network there, then a restart. We haven't seen it fail with the fix, so we don't know which of these helps.
Please [open an issue](https://github.com/Cam396/ProjectMalum/issues/new) and tell us what you saw.

### NVMe

macOS runs from an NVMe drive. We test with one: a Samsung PM991 (512 GB) on a PCIe HAT at Gen 3. It reads large files at 880 MB/s
and writes them at 826 MB/s. [All numbers](PERFORMANCE.md#nvme). In our tests the kernel comes over the network and macOS from the
drive. Starting from the drive alone has worked for three people: on a Compute Module 5 with a WD SN520 (128 GB), and on two Pi 5
([one](https://github.com/Cam396/ProjectMalum/issues/65) with a Samsung MZVLW128HEGR and an image from another builder, [one](https://github.com/Cam396/ProjectMalum/issues/62) with a Samsung MZ9LQ256HBJD).
Tell us how it goes for you.

Malum starts the link at Gen 2. `dtparam=pciex1_gen=3` in `config.txt` allows Gen 3. Raspberry Pi doesn't certify the
Pi 5 for it, and some adapters and cables don't work at that speed, so have a backup. If the firmware has already started
the link, Malum keeps the firmware's speed.

Do you have another drive? [Tell us](https://github.com/Cam396/ProjectMalum/issues/new) the model, Gen 2 or Gen 3, and how fast it reads.

## Raspberry Pi hardware

| Feature | Status | Notes |
|---|---|---|
| Boards with 4 or 16 GB of RAM | 16 GB: works on one board. 4 GB: untested | Malum finds the size at startup. [ZoidCTF](https://github.com/Cam396/ProjectMalum/pull/53) tried it on a 16 GB Pi 500+, where macOS shows 14.93 GB. On our own 8 GB board it found the right size in five starts out of five. We know of no test on a 4 GB board. 1 GB and 2 GB boards aren't supported. |
| Fan, temperature, clock | Works | Fan speed follows the chip's temperature. |
| Power button, restart, shut down | Works | Hold the button about 2.5 s for the dialog. |
| 40-pin header | Opt-in | GPIO, I²C, SPI and serial with `malum_header=1`. |
| Compute Module 5 | Works on one board | [SirBryan](https://github.com/Cam396/ProjectMalum/pull/51) runs v0.3.5 on one, freshly installed: a desktop at 1920x1080, Ethernet, and three starts from its NVMe drive alone. That's one person's report, we don't have a CM5 ourselves. An earlier start there stopped halfway, most likely because the script that called the installer had set `umask 077`: three folders could then be read by root only. If you use a script of your own, leave the umask at 022. |
| Camera | Not yet | |
| Sleep | Not yet | |

## Known problems

- Sound is off by default. HDMI audio is back as a clean-room rewrite, but it's opt-in (`malum_hdmi_audio=1`)
  until it's been tested on more TVs. Without an output device, videos with sound in Safari (YouTube
  included) won't play; the [null output device](../malum-audio/README.md#null-output-device) gives them one
  that discards the audio.
- The desktop can stop for up to about two and a half seconds and then carry on, mostly the first time something opens.
  Versions before v0.3.0 could stop for up to half a minute.
- Metal shaders that read the vertex or instance number, but not their first vertex input, can draw the wrong picture.
- An app can hang or crash if the code it runs at the end of a GPU job needs a lock or queue that the app is still
  holding while it starts that job. We haven't seen this in an app yet.
- Some apps ask for extra-smooth (bicubic) scaling of pictures. Malum uses normal smooth scaling there, so enlarged
  pictures can look a little softer.
- Lines that end exactly at the right edge of the picture miss their last pixel. Other lines aren't measured yet.
- Metal's `fmod` can be slightly off when the first number is more than 4096 times the second.
- A WebGL page that uses a new depth buffer without clearing it first can draw the wrong picture. We measured this on a
  Pi with a test page; v0.3.3 has the same code.
- Textures can't be wider or taller than 7,680 pixels, cube maps and antialiased buffers 4,096. Safari tells web pages
  that 16,384 works. On a Pi, a page that asked for a texture above 7,680 got an "out of memory" error. In a test of the
  driver on a Mac, without a Pi's GPU, going over either limit also ended all of the page's WebGL drawing. v0.3.3 has
  the same limits in its code.
- Whole numbers with 8 or 16 bits in vertex data come out wrong when a shader reads them as decimals (unsigned 8-bit
  numbers with two or more components are right). Vertex attributes with a single 8-bit or 16-bit whole number aren't
  drawn at all. We measured both on a Pi with a test page in Safari; v0.3.3 has the same code.
- Metal fragment shaders that write directly to a buffer or a texture are refused, so what an app draws with them is
  missing. Normal drawing isn't affected.
- Keep only one drive with Malum in the Pi. With two, for example an SD card and an NVMe drive, v0.3.6 and older mix them
  up: macOS takes the volumes with its keys from the drive that showed up last, which usually isn't the one it started
  from. In our tests it once stopped with a kernel panic while starting (`mount-phase-1`), and twice used the key storage
  of the other drive. The kernel now shows macOS the second drive only after the first one is mounted. On a Pi that
  starts from NVMe, with a second Malum on the SD card, everything came from the right drive in three starts. Starting
  from the card with the NVMe drive in isn't tested yet. What counts is the version on the drive you start from.
- An "XProtect is damaged" alert shows up on the desktop. You can dismiss it.
- The first boot after setup is slow on an SD card while Spotlight indexes and caches get built. Later boots are
  much faster. `sudo mdutil -a -i off` helps.
- On a system set up by hand, Setup Assistant can keep relaunching over a black screen.
  [Issue #1](https://github.com/Cam396/ProjectMalum/issues/1) has the fix that worked; images built with an
  account already include it.
- Don't install macOS updates or Rapid Security Responses. They'd replace the kernel and system files Malum boots
  with, so new images don't fetch them automatically; those fixes come with a new Malum image. XProtect
  and Gatekeeper data [don't update by themselves either](#switched-off-on-purpose), as far as we've seen.
- Don't expect copy-protected (FairPlay) streaming video to play. The macOS service behind it, `lskdd`, quits
  right after every start on a Pi, so new images turn it off.
  [Details](DAEMON-DIET.md#lskdd-and-protected-video), and how to do the same on a running install.
- Music shows an "unknown error (-42408)" when it first starts, and protected songs don't play. New images turn off
  `fairplayd`, which Music would otherwise wait for forever without opening a window.
  [Details](DAEMON-DIET.md#fairplayd-and-music), and the command for an existing drive.
- While nobody is signed in, `audiomxd` and `configd` can keep more than one CPU core busy at the login window, and
  the CPU at full clock. Sign in, then use **Apple menu → Lock Screen** (Control-Command-Q) instead of logging out.
  After a restart, signing in (or an image built with `--auto-login`) ends it. Measured on Pectin, not yet on Malum
  ([Pectin issue #21](https://github.com/Cosmo/pectin/issues/21), found by geerlingguy).
- The App Store and Apple ID sign-in are untested and probably won't work.
- Time Machine, Messages, FaceTime, Find My, Handoff and a few more are
  [switched off on purpose](#switched-off-on-purpose). The commands to turn them on are there.

## Switched off on purpose

A new install turns some of macOS's background services off, because they kept the Pi busy or can't work on it. Most of
this was decided in December 2026, before v0.3.0, for some without a measurement. Malum has become faster since, so the
numbers may be lower now. What you miss is what Apple made the service for; we haven't tried it with the service back on.

| What's off | What you miss | Why it's off | Turn it on |
|---|---|---|---|
| Time Machine | Backups can't run. Even with it on, hourly backups probably need the planner below too; "Back Up Now" may not. | No measurement | `sudo launchctl enable system/com.apple.backupd` |
| Messages and FaceTime | Neither works without it. Both need an Apple Account, and signing in is untested. | Used about four CPU cores after sign-in | `launchctl enable gui/$(id -u)/com.apple.imagent` |
| Voices for VoiceOver and spoken text | The list of voices and downloads of new ones may not work. | Used almost two cores | `launchctl enable gui/$(id -u)/com.apple.accessibility.axassetsd` |
| Handoff, shared clipboard, unlocking with an Apple Watch | They don't work with your other Apple devices. AirPlay to the Pi may not either. | Used more than one core | `sudo launchctl enable system/com.apple.rapportd`<br>`launchctl enable gui/$(id -u)/com.apple.rapportd` |
| Find My | The Pi doesn't show up and can't look for other devices. | No measurement | `sudo launchctl enable system/com.apple.icloud.searchpartyd` |
| Planner for background work | macOS and apps plan work "for later" with it: hourly backups, updates of XProtect and Gatekeeper data, clean-ups. Without it, such work may never start. | Filled the log with errors | `sudo launchctl enable system/com.apple.dasd` |
| Suggestions in Spotlight, Siri and Safari | Fewer or no suggestions. | Part of the load after sign-in, not measured one by one | `sudo launchctl enable system/com.apple.coreduetd`<br>`launchctl enable gui/$(id -u)/com.apple.duetexpertd`<br>`launchctl enable gui/$(id -u)/com.apple.parsecd` |
| Siri and Apple Intelligence | They probably don't answer. | Load after sign-in; one runs out of the memory it may use | `launchctl enable gui/$(id -u)/com.apple.intelligenceflowd`<br>`launchctl enable gui/$(id -u)/com.apple.intelligenceplatformd` |
| Screen Time | No limits and no reports. | Crashes over and over on a Pi | Leave it off |
| Protected music and video | See the known problems above. | Don't work on a Pi | [Details](DAEMON-DIET.md#lskdd-and-protected-video) |

Restart after turning something on. Lines without `sudo` have to stay without it: they're for the account you're signed
in to. These are only off for the first account; others have them on. To turn one off again, write `disable` instead of
`enable`. If the Pi gets slow or its fan stays loud, that's how. We'd like to hear how it went, either way.

Also off, and nobody should miss them: `promotedcontentd` and `adprivacyd` (Apple's ads), `peakpowermanagerd` (battery),
`iomfb_fdr_loader` (built-in screens) and `AppSSODaemon` (single sign-on for companies). The exact list is in
[the kernel's README](../core/kernel/README.md), the numbers are in [DAEMON-DIET.md](DAEMON-DIET.md).

**XProtect**, Apple's list of known malware, doesn't seem to update by itself while the planner is off. On a test
install it stayed old for an hour, although macOS had found the new version. With the planner on, it was updated within
an hour of the start, and macOS itself stayed as it was. To see which version you have, and to get the newest one (we
haven't tried the second command on a Pi yet):

```sh
xprotect version
sudo xprotect update
```
