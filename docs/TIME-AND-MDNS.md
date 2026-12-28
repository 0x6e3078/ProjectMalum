# Time (NTP) and Local Names (mDNS / Bonjour) on Raspberry Pi 5

This document covers Phase 17 of Project Malum: bringing up automatic NTP wall-clock synchronization (for boards without an optional RTC battery) and mDNS / Bonjour (`.local`) name resolution and service advertising over RP1 Gigabit Ethernet (`en0`).

## 1. How Wall-Clock Time Works on Pi 5 (`MalumPi5RTC` + `timed` + `sntp`)

- **Hardware RTC (`drivers/bcm2712/rtc_bcm2712.cpp`):** Exposes the Pi 5 DA9091 PMIC RTC as a native `IORTC` service (`MalumPi5RTC`) through VideoCore mailbox tags `GET_RTC_REG` / `SET_RTC_REG`.
- **Battery-less boards:** Without the optional 3V rechargeable RTC cell, the DA9091 counts up from `0` (1970-01-01) at every cold power-on. `rtc_bcm2712.cpp` detects epochs below the build floor (`kFloorEpoch`, `2026-12-01 00:00 UTC`), publishes `RTCPlausible = 0` (`RTCBatteryLow = 1`) in `IORegistry`, and reports the floor epoch so early boot does not start in 1970.
- **Wrong dates in the RTC:** An RTC more than 5 years past the build floor is treated as invalid in the same way. If the RTC was plausible at boot, a time more than 30 days ahead of it is not written to it (`not stored` in the log). This protects the RTC only: the running clock still changes, and `timed` keeps its own saved time.
- **Automatic NTP sync:** Once `en0` acquires an address, `scripts/malum-time-mdns.sh`:
  1. Dynamically locates the `timed` LaunchDaemon label in `/System/Library/LaunchDaemons` and enables it.
  2. Sets the NTP server (`systemsetup -setnetworktimeserver <server>`) and enables network time (`systemsetup -setusingnetworktime on`).
  3. Runs a one-shot `sntp -sS <server>` step so a battery-less board jumps immediately from the build floor to real UTC time (and XNU writes the corrected epoch back to the DA9091 PMIC RTC via `PESetGMTTimeOfDay` -> `MalumPi5RTC::rtc_setGMTTimeOfDay`).
  4. Kickstarts `timed` to maintain continuous NTP discipline (non-fatal under SIP `rc=150`, falling back to `killall -HUP timed` so mDNS setup still runs).

## 2. How mDNS / Bonjour (`.local`) Works over `en0`

- **L2 multicast in `drivers/rp1/eth_rp1_macb.cpp`:** The RP1 Cadence GEM driver already registers `en0` with `IFF_MULTICAST | IFF_SIMPLEX | IFF_BROADCAST`, attaches `kpi_ether_check_multi`, handles `SIOCADDMULTI` / `SIOCDELMULTI`, enables `NCFGR.MTI`, and sets the 64-bit hardware multicast hash filter (`HRB = HRT = 0xFFFFFFFF`). Both IPv4 mDNS (`224.0.0.251` -> `01:00:5e:00:00:fb`) and IPv6 mDNS (`ff02::fb` -> `33:33:00:00:00:fb`) frames pass through the MAC to XNU.
- **Userspace configuration:** On a headless or freshly templated Data volume (where Setup Assistant has not run), `en0` may lack a `SystemConfiguration` network service, `LocalHostName` may be unset, or `NoMulticastAdvertisements` may be set. `scripts/malum-time-mdns.sh`:
  1. Runs `networksetup -detectnewhardware` so `configd` binds `en0` as a managed Ethernet service.
  2. Dynamically locates the `mDNSResponder` and `mDNSResponderHelper` LaunchDaemon labels in `/System/Library/LaunchDaemons` and enables them.
  3. Clears `NoMulticastAdvertisements` in `/Library/Preferences/com.apple.mDNSResponder.plist` if set to `true`.
  4. Configures `ComputerName`, `LocalHostName`, and `HostName` via `scutil` (using `--hostname <name>`, or `malum-pi5` only if `LocalHostName` is currently unset).
  5. Kickstarts `mDNSResponder` so it binds `en0` and advertises `<LocalHostName>.local` (non-fatal under SIP `rc=150`, falling back to `dscacheutil -flushcache` and `killall -HUP mDNSResponder`).

## 3. Usage

### Live Pi 5 (`scripts/malum-time-mdns.sh`)

```bash
# Inspect RTC plausibility, en0 multicast state, timed, and mDNSResponder (read-only, no root needed):
bash scripts/malum-time-mdns.sh --status

# Preview actions without modifying the system:
bash scripts/malum-time-mdns.sh --dry-run --hostname malum --ntp-server time.apple.com

# Apply immediately once en0 is up (run as root on the Pi):
sudo bash scripts/malum-time-mdns.sh --apply --hostname malum --ntp-server time.apple.com

# Install a boot LaunchDaemon (local.malum.time-mdns) so every boot syncs NTP and mDNS once en0 is up:
sudo bash scripts/malum-time-mdns.sh --install-daemon --hostname malum --ntp-server time.apple.com

# Remove the boot LaunchDaemon:
sudo bash scripts/malum-time-mdns.sh --uninstall-daemon
```

### Fresh NVMe Image Provisioning (`boards/raspberry-pi-5/installer/build_nvme_image.py`)

`build_nvme_image.py` now enables network time by default (`--ntp-server time.apple.com`, opt out with `--no-ntp`) inside `local.malum.netsetup.plist` alongside `networksetup -detectnewhardware` and `--hostname`:

```bash
sudo python3 boards/raspberry-pi-5/installer/build_nvme_image.py \
  --root-ssh-key ~/.ssh/id_ed25519.pub \
  --hostname malum \
  --timezone America/Chicago \
  --ntp-server time.apple.com
```

## 4. Pi Bench Verification Checklist

Run these checks on the physical Pi 5 (without an RTC battery) after booting to macOS:

1. **Before sync (battery-less baseline):**
   ```bash
   bash scripts/malum-time-mdns.sh --status
   ioreg -r -l -n MalumPi5RTC | grep -E 'RTC(EpochSeconds|Plausible|BatteryLow)'
   ```
   Expect `RTCPlausible = 0` before the first NTP step.

2. **Apply and install boot daemon:**
   ```bash
   sudo bash scripts/malum-time-mdns.sh --apply --hostname malum
   sudo bash scripts/malum-time-mdns.sh --install-daemon --hostname malum
   ```

3. **Verify NTP clock sync and RTC writeback:**
   ```bash
   date -u
   systemsetup -getusingnetworktime
   systemsetup -getnetworktimeserver
   ioreg -r -l -n MalumPi5RTC | grep -E 'RTC(EpochSeconds|Plausible)'
   ```
   Expect real UTC wall-clock time, `Network Time: On`, and `RTCPlausible = 1` after `sntp`/`timed` writes back through `IORTC`.

4. **Verify mDNS / Bonjour `.local` on the Pi and from a peer on the same LAN:**
   ```bash
   # On the Pi:
   scutil --get LocalHostName
   netstat -g -n | grep -E '224\.0\.0\.251|ff02::fb'
   dscacheutil -q host -a name malum.local

   # From another machine on the same LAN:
   dns-sd -G v4v6 malum.local
   ping -c 3 malum.local
   ```
