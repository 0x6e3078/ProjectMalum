# Round 3 Phase 1.D: SIP Bisect Plan & Results (`SIP_BISECT.md`)

Host-side bisect matrix, Pi 5 execution playbook, and stretch roadmap for re-enabling
System Integrity Protection (SIP) on Raspberry Pi 5 (macOS 27.2.1 `26B131`).

> **Honesty / Status Notice:** Host-side tooling (`core/kernel/inject_el1_shim.py --csr-config`
> and `scripts/sip_bisect_helper.py`) is implemented and unit-tested. All 12 testable CSR bits
> below remain **PENDING** physical Pi 5 `pi_bench` verification by the Pi driver.

## 1. CSR Bit-by-Bit Table (`0x1ff7` Baseline -> Minimal Mask)

Every candidate mask must pass all Phase 1.D gates on the Pi 5 (with `pi_bench.sh`, a bench harness that isn't in this repository):
- **boot**: cold boot to multi-user desktop with 0 panics
- **desktop**: `WindowServer`, `loginwindow`, `Finder`, `Dock` active
- **wifi**: CYW43455 (`en1` / `malum_wifi=native`) up and scanning/working
- **gpu_plugin**: `MalumV3DMetal.bundle` loads cleanly into `WindowServer` (0 stubs/crashes)
- **udf**: standing UDF attach + read check passes

| Bit | Mask | XNU Constant (`bsd/sys/csr.h`) | Status | Static Expectation / What Breaks When Cleared | `pi_bench` Run ID |
|---:|---|---|---|---|---|
| 0 | `0x0001` | `CSR_ALLOW_UNTRUSTED_KEXTS` | **PENDING** | Expected **CAN_CLEAR** (Malum kext is prelinked into kernelcache) | *PENDING* |
| 1 | `0x0002` | `CSR_ALLOW_UNRESTRICTED_FS` | **PENDING** | Expected **REQUIRED** (`Metal.framework` `_rootless_check_trusted_class` for `/Library/GPUBundles/MalumV3DMetal.bundle`, plus `launchctl` mutations on SIP-protected services) | *PENDING* |
| 2 | `0x0004` | `CSR_ALLOW_TASK_FOR_PID` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |
| 3 | `0x0008` | `CSR_ALLOW_KERNEL_DEBUGGER` | **FORBIDDEN** | **Boot hang** with `debug=0x14e` (already cleared in `0x1ff7`, PR #12; rejected by default) | `PR#12` |
| 4 | `0x0010` | `CSR_ALLOW_APPLE_INTERNAL` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |
| 5 | `0x0020` | `CSR_ALLOW_UNRESTRICTED_DTRACE` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |
| 6 | `0x0040` | `CSR_ALLOW_UNRESTRICTED_NVRAM` | **PENDING** | Verify whether `nvram` / keystore writes touch SIP-protected NVRAM variables | *PENDING* |
| 7 | `0x0080` | `CSR_ALLOW_DEVICE_CONFIGURATION` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |
| 8 | `0x0100` | `CSR_ALLOW_ANY_RECOVERY_OS` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |
| 9 | `0x0200` | `CSR_ALLOW_UNAPPROVED_KEXTS` | **PENDING** | Expected **CAN_CLEAR** (prelinked kext) | *PENDING* |
| 10 | `0x0400` | `CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE` | **PENDING** | Verify TrustCache covers `MalumV3DMetal.bundle` and helper tools without override | *PENDING* |
| 11 | `0x0800` | `CSR_ALLOW_UNAUTHENTICATED_ROOT` | **PENDING** | Expected **REQUIRED** for unsealed APFS root (`Macintosh HD`) unless sealed snapshot is used | *PENDING* |
| 12 | `0x1000` | `CSR_ALLOW_RESEARCH_GUESTS` | **PENDING** | Expected **CAN_CLEAR** | *PENDING* |

## 2. Pi Driver Execution Playbook

Never modify the TFTP baseline kernelcache in place. Use `scripts/sip_bisect_helper.py` to
generate per-mask kernelcaches and `pi_bench` commands:

```bash
# 1. Print the ordered 16-step bisect plan (4 preset/isolation + 12 single-bit clear)
python3 scripts/sip_bisect_helper.py plan

# 2. Stage preset & isolation candidates (strict 0x0000, minimal 0x0802, 0x0002, 0x0800)
python3 scripts/sip_bisect_helper.py stage \
  --kc-in build/work/vma2_arm64_e.img \
  --out-dir /tmp/sip-bisect \
  --masks strict,minimal,0x0002,0x0800

# 3. If 0x0802 fails any gate (or to prove every bit individually), stage all 12 single-bit clears
python3 scripts/sip_bisect_helper.py stage \
  --kc-in build/work/vma2_arm64_e.img \
  --out-dir /tmp/sip-bisect \
  --masks all-single-bit

# 4. Pack each candidate with malum_pack.py and boot it on the bench, then restore the TFTP baseline
# 5. Record results in sip_results.json and regenerate this table + minimal mask:
python3 scripts/sip_bisect_helper.py summarize --results /tmp/sip-bisect/sip_results.json
```

Once the smallest passing mask is proven on hardware (and verified with a 30-minute soak), update
`CSR_BASELINE` in `core/kernel/inject_el1_shim.py` on this branch and record the final `pi_bench`
run ID above.

## 3. Stretch Goal: SIP Fully ON (`0x0000`)

If the bisect confirms only `CSR_ALLOW_UNRESTRICTED_FS` (`0x0002`) and
`CSR_ALLOW_UNAUTHENTICATED_ROOT` (`0x0800`) block `0x0000`, reaching full SIP ON requires:

1. **GPU Plug-in & Helper Trust (`0x0002` / `0x0400`):**
   - Place `MalumV3DMetal.bundle` and Malum CLI helpers in a properly generated
     static TrustCache loaded at boot (or signed with an accepted local certificate + TrustCache
     CDHash entry) so `Metal.framework` and AMFI accept them without `CSR_ALLOW_UNRESTRICTED_FS`
     or `CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE`.
2. **Eliminate Runtime `launchctl` Mutations on SIP-Protected Services (`0x0002`):**
   - Apply daemon-diet (`IDLE_DAEMONS` / `IDLE_AGENTS`) and mDNS/time configuration at disk-image
     build time (`disabled.plist` / `/var/db/com.apple.xpc.launchd/disabled.*.plist` or image-time
     setup) instead of invoking `launchctl kickstart` / `disable` against SIP-protected system
     services at runtime (which fails with `rc=150` when SIP blocks FS/launchd writes).
3. **Unauthenticated Root (`0x0800`):**
   - Because Malum boots an unsealed `Macintosh HD` APFS root volume on Pi 5, clearing `0x0800`
     either requires booting from an intact sealed APFS system snapshot (with Malum payloads hosted
     solely on the Data volume + TrustCache) or retaining `0x0800` alongside the existing
     `inject_el1_shim.py` APFS mount patches.
