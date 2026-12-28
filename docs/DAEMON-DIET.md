# Daemon Diet

On a Raspberry Pi 5, stock macOS 27.2.1 (`26B131`) desktop sessions can see load averages of 100–600 soon after login. Most of it comes from background daemons and agents that spin on Apple Silicon hardware the Pi does not have: the Neural Engine, AWDL, Bluetooth LE/UWB Find My beacons, and the media engine.

## One list, two tools

The list lives in one place: `IDLE_DAEMONS` (system LaunchDaemons) and `IDLE_AGENTS` (per-user LaunchAgents) in `boards/raspberry-pi-5/installer/build_nvme_image.py`. Both are launchd labels.

- **New images:** `build_nvme_image.py` writes the labels into launchd's disabled overrides when it builds the image: `disabled.plist` for daemons, `disabled.501.plist` for the first user's agents. Nothing else is needed.
- **Running installs:** `scripts/malum-quiet.sh` reads the same two tuples out of `build_nvme_image.py` and runs `launchctl disable system/<label>` / `launchctl disable gui/<uid>/<label>`. Use it on an image built before the lists existed or changed, or with `--undo` to re-enable them for an A/B benchmark.

`scripts/malum-polish.sh` brings the other first-boot settings of a new image to a running install: the daemons that
can only fail on a Pi, no automatic macOS updates (XProtect data stays on), Setup Assistant's panes marked as seen,
a DVFS job that stops retrying on kernels without the governor, and optionally the
computer's name, the account's full name and leftover volumes hidden from Finder (`--undo` restores the old values).
`scripts/malum-polish-check.sh` checks the result.

To change what is disabled, edit `IDLE_DAEMONS` / `IDLE_AGENTS`; `tests/test_malum_quiet.py` checks that the script targets exactly those lists.

## lskdd and protected video

`com.apple.lskdd` belongs to FairPlay, Apple's copy protection for streamed video. On a Pi it exits with code 92 about
300 ms after every start, and launchd starts it again 10 seconds later, over and over. geerlingguy found that each start makes
a window drag hitch for 50 to 100 ms ([issue #45](https://github.com/Cam396/ProjectMalum/issues/45)). Malum turns the
service off. It doesn't change it or try to make it work.

Known:

- It quits like this on two different Pis. With it off, five 30-second drags had no gap over 50 ms (geerlingguy).
- Preview, Calculator and an ordinary web video in Safari work with it off (geerlingguy).
- Safari's built-in HLS player asks for it even for an unprotected stream: with the service on, Apple's HLS test
  stream never started playing.

Not known:

- Why it exits with 92.
- How protected video fails. Nobody has tried any. It shouldn't play with the service on or off, because the service
  quits before it can hand out a key.
- Whether unprotected HLS in Safari behaves differently with the service off.

New images have it off. On a running install (undo: add `--undo`; reboot after either):

```sh
sudo ./scripts/malum-quiet.sh --only com.apple.lskdd
```

`malum-polish.sh` turns it off too. If you ran an older version of that script, use the command above.

## fairplayd and Music

`com.apple.fairplayd` is another part of FairPlay. Music and its library agent ask it a question when they start. On a
Pi it exits before it answers, and both wait for it forever: Music's window never comes. Cosmo found this and turns the
service off in [Pectin](https://github.com/Cosmo/pectin). Malum does the same.

With it off, Music's window came up after 12 seconds on a Pi 5, and Music showed "an unknown error occurred (-42408)"
at its first start. Click **OK**. Pectin sees the error at every launch, and local files play there; playing one hasn't
been tried on Malum. Protected songs don't play.

New images have it off. On a running install, turn it off and restart:

```sh
sudo launchctl disable system/com.apple.fairplayd
```

To undo it, run `sudo launchctl enable system/com.apple.fairplayd` and restart.

## Labels launchd won't disable

`/System/Library/LaunchDaemons/com.apple.jetsamproperties.Mac.plist` marks some labels `DisableAllowed = false`.
launchd records an override for them (`launchctl print-disabled system` shows it) but loads the job anyway and logs
"Ignoring disabled state because DisableAllowed=false". In 26B131 these are `mobileactivationd`, `DumpPanic`,
`analyticsd`, `logd`, `logd_helper`, `logd_reporter`, `ReportCrash`, `ReportCrash.Root`, `osanalyticshelper`,
`diagnosticextensionsd`, `symptomsd-diag`, `sysdiagnose`, `sysdiagnose_helper`, `pluginkit.pkd`,
`mobile.obliteration` and `mobile.softwareupdated`. Don't add them to the lists.

`mobileactivationd` doesn't need disabling. At startup it asks the kernel's BootPolicy service for an OS identity
certificate. A Pi has none and Malum doesn't fake one, but the daemon only aborts if the service can't be reached. The
service waits for `IONVRAM`, which macOS publishes once an NVRAM controller registers; the kext's `MalumNVRAM` does
that. On a kernel without it, or with `malum_nvram=0`, the daemon aborts on every launch, and
`malum-polish-check.sh` reports that as a failure.

## Usage

Copy the repo's `scripts/` and `malum-xlate/` (or pass `--source <path to build_nvme_image.py>`) to the Pi, then:

```sh
./scripts/malum-quiet.sh --list            # labels, domain, and which plist declares each
./scripts/malum-quiet.sh --dry-run         # print the launchctl commands only
sudo ./scripts/malum-quiet.sh              # disable everything in the lists
sudo ./scripts/malum-quiet.sh --only com.apple.rapportd,com.apple.parsecd
sudo ./scripts/malum-quiet.sh --undo       # re-enable everything in the lists
sudo ./scripts/malum-quiet.sh --uid 502    # agents for another console user (default: auto, else 501)
```

Overrides are persistent (`/var/db/com.apple.xpc.launchd/disabled.*.plist`). Reboot, or log out and back in for agents, for running instances to stop.

## Protected services

The script refuses any label that matches its denylist, even if it appears in the lists, and exits non-zero before calling `launchctl`:

- **Display, session, init, logging, Spotlight:** WindowServer, loginwindow, launchd, logd, mds, mds_stores, mdworker, Dock, Finder, SystemUIServer, cfprefsd, distnoted, UserEventAgent, notifyd, fseventsd, diskarbitrationd, coreaudiod, powerd, thermald, watchdogd, kernelmanagerd, kextd, syspolicyd
- **Networking:** configd, mDNSResponder, networkd, netbiosd, discoveryd, airportd, wifid, WiFiAgent, symptomsd, nehelper, nesessionmanager, racoon, bootpd, dhcpd, IPConfiguration, sshd
- **Auth and keychain:** opendirectoryd, securityd, secd, SecurityAgent, authd, authorizationhost, trustd, akd, ctkd, usermanagerd, coreauthd, accountsd, tccd, amfid, endpointsecurityd, sandboxd

## Candidates not in the list yet

The earlier `feat/daemon-diet` branch carried a wider, unmeasured list. These are candidates to add to `IDLE_*` only after a bench shows them in `ps` on the Pi: `backupd-helper`, `mediaanalysisd`, `photoanalysisd`, `photolibraryd`, `suggestd`, `siriknowledged`, `assistantd`, `BiomeAgent`, `triald`, `analyticsd`, `geod`, `cloudd`, `bird`, `sharingd`, `studentd`, `tipsd`, `gamecontrollerd`. The lists take launchd labels, so look up each one's `Label` key in its plist under `/System/Library/Launch{Daemons,Agents}` before adding it.

`VTDecoderXPCService` (about 195% CPU peak on the Pi; 250–325% in Sven Guenther's measurement, PR #33) is an on-demand XPC service inside `VideoToolbox.framework`, not a launchd job, so it cannot be disabled directly. Disabling its triggers (`imagent`, the Aerial video wallpaper, and the media analysers above) avoids most spawns; `macos_account.py` sets a still-image wallpaper for the account.

Sven's measurements for labels already in the lists: `imagent` 408% CPU, `axassetsd` 181%, `rapportd` 137%. `coreauthd` (88%) is an authentication service, so `malum-quiet.sh` won't touch it; `build_nvme_image.py --disable-coreauth` disables `com.apple.CoreAuthentication.daemon` and `.agent` at build time for anyone who can do without GUI password prompts.

## Pi 5 bench protocol

> **Status:** host tests pass (`tests/test_malum_quiet.py`); the Pi before/after bench is still pending.

1. **Before:** boot to the desktop with the lists re-enabled (`sudo ./scripts/malum-quiet.sh --undo`, reboot). At 3, 6 and 10 minutes after login record:
   ```sh
   sysctl vm.loadavg
   ps -Ao %cpu,comm -r | head -20
   ```
   Then run the 64 MiB Ethernet upload to the bench receiver (`$BENCH_URL`):
   ```sh
   dd if=/dev/zero of=/private/tmp/z64.bin bs=1048576 count=64 2>/dev/null
   curl -H 'Expect:' -sS -m 120 -o /dev/null \
     -w "upload: %{size_upload} B in %{time_total} s = %{speed_upload} B/s\n" \
     -T /private/tmp/z64.bin "$BENCH_URL/z64_before.bin"
   rm -f /private/tmp/z64.bin
   ```
2. **Apply:** `sudo ./scripts/malum-quiet.sh`, reboot.
3. **After:** repeat the same captures and upload.
4. **Iterate:** if a non-protected background daemon still dominates `ps`, confirm display, networking, auth and keychain don't need it, add its label to `IDLE_DAEMONS` or `IDLE_AGENTS`, and rerun the tests.
