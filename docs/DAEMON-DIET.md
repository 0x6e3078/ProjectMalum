# Daemon Diet

On a Raspberry Pi 5, stock macOS 27.2.1 (`26B131`) desktop sessions can see load averages of 100–600 soon after login. Most of it comes from background daemons and agents that spin on Apple Silicon hardware the Pi does not have: the Neural Engine, AWDL, Bluetooth LE/UWB Find My beacons, and the media engine.

## One list, two tools

The list lives in one place: `IDLE_DAEMONS` (system LaunchDaemons) and `IDLE_AGENTS` (per-user LaunchAgents) in `malum-xlate/build_nvme_image.py`. Both are launchd labels.

- **New images:** `build_nvme_image.py` writes the labels into launchd's disabled overrides when it builds the image: `disabled.plist` for daemons, `disabled.501.plist` for the first user's agents. Nothing else is needed.
- **Running installs:** `scripts/malum-quiet.sh` reads the same two tuples out of `build_nvme_image.py` and runs `launchctl disable system/<label>` / `launchctl disable gui/<uid>/<label>`. Use it on an image built before the lists existed or changed, or with `--undo` to re-enable them for an A/B benchmark.

To change what is disabled, edit `IDLE_DAEMONS` / `IDLE_AGENTS`; `tests/test_malum_quiet.py` checks that the script targets exactly those lists.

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

`VTDecoderXPCService` (about 195% CPU peak on the Pi) is an on-demand XPC service inside `VideoToolbox.framework`, not a launchd job, so it cannot be disabled directly. Disabling its triggers (`imagent`, and the media analysers above) avoids most spawns.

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
