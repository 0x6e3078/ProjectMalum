# Kernelcache Extension & Separate Kext Loading Research Memo (`KC_APPEND_MEMO.md`)

This memo combines two research items for Project Malum on Raspberry Pi 5 (`BCM2712`, macOS 27.2.1 / `26B131` `kernelcache.release.vma2`):

- **Part I (OpenCore-style KC append):** Whether Malum can append a new executable `LC_SEGMENT_64` after `__LINKEDIT` in `vma2_arm64_e.img` instead of placing kext code inside dead kernelcache slots.
- **Part II (Separate kext loading / AuxKC — formerly `KEXT_LOADING_MEMO.md`):** Whether Malum can load a standard separate kext via macOS's Auxiliary Kernel Collection (`AuxKC` / `kmutil`) mechanism.

**Summary Verdict:**
1. **Do not prototype `feat/kc-append` right now.** Appending a custom `LC_SEGMENT_64` after `__LINKEDIT` is **not** automatically mapped executable by ARM64 XNU (`arm_vm_prot_init()` uses a hardcoded segment-name allowlist), and the `26B131` Mach-O header only has **`0x88` bytes (136 B)** of padding before `__PRELINK_TEXT` (not enough for `LC_SEGMENT_64` + 1 `section_64`). Track 1's RO split (`pectin2/layout`, moving `.rodata` to the dead FairPlayIOKit cipher area + per-file `-Oz`/`-Os`/`-O2`) solves the immediate space problem without touching Mach-O load commands or `arm_vm_prot_init()`.
2. **If Malum ever outgrows the FairPlayIOKit RX + RO slots**, staging a prebuilt **`AuxKC` below `segLOWEST`** via `/chosen/memory-map` (`AuxKC` + `AuxKC-mach_header`) is architecturally cleaner than appending a non-standard segment after `__LINKEDIT`, because XNU `26B131` already contains `arm_auxkc_init()` and `readPrelinkedExtensions(akc_mh, KCKindAuxiliary)`.

---

## Verified `26B131` Kernelcache Layout

Direct inspection of `vma2_extracted.img` (`81,674,240` bytes / `0x4de4000`, `MH_MAGIC_64 = 0xfeedfacf`, `CPU_TYPE_ARM64`, `CPU_SUBTYPE_ARM64E | PTR_AUTH_ABI`, `filetype = 12` / `MH_FILESET`, `ncmds = 227`, `sizeofcmds = 0x3f58`):

| Segment | Virtual Address Range | `vmsize` | File Offset Range | `initprot / maxprot` | `nsects` |
|---|---|---:|---|---:|---:|
| `__TEXT` | `0xfffffe0007004000 .. 0xfffffe0007008000` | `0x00004000` (16 KiB) | `0x00000000 .. 0x00004000` | `1 / 1` (`R--`) | 0 |
| `__PRELINK_TEXT` | `0xfffffe0007008000 .. 0xfffffe000781c000` | `0x00814000` (8.08 MiB) | `0x00004000 .. 0x00818000` | `1 / 1` (`R--`) | 1 |
| `__DATA_CONST` | `0xfffffe000781c000 .. 0xfffffe0007f98000` | `0x0077c000` (7.48 MiB) | `0x00818000 .. 0x00f94000` | `1 / 1` (`R--`) | 0 |
| `__TEXT_EXEC` | `0xfffffe0007f98000 .. 0xfffffe000a868000` | `0x028d0000` (40.81 MiB) | `0x00f94000 .. 0x03864000` | `5 / 5` (`R-X`) | 0 |
| `__PRELINK_INFO` | `0xfffffe000a868000 .. 0xfffffe000ab64000` | `0x002fc000` (2.98 MiB) | `0x03864000 .. 0x03b60000` | `3 / 3` (`RW-`) | 1 |
| `__DATA` | `0xfffffe000ab64000 .. 0xfffffe000ae24000` | `0x002c0000` (2.75 MiB) | `0x03b60000 .. 0x03e20000` | `3 / 3` (`RW-`) | 0 |
| `__LINKEDIT` | `0xfffffe000ae24000 .. 0xfffffe000bde8000` | `0x00fc4000` (15.77 MiB) | `0x03e20000 .. 0x04de4000` | `1 / 1` (`R--`) | 0 |

Additional load commands in the top-level fileset header:
- `216` × `LC_FILESET_ENTRY` (`0x80000035`), including `com.apple.kernel` at `vmaddr = 0xfffffe0007008000`, `fileoff = 0x4000`.
- `LC_UUID` (`0x1b`, 24 B), `LC_BUILD_VERSION` (`0x32`, 24 B), `LC_UNIXTHREAD` (`0x5`, 288 B), and `LC_DYLD_CHAINED_FIXUPS` (`0x80000034`, 16 B).
- **No `LC_CODE_SIGNATURE`** load command exists in the decompressed Mach-O.
- **Confirmed gap facts:**
  - `__TEXT_EXEC` (`0xfffffe0007f98000 + 0x28d0000 = 0xfffffe000a868000`) ends **flush** against `__PRELINK_INFO` (`0xfffffe000a868000`), leaving zero gap to grow `__TEXT_EXEC` in place.
  - `__LINKEDIT` ends at `0xfffffe000bde8000` (`fileoff = 0x4de4000`).
  - **Header padding:** `sizeof(mach_header_64) + sizeofcmds = 0x20 + 0x3f58 = 0x3f78`. The first non-zero payload (`__PRELINK_TEXT`) starts at `0x4000`, leaving only **`0x88` bytes (136 B)** of free header space — room for at most one bare `LC_SEGMENT_64` (72 B, 0 sections), **not** `LC_SEGMENT_64` + 1 `section_64` (152 B).

---

## Part I: Appending an RX Segment After `__LINKEDIT` (OpenCore-Style)

### 1. Does ARM64 XNU map an appended `LC_SEGMENT_64` (RX) executable, or treat it as free?

- **Neither free (if below `topOfKernelData`) nor executable (if custom-named).**
- In XNU's `osfmk/arm64/arm_vm_init.c` (`arm_vm_prot_init()` and `arm_vm_prot_finalize()`, verified in `apple/darwin-xnu` and `xnu-12377.1.9` `osfmk/arm64/sptm/arm_init_sptm.c`), ARM64 XNU does **not** walk arbitrary `LC_SEGMENT_64` commands and honor their `initprot` (`VM_PROT_READ | VM_PROT_EXECUTE`). Instead, it sets page-table permissions on a **hardcoded list of named kernel segments**:
  - `arm_vm_page_granular_ROX(...)` for `__TEXT_EXEC`, `__PLK_TEXT_EXEC`, `__KLD`, `__LAST`, and `__HIB` (when present)
  - `arm_vm_page_granular_RNX(...)` for `__TEXT`, `__PRELINK_TEXT`, `__DATA_CONST`, `__LINKEDIT`
  - `RW` (NX) for `__DATA`, `__PRELINK_INFO`, `__BOOTDATA`
- Everything in `[gPhysBase, topOfKernelData]` is initially mapped into the static kernel virtual address window (`VA = PA - gPhysBase + gVirtBase`) as non-executable data, and `arm_vm_prot_init()` only flips the known executable segments to RX. An unrecognized `LC_SEGMENT_64` appended after `__LINKEDIT` (`0xfffffe000bde8000`) would remain **NX** and trigger an Instruction Abort on the first branch into it.
- **ARM64 branch reachability:** `0xfffffe000bde8000 - 0xfffffe0007f98000 = 0x3e50000` (~62.3 MiB), which *is* within ARM64's ±128 MiB `B`/`BL` range from `__TEXT_EXEC`.
- **Possible workaround (unverified on `26B131`):** Reusing an already-recognized RX segment name present in `26B131`'s `arm_vm_init.c` (strings verified in `vma2_extracted.img` at `0x588a7..0x58a52`: `__LAST`, `__hib_text`, `__BOOTDATA`) or patching `arm_vm_prot_init()` directly to call `arm_vm_page_granular_ROX()` on the appended range. Whether `__LAST` is kept mapped RX past `arm_vm_prot_finalize()` on `26B131` (or unmapped/restricted like `__KLD`) is **unknown** without disassembling `arm_vm_prot_init()` / `arm_vm_prot_finalize()` in `26B131`.

### 2. How do `topOfKernelData` / `boot_args` / `malum-xlate` need to change?

From `boards/raspberry-pi-5/boot/malum_pack.py` (lines 42–49, 260–261, 403, 679–685) and `boards/raspberry-pi-5/boot/malum_el2.c` (lines 25–28):

| Region | Physical Address (`malum_pack.py`) | Size / End |
|---|---|---|
| `PHYS_BASE` / `TC_PA` | `0x42F04000` | `0x100000` (1 MiB slot for External TrustCache) |
| `KC_PA` (`vma2_arm64_e.img`) | `0x43004000` | `0x04DE4000` → ends at **`0x47DE8000`** |
| **Unused gap before DT** | `0x47DE8000 .. 0x48200000` | **`0x00418000` (4,192 KiB / 4.09 MiB)** |
| `DT_PA` (`vma2_pi5.dt`) | `0x48200000` | `< 512 KiB` |
| `BA_PA` (`vma2_boot_args.bin`) | `0x48280000` | `4 KiB` (`0x1000`) |
| `RD_PA` (optional ramdisk) | `0x48400000` | `0` (normal boot) or `358 MiB` |
| `top_kd` (`boot_args.topOfKernelData`) | `(((RD_PA + rd_sz) if rd_sz else (BA_PA + 0x10000)) + 0x3fffff) & ~0x3fffff` | **`0x48400000`** (normal boot) |

- **Up to 4.09 MiB appended after `__LINKEDIT`:** Fits inside the existing `0x47DE8000 .. 0x48200000` gap **without moving `DT_PA`, `BA_PA`, `RD_PA`, or `topOfKernelData`**. Because `topOfKernelData = 0x48400000` is already above `0x48200000`, `arm_vm_init()` starts `avail_start` after `topOfKernelData` + bootstrap page tables and will never allocate those pages as free RAM (`arm_vm_init.c`: `pmap_bootstrap(dynamic_memory_begin)`).
- **Beyond 4.09 MiB:** `DT_PA`, `BA_PA`, `RD_PA`, `malum_el2.c` (`BOOT_ARGS_PA`, `RAMDISK_PA`), and `top_kd` must all shift upward together (keeping 16 KiB / 4 MiB alignment). In addition, `malum_pack.py` asserts `STAGE_ADDR + total_sz < MBOX_BUF_PA` (`0x00080000 + total_sz < 0x06000000`, ~95.5 MiB total packed image; currently ~82.2 MiB, leaving ~13.3 MiB before `MBOX_BUF_PA` would also have to move).
- **Other host checks:** `core/kernel/extract_ipsw.py` (`validate_flat_layout`) enforces flat `vmaddr - 0xfffffe0007004000 == fileoff` for every file-backed segment, so any appended segment must start at `vmaddr = 0xfffffe000bde8000`, `fileoff = 0x4de4000` (16 KiB aligned).

### 3. Does anything check the KC (hashes, signatures, fixup chains) that would reject it?

- **IM4P / IM4M Secure Boot signature:** Not checked on Pi 5; `malum_pack.py` boots the raw extracted Mach-O directly from EL2 (`malum_el2.c`) with no iBoot.
- **Mach-O `LC_CODE_SIGNATURE`:** Not present in `vma2_extracted.img`.
- **corecrypto FIPS `__TEXT_EXEC` HMAC:** Already bypassed by `core/kernel/malum_xlate.py` (`CORECRYPTO_FIPS_PATCHES`, 3 sites). Appending after `__LINKEDIT` does not modify `__TEXT_EXEC` bytes anyway.
- **`LC_DYLD_CHAINED_FIXUPS` (`0x80000034`):** Fixup chains reference offsets within `__LINKEDIT` and existing segments. Appending after `__LINKEDIT` without moving `__LINKEDIT` leaves all existing fixup chains intact, provided the appended code uses direct addresses/offsets (like `malum-kext`) and does not require `dyld` chained fixups.
- **CTRR / KTRR / SPTM:** Absent on BCM2712 Cortex-A76 (pure EL1, `HCR_EL2.VM = 0`).
- **XNU `PTOV` / `phystokv` bounds:** Verified in `26B131` `arm_vm_init.c` strings (`%s: PTOV table limit exceeded; segment va = 0x%llx, size = 0x%llx`). Adding one segment adds one `ptov` entry, which is well within the table limit as long as the segment is contiguous and 16 KiB aligned.

### 4. How does OpenCore do it — arm64e/fileset or x86_64 only?

- **x86_64 only.** OpenCore's `Library/OcAppleKernelLib/KernelCollection.c` (and `PrelinkedContext.c`) supports injecting kexts into **x86_64** `MH_FILESET` Kernel Collections (macOS 11+ on Intel):
  - It appends prelinked kext Mach-O payloads, emits a new `LC_SEGMENT_64` covering the injected kexts with `VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE` (`KernelCollection.c:133–136`), emits an `LC_FILESET_ENTRY` per injected kext (`KernelCollection.c:94–97`), and relocates header/segment layout when `MachHeader->CommandsSize + sizeof(*MachHeader)` lacks padding (`KernelCollection.c:203–205`).
  - It explicitly targets x86_64 without PAC (`KernelCollection.c:484`: *"For isAuth, this is because x86 does not support Pointer [Authentication]"*) and has **no arm64 / arm64e fileset KC implementation**.
  - On x86_64 XNU, segment permissions are derived differently and do not enforce ARM64's `arm_vm_prot_init()` hardcoded segment allowlist.

### Part I Conclusion

Appending an arbitrary RX segment after `__LINKEDIT` does **not** work out of the box on ARM64 XNU without either patching `arm_vm_prot_init()` or relying on an unverified hardcoded RX segment name (`__LAST`), and header padding is only `0x88` bytes. Because Track 1 (`pectin2/layout`) provides 508 KiB of RO space plus >200 KiB of RX headroom with zero Mach-O header or XNU VM changes, **prototyping `feat/kc-append` is not warranted right now**.

---

## Part II: Separate Kext Loading via AuxKC / `kmutil` (formerly `KEXT_LOADING_MEMO.md`)

Could Malum load a real, separate kext the normal macOS way (Auxiliary Kernel Collection / `kmutil`) instead of patching code into dead kernelcache slots?

### 1. What our boot chain lacks compared to iBoot

On Apple Silicon (and `Virtualization.framework` `AVPBooter` — see Apple Platform Security Guide and `openzfsonosx/vz-kext-loader` on macOS 12–27):

1. **No live kext loading:** Since macOS 11, third-party kexts on ARM64 cannot be loaded dynamically into a running kernel. `kmutil load` stages the kext, writes NVRAM `one-time-boot-command=kcgen`, and requires a reboot.
2. **`kcgen` double-boot + LocalPolicy + SEP:** On reboot, iBoot honors `one-time-boot-command=kcgen`, boots the Recovery-volume `kcgen` ramdisk, and `kcgend` links the Auxiliary Kernel Collection (`AuxKC`) against the Boot Kernel Collection (`BKC`), signs its hash (`auxi`/`auxp`) into the machine's `LocalPolicy` via the Secure Enclave (SEP), clears `one-time-boot-command`, and reboots into macOS. On Pi 5, Malum has **no iBoot, no LLB, no SEP, no LocalPolicy** (`26B131` kernelcache string: `Image4: unable to load local policy`), and **no `kcgen` boot-command handler**.
3. **iBoot AuxKC memory staging & DeviceTree handoff:** Verified directly from `26B131` `vma2_extracted.img` (`arm_vm_init.c` strings at `0x588a7..0x58a52`) and XNU `osfmk/arm/arm_init.c` / `osfmk/arm64/sptm/arm_init_sptm.c` (`xnu-12377.1.9`):
   - iBoot loads the `AuxKC` Mach-O (`MH_FILESET`) into physical memory **strictly below `segLOWEST`** (the start of the BootKC):
     - `26B131` assert: `auxkc_base (%p) not below segLOWEST (%p)`
     - `26B131` assert: `segLOWESTAuxKC (%p) not equal to segLOWEST (%p). auxkc_mh: %p, auxkc_base: %p`
   - iBoot records both `AuxKC` and `AuxKC-mach_header` entries in `/device-tree/chosen/memory-map`.
   - Early in boot, XNU calls `arm_auxkc_init()`, registers the header with `PE_set_kc_header(KCKindAuxiliary, akc_mh, base, slide)`, maps the AuxKC's own `__TEXT_EXEC` / `__DATA` segments using XNU's built-in AuxKC protection paths, and later `libsa/bootstrap.cpp` calls `readPrelinkedExtensions(akc_mh, KCKindAuxiliary)` to instantiate the kexts in `OSKext`.

### 2. Is SIP-off on `26B131` enough?

- **No.** Disabling SIP (`csr_active_config`, currently `0x1ff7` in `core/kernel/inject_el1_shim.py`) only relaxes kext code-signature checks inside `kmutil` / `OSKext`. It does **not** re-enable dynamic runtime kext loading on ARM64, nor does it bypass the iBoot / LocalPolicy / `kcgen` / `/chosen/memory-map` AuxKC boot handoff.
- Even inside Apple's own `Virtualization.framework` (`openzfsonosx/vz-kext-loader`), loading an unsigned or third-party kext on macOS 26/27 requires Permissive Security + SIP off + Authenticated Root off + patching `validate_boot_object` in LLB/AVPBooter/iBoot + patching `_validate_acm_context` in the kernelcache + running the `kcgen` double-boot.

### 3. What would have to be added to Malum's loader to support AuxKC

To load a separate Malum kext via XNU's native `AuxKC` path without iBoot/SEP:
1. **Build an `AuxKC` (`MH_FILESET`) linked against the `26B131` BootKC** (either via `kmutil create` on a macOS host or an offline fileset linker), then run `core/kernel/malum_xlate.py` PAC-stripping on the AuxKC's `__TEXT_EXEC` (since BCM2712 Cortex-A76 lacks ARMv8.3-A `FEAT_PAuth`).
2. **Stage the AuxKC below `KC_PA` in `boards/raspberry-pi-5/boot/malum_pack.py`:** Shift `KC_PA` upward (or `PHYS_BASE`/`TC_PA` downward) so `auxkc_base < segLOWEST` and `segLOWESTAuxKC == segLOWEST` (matching `26B131`'s `arm_vm_init.c` asserts), and keep the TrustCache below `segLOWEST` as required (`TrustCache region is in an unexpected place`).
3. **Populate `/device-tree/chosen/memory-map`:** Add `AuxKC` (`<pa, size>`) and `AuxKC-mach_header` (`<pa, size>`) properties in `malum_pack.py` (the exact DeviceTree keys verified in `26B131` `vma2_extracted.img`).
4. **Open unknowns (marked explicitly as unknown):**
   - **Unknown:** Whether `26B131`'s `arm_auxkc_init()` or `OSKext` checks additional `/chosen/asmb` LocalPolicy fields (`lp-sip0`, `lp-sip1`, `lp-stng`, or `auxi`/`auxp` digests) before allowing `KCKindAuxiliary` to initialize, or whether `csr_active_config` + `amfi_get_out_of_my_way=1` suffices once `AuxKC` is staged in `/chosen/memory-map`.
   - **Unknown:** Whether `26B131`'s `arm_auxkc_init()` attempts PAC-signing (`arm_slide_rebase_and_sign_image`) on AuxKC fixups in a way that requires additional `malum_xlate.py` coverage or zero-slide handling.
   - **Unknown:** Whether `kmutil create` on a macOS host can generate a clean `vma2` AuxKC offline without a live `kcgen` environment.

### 4. What it would buy us vs. the cost

| Factor | Dead-Slot Patching (`pectin2/layout`: RX1 + RO + RW) | Appended Segment (`feat/kc-append`) | Native `AuxKC` below `segLOWEST` |
|---|---|---|---|
| **Available code/data space** | ~444 KiB RX + 508 KiB RO + 24 KiB RW (already ample) | Up to 4.09 MiB in existing gap (unbounded if `DT_PA` shifts) | Unbounded (limited only by RAM below `KC_PA`) |
| **Linux-only host build** | Yes (`clang` + `ld.lld` + Python) | Yes | **No** (needs macOS `kmutil` or custom `MH_FILESET` linker) |
| **XNU VM / `arm_vm_prot_init` risk** | None (uses existing `__TEXT_EXEC` / `__DATA_CONST` / `__DATA`) | High (custom segments stay NX; header pad is only `0x88` B) | Low-Medium (uses XNU's own `arm_auxkc_init()`, but `/chosen/asmb` policy checks are unknown) |
| **macOS update portability** | Must re-verify dead slot VAs per build | Must re-verify header padding & `arm_vm_prot_init` | Best long-term decoupling from dead-slot VAs, plus real `OSKext` / `kextstat` lifecycle |

**Recommendation:** Stay on Track 1 (`pectin2/layout`) for round 2. Revisit native `AuxKC` staging (not `LC_SEGMENT_64` appending after `__LINKEDIT`) only if Malum's kernel driver footprint ever approaches the FairPlayIOKit RX + RO ceiling.

---

## Sources Cited

- **Local `26B131` kernelcache binary:** `/mnt/build/ProjectMalum/baseline-20261208/vma2_extracted.img` (Mach-O header, segment table, `LC_FILESET_ENTRY` table, and `arm_vm_init.c` strings at `0x58700..0x58c00`).
- **Project Malum loader & translator:** `boards/raspberry-pi-5/boot/malum_pack.py`, `boards/raspberry-pi-5/boot/malum_el2.c`, `core/kernel/malum_xlate.py`, `core/kernel/inject_el1_shim.py`, `core/kernel/extract_ipsw.py`.
- **XNU source:** `osfmk/arm64/arm_vm_init.c` (`arm_vm_prot_init`, `arm_vm_prot_finalize`, `topOfKernelData`), `osfmk/arm/arm_init.c` / `osfmk/arm64/sptm/arm_init_sptm.c` (`xnu-12377.1.9`, `arm_auxkc_init`, `PE_set_kc_header`), `pexpert/pexpert/pexpert.h` (`KCFormatFileset`, `KCKindAuxiliary`), `libsa/bootstrap.cpp` (`readPrelinkedExtensions`).
- **OpenCore:** `acidanthera/OpenCorePkg` `Library/OcAppleKernelLib/KernelCollection.c` (x86_64 `MH_FILESET` injection, lines 94–97, 133–136, 203–205, 484).
- **Apple Silicon AuxKC / `kcgen` architecture:** Apple Platform Security Guide (LocalPolicy / AuxKC / `smb2`) and `openzfsonosx/vz-kext-loader` (macOS 12–27 `kcgen` / `LocalPolicy` / `bputil` / `kmutil` workflow).
