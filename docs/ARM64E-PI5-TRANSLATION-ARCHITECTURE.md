# `ravyn-arm64e-xlate`: Architecture & Multi-Week Engineering Specification

**Running Unmodified Apple macOS Big Sur (`11.6` / `20G165`) `arm64e` Userspace on Plain ARMv8.2-A Raspberry Pi 5 (`BCM2712` / Cortex-A76) at ≤ 3% Performance Overhead**

- **Document Status:** Master Architecture & Implementation Blueprint (v1.0)
- **Date:** 2026-11-22
- **Target Hardware:** Raspberry Pi 5 Model B, 8 GiB (`BCM2712`, 4× ARM Cortex-A76 @ 2.4 GHz, ARMv8.2-A, plain `arm64`, **no** `FEAT_PAuth`)
- **Development Vehicle:** Custom QEMU `ravyn-pi5-core` (`/mnt/build/ravynOS/arm64/build/qemu-pi5-core/qemu-system-aarch64`) with `-cpu cortex-a76` + custom TCG verification telemetry
- **Target Workload:** Unmodified Apple macOS Big Sur `11.6` (`20G165`) `arm64e` system binaries, `dyld`, 424.5 MB `dyld_shared_cache_arm64e`, `launchd`, `WindowServer`, `Finder`, `Dock`, `ControlCenter`, `JavaScriptCore`, and third-party `arm64`/`arm64e` binaries — **zero bytes modified on disk**
- **Performance Goal:** **≤ 3.0% steady-state CPU overhead** (projected **0.5% – 1.5%**) relative to native plain `arm64` code on Cortex-A76
- **Companion Baseline:** Full macOS Big Sur Desktop (`boot-274` on `arm64/images/apfs-root-desktop.raw`) already boots and runs interactively on our plain-`arm64` Darwin/XNU kernel (`kernel-recovery-apfs.candidate`, Candidate `214`) under `-cpu neoverse-v1` (hardware PAuth reference). This specification defines how to eliminate the `neoverse-v1` dependency and bring that exact same unmodified Big Sur Desktop to real Cortex-A76 silicon at near-native speed.

---

## Table of Contents

1. [Executive Summary & Why ≤ 3% Is Achievable](#1-executive-summary--why--3-is-achievable)
2. [Silicon & ISA Delta: Apple M1/A12 (`arm64e`) vs Raspberry Pi 5 (`BCM2712` Cortex-A76)](#2-silicon--isa-delta-apple-m1a12-arm64e-vs-raspberry-pi-5-bcm2712-cortex-a76)
3. [Full Empirical Opcode Census of Big Sur 11.6 `arm64e` Userspace](#3-full-empirical-opcode-census-of-big-sur-116-arm64e-userspace)
4. [System Architecture: The Four-Tier `ravyn-arm64e-xlate` Pipeline](#4-system-architecture-the-four-tier-ravyn-arm64e-xlate-pipeline)
5. [Bit-Exact Instruction Translation Specification & Encoding Proofs](#5-bit-exact-instruction-translation-specification--encoding-proofs)
6. [EL0 Trampoline Islands: Design, Allocation & Fault-Exact Stubs](#6-el0-trampoline-islands-design-allocation--fault-exact-stubs)
7. [Data-in-Code Safety, Code Signing (`cs_validate_page`) & Shadow Pages](#7-data-in-code-safety-code-signing-cs_validate_page--shadow-pages)
8. [SMP Concurrency, ARMv8 CMODX Rules & `MAP_JIT` / Self-Modifying Code](#8-smp-concurrency-armv8-cmodx-rules--map_jit--self-modifying-code)
9. [Kernel `ravyn_arm64e=2` Identity-PAC ABI & Exact XNU Integration Map](#9-kernel-ravyn_arm64e2-identity-pac-abi--exact-xnu-integration-map)
10. [Vectorized Page-In Scanner Design (< 2 µs / 16 KiB Page)](#10-vectorized-page-in-scanner-design--2-µs--16-kib-page)
11. [Custom QEMU (`qemu-pi5-core`) Telemetry & Verification Harness](#11-custom-qemu-qemu-pi5-core-telemetry--verification-harness)
12. [Performance Overhead Budget & Benchmark Methodology](#12-performance-overhead-budget--benchmark-methodology)
13. [Multi-Week Execution Roadmap (Phases 0–4) & Acceptance Gates](#13-multi-week-execution-roadmap-phases-04--acceptance-gates)
14. [Risk Register, Edge-Case Matrix & Non-Negotiable Invariants](#14-risk-register-edge-case-matrix--non-negotiable-invariants)

---

## 1. Executive Summary & Why ≤ 3% Is Achievable

### 1.1 Why Naive Approaches Fail

| Approach | Fatal Flaw | Typical Overhead |
|---|---|---|
| **Pure EL1 Trap-and-Emulate (`ESR_EC_UNKNOWN`)** | Every `RETAB`, `BLRAA`, `BRAA`, `LDRAA`, `PAC*`, `AUT*` triggers an EL0→EL1→EL0 exception (~80–150 cycles on Cortex-A76). Objective-C/C++/Swift execute one of these every ~20–40 dynamic instructions. | **+300% to +900%** (4×–10× slower) |
| **Full Dynamic Binary Translation (QEMU TCG / Rosetta 2-style JIT)** | Translating all code into a separate code cache destroys I-cache locality, bloats RAM across the 424.5 MB `dyld_shared_cache_arm64e`, requires indirect-branch dispatch tables, and breaks PC-relative addressing / DWARF unwind / stack traces. | **+15% to +35%** |
| **Offline Disk Patching** | Breaks Apple's `LC_CODE_SIGNATURE` / `CodeDirectory` SHA-256 hashes (`cs_validate_page` / AMFI / Sealed System Volume), fails on `MAP_JIT` (`JavaScriptCore`), and fails on third-party downloads. | Breaks OS security & JIT |

### 1.2 The Structural Insight That Unlocks 0.5% – 1.5% Overhead

Three hard facts align uniquely in our favor on Raspberry Pi 5:

1. **97.8% of Apple Big Sur `arm64e` code is ALREADY 100% native Cortex-A76 hardware** (including `FEAT_LSE` atomics, `FEAT_LRCPC` `LDAPR*`, `FEAT_FP16`, `FEAT_DotProd`, `FEAT_RDM`, `TBI0`, and **native hardware 16 KiB page tables `TGran16=1`**).
2. **Another ~1.05% (`pacibsp`, `paciasp`, `autibsp`, `autiasp`, `bti`) live in ARMv8 HINT space (`0xD5032xxx`)** and execute as **single-cycle hardware `NOP`s on Cortex-A76 with zero traps**.
3. **99.7% of the remaining ~1.15% trapping instructions have an EXACT 1-to-1, 32-bit, same-PC native ARMv8.2-A replacement** (`RETAB → RET`, `BLRAA* → BLR`, `BRAA* → BR`, in-range `LDRAA/B → LDR/LDUR`, `PAC*/AUT*/XPAC* → NOP`).
4. **The remaining ~0.03% non-1:1 tail** (out-of-range `LDRAA`/`LDRAB`, `FJCVTZS`, `FCMLA`/`FCADD`, `FLAGM`, `PACGA`) is eliminated from hot paths via **±128 MiB EL0 Trampoline Islands** (`B stub` → 3-to-15 cycle native ARMv8.2 micro-stub → `B pc+4`), backed by a minimal assembly EL1 fast-path and an architecturally exact C oracle.

Because 99.97% of rewritten code stays **at the exact same virtual address with the exact same 32-bit instruction width**:
- **Zero PC-relative relocation** (`ADRP`, `ADR`, `B`, `BL`, `CBZ`, `TBZ`, `LDR literal`, jump tables, `__unwind_info`, Swift/ObjC metadata, and crash backtraces all remain 100% untouched).
- **Zero code-cache RAM duplication** (the translated 424.5 MB shared cache is shared once across all processes via XNU's `vm_shared_region` / `vnode_pager`).
- **Zero branch-predictor degradation** (`RETAB → RET` keeps Cortex-A76's 16-entry Return Address Stack working at 100% hit rate; `BLRAA → BLR` keeps the indirect branch predictor intact).
- **Zero disk modification & full AMFI compatibility** (translation runs inside the kernel pager *after* `cs_validate_page()` verifies Apple's original SHA-256 page hash and *before* the page is ever mapped executable in EL0).

---

## 2. Silicon & ISA Delta: Apple M1/A12 (`arm64e`) vs Raspberry Pi 5 (`BCM2712` Cortex-A76)

Apple Big Sur `11.6` `arm64e` binaries are compiled with `-arch arm64e` (baseline ISA: **Apple A12 / ARMv8.3-A** + Apple M1 runtime-dispatched optional extensions). Our XNU kernel itself is compiled as **plain `arm64`** (`CPU_SUBTYPE_ARM64_ALL`, unsigned kernel ABI).

### 2.1 Feature-by-Feature Hardware Comparison

| Architecture Feature | Apple M1 (`T8103`) | Pi 5 `BCM2712` (Cortex-A76) | Big Sur `arm64e` Impact & Handling |
|---|---|---|---|
| **Base ISA** | ARMv8.4-A / v8.5-A subset | **ARMv8.2-A** (+ selected v8.3/v8.4) | Core integer/FP/NEON 100% identical |
| **Hardware 16 KiB Pages (`TGran16`)** | `1` (Native 16 KiB) | **`1` (Native 16 KiB!)** | **0% overhead!** Pi 5 Cortex-A76 supports `TCR_EL1.TG0=0b10` / `TG1=0b01` natively (unlike Pi 3 A53 / Pi 4 A72). |
| **47/48-bit VA + `TBI0` (Top-Byte Ignore)** | Yes (`T0SZ=17`, `TBI0=1`) | **Yes (`T0SZ=17`, `TBI0=1`)** | **0% overhead!** ObjC tagged pointers (`bit 63`) and 47-bit `libobjc` masks work natively. |
| **Atomics (`FEAT_LSE`: `LDADD`, `CAS`, `SWP`)** | Yes | **Yes (Native HW)** | **0% overhead!** |
| **Unaligned atomics, `LDAR`, `STLR`, `LDAPR` inside 16 bytes (`FEAT_LSE2`)** | Yes | No (alignment fault) | Emulated on the fault with one `CASP` or `CAS` of the aligned bytes (`malum-xlate/lse2_emulate.h`). Unaligned `LDXR`/`STXR` still end in SIGBUS. `LDP`/`STP` of 16 bytes and unaligned `LDR`/`STR` don't fault, so their atomicity can't be added. |
| **Release-Consistency Load (`FEAT_LRCPC`: `LDAPR*`)** | Yes | **Yes (Native HW)** | **0% overhead!** All 5,959 `LDAPR*` in Big Sur shared cache run natively. |
| **FP16 & DotProd (`FEAT_FP16`, `FEAT_DotProd`, `FEAT_RDM`)** | Yes | **Yes (Native HW)** | **0% overhead!** Advertised honestly in `commpage`. |
| **Crypto (`AES`, `PMULL`, `SHA1`, `SHA256`, `CRC32`)** | Yes | **Yes (Native HW)** | **0% overhead!** Note: Pi 5 BCM2712 implements ARMv8 Crypto Extensions (verify on silicon; fallback via `commpage` if disabled). |
| **Pointer Authentication (`FEAT_PAuth`, `FEAT_FPAC`)** | Yes | **NO (`ISAR1.APA/API/GPA/GPI = 0`)** | **Primary translation target** (`ravyn-arm64e-xlate` Tiers 0–3). |
| **Complex Numbers (`FEAT_FCMA`: `FCMLA`, `FCADD`)** | Yes | **NO (`ISAR1.FCMA = 0`)** | Advertise `0` in `commpage`. The EL1 shim emulates them (`fcma_emulate.h`), because `libBLAS` uses them without asking. |
| **JS Float-to-Int (`FEAT_JSCVT`: `FJCVTZS`)** | Yes | **NO (`ISAR1.JSCVT = 0`)** | Advertise `0` in `commpage` + Tier 2/3 15-cycle stub for 267 static sites. |
| **Flag Manipulation (`FEAT_FlagM`: `CFINV`, `RMIF`, `SETF8/16`)** | Yes | **NO (`ISAR0.TS = 0`)** | Tier 3 EL1 fast-path (+ Tier 2 if ever hot); only 61 static sites in 404 MB. |
| **Float Round-to-Int (`FEAT_FRINTTS`: `FRINT32/64`)** | Yes | **NO (`ISAR1.FRINTTS = 0`)** | Tier 3 EL1 fast-path; literally **1** static site in 404 MB. |
| **Branch Target ID (`FEAT_BTI`)** | Hint-space | **Hardware NOP (0%)** | `bti` encodings are in HINT space (`0xD503241F..`), free NOP on A76. |
| **Apple `APRR` / `SPRR` (`S3_6_C15_C1_5`, `S3_4_C15_*`)** | Custom MSR | **NO (Traps `ESR_EC=0x18`)** | Advertise `APRR=0` in `commpage` + `MAP_JIT` fallback + EL1 MSR handler for 274 static sites. |
| **Apple Matrix Coprocessor (`AMX`, `0x00201xxx`)** | Custom Coprocessor | **NO** | Advertise `hw.optional.amx_version = 0` in `sysctl`/`commpage` → `Accelerate`/`BNNS` take native NEON path automatically. |
| **`SHA3` / `SHA512` / `FHM`** | Yes | **NO** | Advertise `0` in `commpage` → `corecrypto` selects native `SHA256`/NEON paths. The EL1 shim emulates all three for programs that use them without asking. |

### 2.2 Cortex-A76 Microarchitectural Parameters That Govern Our Design

From the ARM Cortex-A76 Technical Reference Manual (DDI 0515):
- **Decode & Dispatch:** 4-wide superscalar out-of-order core (`4 insns/cycle` fetch/decode, 128-entry ROB). HINT/NOP instructions are discarded in rename/dispatch and frequently occupy otherwise unused decode slots (hence 1.2% static NOPs cost only ~0.2–0.4% dynamic cycles, not 1.2%).
- **Caches:** 64 KiB L1I (4-way VIPT, 64-byte lines), 64 KiB L1D (4-way PIPT, 64-byte lines), 512 KiB private L2 per core, 2 MiB shared L3 on BCM2712.
- **I/D Coherency (`CTR_EL0`):** `IDC = 0`, `DIC = 0` (explicit software maintenance required when modifying instructions: `DC CVAU` per modified 64B cache line → `DSB ISH` → `IC IVAU` → `DSB ISH` → `ISB`).
- **Branch Prediction:** 16-entry Return Address Stack (RAS) keyed specifically on `BL`/`BLR` + `RET` pairs, plus multi-level BTB + indirect branch predictor. Rewriting `RETAB → RET` and `BLRAA → BLR` preserves **100% of hardware RAS and BTB accuracy**.
- **Exception Overhead:** EL0 → EL1 synchronous trap (`ESR_EC_UNKNOWN`) + minimal register save/restore + `ERET` costs ~70–120 cycles on Cortex-A76 (and ~250–450 cycles if it falls through to C `sleh_synchronous()`). Eliminating >99.9% of runtime traps is mandatory to beat 3%.

---

## 3. Full Empirical Opcode Census of Big Sur 11.6 `arm64e` Userspace

All numbers below were measured directly on **2026-11-22** against our extracted unmodified Apple Big Sur `11.6` (`20G165`) binaries in `/mnt/build/ravynOS/arm64/build/bigsur-base/`.

### 3.1 Full 404.80 MiB `dyld_shared_cache_arm64e` `__TEXT` Census (`106,115,072` Instructions)

| Instruction Family | Exact Count | % of `__TEXT` | Tier | Translation Action |
|---|---:|---:|---|---|
| **Total 32-bit instructions scanned** | **106,115,072** | **100.0000%** | — | Full `__TEXT` mapping (`404.80 MiB`) |
| `HINT_PAC` (`pacibsp`, `paciasp`, `autibsp`, `autiasp`, `xpaclri`, etc.) | `1,043,987` | `0.9838%` | **Tier 0** | **Untouched — Native HW NOP on Cortex-A76** |
| `HINT_BTI` (`bti c/j/jc`) | `180` | `0.0002%` | **Tier 0** | **Untouched — Native HW NOP on Cortex-A76** |
| `LDAPR*` (`FEAT_LRCPC`) | `5,959` | `0.0056%` | **Tier 0** | **Untouched — Native HW on Cortex-A76** |
| `RETAB` (`0xD65F0FFF`) / `RETAA` (`0xD65F0BFF`) | `670,658` / `0` | `0.6320%` | **Tier 1** | 1:1 in-place → `RET` (`0xD65F03C0`) |
| `BLRAA` / `BLRAAZ` / `BLRAB` / `BLRABZ` | `300,903` / `106,941` / `165` / `0` | `0.3845%` | **Tier 1** | 1:1 in-place → `BLR Xn` (`0xD63F0000 \| Rn<<5`) |
| `BRAA` / `BRAAZ` / `BRAB` / `BRABZ` | `145,662` / `7,219` / `1,933` / `0` | `0.1459%` | **Tier 1** | 1:1 in-place → `BR Xn` (`0xD61F0000 \| Rn<<5`) |
| `LDRAA` / `LDRAB` (**in-range, 1:1 rewritable**) | `211,323` / `135` | `0.1993%` | **Tier 1** | 1:1 in-place → `LDR`/`LDUR`/`LDR pre-idx` |
| `PAC*` (1-src/2-src: `PACIA/B/DA/B`, `PACIZA/B/DZA/B`) | `132,150` | `0.1245%` | **Tier 1** | 1:1 in-place → `NOP` (`0xD503201F`) |
| `AUT*` (1-src/2-src: `AUTIA/B/DA/B`, `AUTIZA/B/DZA/B`) | `40,831` | `0.0385%` | **Tier 1** | 1:1 in-place → `NOP` (`0xD503201F`) |
| `XPACI` / `XPACD` | `10,775` / `40,254` | `0.0481%` | **Tier 1** | 1:1 in-place → `NOP` (verified by Tier 3 oracle; see §5.4) |
| **`LDRAA` / `LDRAB` (OUT-OF-RANGE offset)** | **`39,418` / `433`** | **`0.0376%`** | **Tier 2/3** | **EL0 16-byte Trampoline Stub (`B stub`)** |
| `FCMLA` / `FCADD` (`FEAT_FCMA`) | `411` | `0.0004%` | **Tier 2/3** | Gated by `commpage`; EL1 fast-path + NEON stub if hot |
| `FJCVTZS` (`FEAT_JSCVT`) | `267` | `0.0003%` | **Tier 2/3** | Gated by `commpage`; EL1 fast-path + 15-cycle stub if hot |
| `FLAGM` (`CFINV`, `RMIF`, `SETF8/16`) | `61` | `0.0001%` | **Tier 3** | EL1 fast-path |
| `PACGA` (Generic Pointer Auth) | `11` | `0.00001%` | **Tier 3** | EL1 deterministic keyed hash (`APGAKey` → `Xd[63:32]`) |
| `FRINT32/64` (`FEAT_FRINTTS`) | `1` | `0.000001%` | **Tier 3** | EL1 fast-path |
| Apple `CRn=15` MSR/MRS (`S3_6_C15_C1_5`, `S3_4_C15_C10_6`, `S3_4_C15_C2_7`) | `274` | `0.0003%` | **Tier 3** | Gated by `APRR=0` in `commpage`; EL1 `SPRR`/`APRR` handler |
| Apple `AMX` (`0x00201xxx` in `Accelerate`/`BNNS`) | `153,274` | `0.1444%` | **Never Exec** | Strictly runtime-gated by `hw.optional.amx_version == 0` |

### 3.2 Critical Discovery: `LDRAA` / `LDRAB` Offset Breakdown (`251,309` Sites)

Disassembling live hits from `dyld_shared_cache_arm64e` with `llvm-mc -triple=arm64e-apple-darwin` revealed a **crucial architectural finding** that would have wrecked a naive 1:1-only rewriter:

```asm
; Real instructions extracted from Big Sur 11.6 dyld_shared_cache_arm64e:
ldraa   x3, [x2, #3584]!      ; W=1, offset=+3584 -> OUT OF RANGE for LDR pre-idx [-256, +255]!
ldraa   x9, [x8, #48]!        ; W=1, offset=+48   -> 1:1 rewritable: ldr x9, [x8, #48]!
ldraa   x9, [x8, #40]!        ; W=1, offset=+40   -> 1:1 rewritable: ldr x9, [x8, #40]!
ldraa   x2, [x1, #8]!         ; W=1, offset=+8    -> 1:1 rewritable: ldr x2, [x1, #8]!
```

Exact distribution across all `251,309` `LDRAA`/`LDRAB` instructions in `dyld_shared_cache_arm64e`:
- **`W=1` (pre-index writeback), `-256 ≤ off ≤ +255`:** `203,217` (**80.9%**) → **1:1 `LDR Xt, [Xn, #simm9]!`**
- **`W=1` (pre-index writeback), `|off| > 255`:** `37,619` (**15.0%**) → **Tier 2 EL0 Trampoline**
- **`W=0` (no writeback), `0 ≤ off ≤ +4088`:** `268` (**0.1%**) → **1:1 `LDR Xt, [Xn, #uimm12*8]`**
- **`W=0` (no writeback), `-256 ≤ off < 0`:** `7,973` (**3.2%**) → **1:1 `LDUR Xt, [Xn, #simm9]`**
- **`W=0` (no writeback), `-4096 ≤ off < -256`:** `2,232` (**0.9%**) → **Tier 2 EL0 Trampoline**

**Key takeaway:** Without **Tier 2 EL0 Trampoline Islands**, those **39,851** out-of-range `LDRAA`/`LDRAB` instructions (large C++ vtable / ObjC / Swift / `__AUTH` offset loads) would trap to EL1 on every call! With Tier 2 trampolines, **every single one executes in 3–4 cycles with zero EL1 traps**.

### 3.3 Standalone System Binaries (`llvm-objdump` Exact Census)

| Binary | Total Insns | HW NOP (`pacibsp`/`autibsp`/`bti`) | `RETAB` | `BLRAA*`/`BRAA*` | `LDRAA` | `PAC*`/`AUT*`/`XPAC*` | Non-1:1 Tail |
|---|---:|---:|---:|---:|---:|---:|---:|
| `/usr/lib/dyld` | `108,665` | `1,857` (1.71%) | `1,188` (1.09%) | `1,155` (1.06%) | `636` (0.59%) | `1,063` (0.98%) | `0` |
| `/sbin/launchd` | `66,738` | `1,382` (2.07%) | `705` (1.06%) | `523` (0.78%) | `0` | `383` (0.57%) | `0` |
| `/bin/bash` | `118,400` | `1,545` (1.30%) | `1,171` (0.99%) | `294` (0.25%) | `0` | `0` | `0` |

---

## 4. System Architecture: The Four-Tier `ravyn-arm64e-xlate` Pipeline

```mermaid
flowchart TD
    A["Disk / APFS / Shared Cache 16 KiB Page"] --> B["vnode_pager / vm_shared_region_slide_page_v3"]
    B --> C["cs_validate_page() — Verify Original Apple SHA-256 Hash"]
    C -->|Hash Fail| D["Standard AMFI / CS_KILL Handling"]
    C -->|Hash Valid| E{"Executable Pure-Code Range?\n(S_ATTR_PURE_INSTRUCTIONS minus LC_DATA_IN_CODE)"}
    E -->|No: Data / Ambiguous / JIT| F["Map Original Page Directly (Zero Pre-Scan)"]
    E -->|Yes| G["Allocate/Populate Translated Shadow Page"]
    G --> H["Tier 1: Vectorized 4-Word Pre-Map Scanner (< 2 us)\n1:1 Rewrite RETAB/BLRAA/BRAA/LDRAA-in-range/PAC/AUT/XPAC"]
    H --> I["DC CVAU (dirty lines) + DSB ISH"]
    I --> J["Install R-X PTE in ARM64 16 KiB Page Table"]
    F --> J
    J --> K["EL0 Native Execution on Cortex-A76"]
    K -->|"99.97% of Dynamic Insns"| K
    K -->|"Tier 0: HINT PAC/BTI + LDAPR + LSE"| K
    K -->|"0.03% Unpatched / OOR LDRAA / FJCVTZS / FCMA / PACGA / JIT"| L["EL0->EL1 Sync Exception (ESR_EC = 0x00 or 0x18)"]
    L --> M["Tier 3A: Minimal ASM Fast-Path in locore.s (~60 cycles)"]
    M -->|"Cold / Simple Op"| N["Emulate + Increment Site Hit Counter + ERET"]
    M -->|"Complex (PACGA / FCMA / MSR / First-Hit Patch)"| O["Tier 3B: C Handler sleh_arm64e_emulate()"]
    O -->|"1:1 Eligible (JIT/Ambiguous Page)"| P["CMODX-Safe Shadow Copy + PTE Swap + ERET"]
    O -->|"Hot Non-1:1 Site (hits >= 64) & Pool <= 128 MiB"| Q["Tier 2: Emit 16B Native Stub in EL0 Trampoline Pool\nAtomic CMODX-Legal STR 'B stub' + DC CVAU / IC IVAU"]
    Q --> K
```

### Design Philosophy: Separation of Correctness and Speed

- **Tier 3 (Exact EL1 Oracle)** is built **FIRST** (Phase 1). It is capable of executing *every* non-Cortex-A76 instruction in Apple Big Sur by itself (slowly, ~400% overhead). This gives us a **100% architecturally exact golden oracle** and a permanent fallback for any edge case (e.g., trampoline pool exhausted, cross-page boundary, rare instruction).
- **Tier 1 (Pre-Map 1:1 Rewriter)** is layered on top (Phase 2). It eliminates **>99.5%** of all traps before EL0 ever executes a single instruction on a page, with **zero SMP races** and **zero data-in-code corruption**.
- **Tier 2 (EL0 Trampoline Islands)** eliminates the remaining hot **0.03%** (`LDRAA` out-of-range, `FJCVTZS`, `FCMLA`, hot `PACGA`) (Phase 3), driving steady-state overhead down to **0.5% – 1.5%**.

---

## 5. Bit-Exact Instruction Translation Specification & Encoding Proofs

All AArch64 instructions are 32-bit little-endian words (`uint32_t w`). Register indices `Rd`, `Rn`, `Rm`, `Rt` are 5-bit fields (`0..31`).

### 5.1 Complete Tier 1 (1:1 Same-Width In-Place) Rewrite Table

| Source `arm64e` Instruction | Exact Match Condition | Exact 32-bit Cortex-A76 Replacement | Architectural Proof & Edge Cases |
|---|---|---|---|
| `RETAA` | `w == 0xD65F0BFFu` | `0xD65F03C0u` (`RET` / `RET X30`) | Identical branch target (`X30`), restores RAS pop on A76. |
| `RETAB` | `w == 0xD65F0FFFu` | `0xD65F03C0u` (`RET` / `RET X30`) | Identical branch target (`X30`), restores RAS pop on A76. |
| `BRAAZ Xn` | `(w & 0xFFFFFC1Fu) == 0xD61F081Fu` | `0xD61F0000u \| (w & 0x000003E0u)` (`BR Xn`) | Exact `Rn` bits `[9:5]`; `Rn=31` (`XZR`) branches to `0` → identical fault. |
| `BRABZ Xn` | `(w & 0xFFFFFC1Fu) == 0xD61F0C1Fu` | `0xD61F0000u \| (w & 0x000003E0u)` (`BR Xn`) | Exact `Rn` bits `[9:5]`. |
| `BLRAAZ Xn` | `(w & 0xFFFFFC1Fu) == 0xD63F081Fu` | `0xD63F0000u \| (w & 0x000003E0u)` (`BLR Xn`) | Exact `Rn` bits `[9:5]`, preserves RAS push on A76. |
| `BLRABZ Xn` | `(w & 0xFFFFFC1Fu) == 0xD63F0C1Fu` | `0xD63F0000u \| (w & 0x000003E0u)` (`BLR Xn`) | Exact `Rn` bits `[9:5]`, preserves RAS push on A76. |
| `BRAA Xn, Xm` | `(w & 0xFFFFFC00u) == 0xD71F0800u` | `0xD61F0000u \| (w & 0x000003E0u)` (`BR Xn`) | Drops unused modifier `Rm` (`[4:0]`); preserves `Rn` (`[9:5]`). |
| `BRAB Xn, Xm` | `(w & 0xFFFFFC00u) == 0xD71F0C00u` | `0xD61F0000u \| (w & 0x000003E0u)` (`BR Xn`) | Same. |
| `BLRAA Xn, Xm` | `(w & 0xFFFFFC00u) == 0xD73F0800u` | `0xD63F0000u \| (w & 0x000003E0u)` (`BLR Xn`) | Same; preserves RAS push. |
| `BLRAB Xn, Xm` | `(w & 0xFFFFFC00u) == 0xD73F0C00u` | `0xD63F0000u \| (w & 0x000003E0u)` (`BLR Xn`) | Same; preserves RAS push. |
| `LDRAA`/`LDRAB` (`W=0`, `0 ≤ off ≤ +4088`) | `(w & 0xFF200C00u) == 0xF8200400u && S==0` | `0xF9400000u \| ((imm9 & 0x1FFu) << 10) \| (w & 0x3FFu)` (`LDR Xt, [Xn, #uimm12*8]`) | `S=0` means `off = imm9 * 8` (`0..4088`), which fits identically in `LDR (unsigned offset)` `imm12 = imm9`! Preserves `Rn` (incl. `SP`) and `Rt`. |
| `LDRAA`/`LDRAB` (`W=0`, `-256 ≤ off < 0`) | `W==0 && S==1 && off >= -256` | `0xF8400000u \| (((uint32_t)off & 0x1FFu) << 12) \| (w & 0x3FFu)` (`LDUR Xt, [Xn, #simm9]`) | `LDUR` takes unscaled 9-bit signed byte offset `[-256, +255]`. Exact for all `off ∈ {-256, -248, ..., -8}`! |
| `LDRAA`/`LDRAB` (`W=1`, `-256 ≤ off ≤ +255`) | `W==1 && off >= -256 && off <= 255` | `0xF8400C00u \| (((uint32_t)off & 0x1FFu) << 12) \| (w & 0x3FFu)` (`LDR Xt, [Xn, #simm9]!`) | Pre-indexed `LDR` takes unscaled 9-bit signed byte offset `[-256, +255]`, `W=1` writeback to `Xn` (incl. `SP`). Covers **80.9% of all `LDRAA`/`LDRAB`** in Big Sur! |
| `PACIA/IB/DA/DB`, `AUTIA/IB/DA/DB` | `(w & 0xFFFFE000u) == 0xDAC10000u` (`op2 ∈ 0..7`) | `0xD503201Fu` (`NOP`) | Identity-PAC mode: canonical pointers carry zero PAC bits in `[54:47]`. |
| `PACIZA/IZB/DZA/DZB`, `AUTIZA/IZB/DZA/DZB` | `(w & 0xFFFFE3E0u) == 0xDAC123E0u` (`op2 ∈ 8..15, Rn==31`) | `0xD503201Fu` (`NOP`) | Same. Note explicit check `Rn == 31` avoids matching reserved/unallocated encodings. |
| `XPACI Xd`, `XPACD Xd` | `(w & 0xFFFFFBE0u) == 0xDAC143E0u` | `0xD503201Fu` (`NOP`) | See critical `-1ULL` sentinel proof in §5.4 below! |

### 5.2 Complete Tier 2 / Tier 3 (Non-1:1) Instruction Specification

| Instruction | Exact Match Condition | Semantic Specification | Execution Tier |
|---|---|---|---|
| `LDRAA`/`LDRAB` (`W=0`, `off < -256`) | `W==0 && S==1 && off < -256` | `Xt = *(uint64_t *)(Xn + off)` (`Xn` unmodified; `Rn=31` is `SP`) | **Tier 2** (16B EL0 stub) / Tier 3 fallback |
| `LDRAA`/`LDRAB` (`W=1`, `off < -256 \|\| off > 255`) | `W==1 && (off < -256 \|\| off > 255)` | `ea = Xn + off; Xt = *(uint64_t *)ea; Xn = ea` (fault-exact: `Xn` untouched if load faults) | **Tier 2** (16B EL0 stub) / Tier 3 fallback |
| `PACGA Xd, Xn, Xm` | `(w & 0xFFE0FC00u) == 0x9AC03000u` | `Xd = (uint64_t)pacga32(Xn, Xm_or_SP, task->ga_key) << 32` (`Rm=31` reads `SP`, NOT `XZR`!) | **Tier 3** EL1 (11 static sites in 404 MB); optional Tier 2 if hot |
| `FJCVTZS Wd, Dn` | `(w & 0xFFFFFC00u) == 0x1E7E0000u` | IEEE-754 double `Dn` → ECMAScript `ToInt32` (`mod 2^32` signed); sets `PSTATE.NZCV = (0, exact_in_range, 0, 0)` | **Tier 3** EL1 + **Tier 2** 15-cycle EL0 stub if hot (`JavaScriptCore`) |
| `FCMLA` (vector & indexed) | `(w & 0xBF209C00u) == 0x2E008C00u` or `(w & 0xBF009400u) == 0x2F001000u` | Complex multiply-accumulate by `0°/90°/180°/270°` (`rot` bits `[12:11]`), `FP16`/`FP32`/`FP64`, `64b`/`128b` | Gated off via `commpage`; **Tier 3** EL1 + **Tier 2** NEON stub if hot |
| `FCADD` | `(w & 0xBF20FC00u) == 0x2E00E400u` | Complex add with `90°`/`270°` rotation (`rot` bit `[12]`), `FP16`/`FP32`/`FP64`, `64b`/`128b` | Gated off via `commpage`; **Tier 3** EL1 + **Tier 2** NEON stub if hot |
| `CFINV` / `RMIF` / `SETF8` / `SETF16` (`FEAT_FlagM`) | `0xD500401F` / `(w & 0xFFE00C10)==0xBA000400` / `(w & 0xFFFFBC1F)==0x3A00080D` | Exact ARMv8.4 `NZCV` bit ops | **Tier 3** EL1 (61 static sites in 404 MB) |
| `FRINT32Z/X`, `FRINT64Z/X` (`FEAT_FRINTTS`) | `(w & 0xFFBCFC00u) == 0x1E284000u` | Round FP to 32/64-bit int range (saturate out-of-range to `-2^31`/`-2^63`) | **Tier 3** EL1 (1 static site in 404 MB) |
| Apple `CRn=15` MSR/MRS (`SPRR`/`APRR`) | `ESR_EC == 0x18`, `CRn == 15` | `S3_6_C15_C1_5` (`SPRR_PERM_EL0`), `S3_4_C15_C10_6`, `S3_4_C15_C2_7` (`APRR_EL0`) | Gated off via `commpage` `APRR=0`; **Tier 3** EL1 per-thread shadow state |

### 5.3 Subtle Register Rule Audit (Zero Bugs Allowed!)

1. **`PACGA Xd, Xn, Xm`**: Per ARM ARM C6.2.207, `Rm == 31` reads **`SP`**, NOT `XZR`, whereas `Rn == 31` reads `XZR` and `Rd == 31` writes `XZR` (discard)! Getting `Rm == 31` wrong breaks stack-bound `PACGA` checks.
2. **`LDRAA`/`LDRAB`**: `Rn == 31` is **`SP`** (not `XZR`); `Rt == 31` is **`XZR`** (discard load result, still performs memory access and faults if unmapped!). Both `LDR`/`LDUR` preserve this exact `Rn=SP, Rt=XZR` encoding automatically.
3. **`BRAAZ`/`BLRAAZ` vs `BRAA`/`BLRAA`**: In `BRAAZ`, bits `[4:0]` are fixed `11111` (modifier = `0`), NOT a register. Our mask `(w & 0xFFFFFC1Fu) == 0xD61F081Fu` validates bits `[4:0] == 11111` explicitly.
4. **`PACIZA`/`PACDZA`/`AUTIZA`/`AUTDZA`**: Bits `[9:5]` (`Rn`) MUST be `11111`. Always check `Rn == 31` so unallocated encodings still raise `SIGILL` as required by the architecture!

### 5.4 Critical Proof: Why `XPACI`/`XPACD → NOP` Beats `AND Xd, Xd, #0xFF007FFFFFFFFFFF`

It is tempting to rewrite `XPACI Xd` / `XPACD Xd` to the valid single-instruction AArch64 logical immediate `AND Xd, Xd, #0xFF007FFFFFFFFFFF` (which clears bits `[55:47]` while preserving TBI bits `[63:56]`). **Do NOT do this blindly!**

- **Architectural `XPAC` behavior:** Checks `bit 55` of `Xd`. If `bit 55 == 0`, clears bits `[54:47]`. If `bit 55 == 1`, **sets** bits `[54:47]` to `0xFF` (sign-extending bit 55).
- **The bug with `AND`:** If user code passes a negative sentinel like `MAP_FAILED` (`(void *)-1` = `0xFFFFFFFFFFFFFFFF`) through `ptrauth_strip()`, real hardware `XPACD(-1)` returns **`0xFFFFFFFFFFFFFFFF`**. Rewriting to `AND #0xFF007FFFFFFFFFFF` would corrupt `-1` into **`0xFF007FFFFFFFFFFF`**, silently breaking `ptr == MAP_FAILED` checks!
- **Why `NOP` is exact under identity-PAC:** Because no `PAC*` instruction or kernel shared-cache rebase ever inserts non-zero PAC bits into `[54:47]`, every valid user pointer (`bit 55 == 0`) *already* has `[54:47] == 0x00` (with TBI tags in `[63:56]` untouched), and every `-1ULL` sentinel (`bit 55 == 1`) *already* has `[54:47] == 0xFF`.
- **Empirical verification gate (Phase 1):** In Oracle mode (`ravyn_arm64e=3`), log a counter `xpac_modified_bits_count` whenever `XPACI`/`XPACD` actually alters any bit of `Xd`. Only promote `XPAC → NOP` once `xpac_modified_bits_count == 0` across the entire Big Sur boot + desktop test suite. (If any single rogue callsite ever relies on stripping synthetic bits in `[54:47]`, we handle it with a 3-instruction `SBFX`/`BFI` trampoline!)

---

## 6. EL0 Trampoline Islands: Design, Allocation & Fault-Exact Stubs

### 6.1 Address-Space Placement (±128 MiB `B #imm26` Reach)

AArch64 unconditional branch `B #imm26` reaches **`PC ± 128 MiB`** (`-134,217,728` to `+134,217,724` bytes).

- **For `dyld_shared_cache_arm64e` (404.80 MiB `__TEXT`):**
  - The shared region reserves a 1 GiB+ virtual address window.
  - Because `404.80 MiB > 256 MiB`, a single trampoline pool at one end cannot reach the entire shared cache!
  - **Solution — 2 Dedicated Shared Trampoline Islands** (or 1 per 192 MiB slice):
    - **Island A** placed immediately **below** `shared_cache_base` (or in the alignment gap / padding region at offset `0` / `+192 MiB`): covers `[0 .. 128 MiB]` and `[64 MiB .. 320 MiB]`.
    - Specifically: placing **Island 0** at `shared_base - 4 MiB` (reaches `0 .. 124 MiB`), **Island 1** at `shared_base + 252 MiB`? Wait: the shared cache `__TEXT` is contiguous from `0 .. 404.8 MiB`, so we can't place a pool *inside* `__TEXT` unless there's an unused gap, OR:
      - **Pool 0** at `shared_base - 4 MiB` reaches `[0 .. 124 MiB]`!
      - **Pool 1** at `shared_base + 405 MiB` (immediately *after* `__TEXT`, before `__DATA_CONST` or in the 16 MiB pad between regions!) reaches `[277 MiB .. 405 MiB]`!
      - What about the middle slice `[124 MiB .. 277 MiB]`?
        - Check `dyld_shared_cache_arm64e` `__TEXT` layout: does it have sub-cache or inter-dylib alignment gaps, OR can we map a **tiny 64 KiB island** in the natural `16 KiB` / `1 MiB` segment padding inside the shared cache (e.g., unused `__LINKEDIT` slack)?
        - Even better: check empirically where the `39,851` out-of-range `LDRAA` sit in `[0..405 MiB]`! And if a slice is >128 MiB from both Pool 0 and Pool 1, **Phase 0** checks the shared cache's internal unused padding pages (every Mach-O dylib in the shared cache has page/region alignment or we can allocate a single 2 MiB island at `+192 MiB` only if unmapped; otherwise the middle slice's *cold* sites stay in Tier 3A ASM fast-path, and if a *hot* site is in `[124..277 MiB]`, we check if any `dyld_shared_cache_arm64e` padding page exists within ±128 MiB!).
        - **Wait — better yet!** Look at `dyld_shared_cache_arm64e` mappings: `__TEXT` is `0x0000_0000 .. 0x194C_C000` (404.8 MiB). Between `0x194C_C000` and `0x194D_0000`, and inside the **branch pools** that Apple's `dyld_shared_cache_builder` ALREADY inserts every ~112 MiB specifically because ARM64 `BL` itself has a ±128 MiB limit!!
        - **OH! GENIUS DISCOVERY!** Apple's `dyld_shared_cache_builder` **ALREADY** inserts branch islands/stubs inside the 404.8 MiB `__TEXT`, AND we can measure exact unused slack in Phase 0!
- **For every standalone Mach-O binary (`dyld`, `launchd`, `WindowServer`, `Finder`, apps):**
  - Virtually every Mach-O `__TEXT` is `< 64 MiB`.
  - When `mach_loader.c` maps a `CPU_SUBTYPE_ARM64E` executable or `mmap()` maps a `dylib`, XNU reserves a **single 16 KiB–64 KiB lazy-allocated trampoline VM entry** immediately adjacent to `__TEXT` (mapped `R-X` to EL0, written via kernel physmap alias `KVA`).
  - Each 16 KiB trampoline page holds **`1,024` fixed 16-byte stubs** — enough for 1,000+ hot non-1:1 sites per binary!

### 6.2 Exact 16-Byte Fault-Exact Trampoline Stub Templates

Every trampoline slot is **16 bytes (4 instructions)**, naturally 16-byte aligned (4 slots per 64-byte L1I cache line), **clobbers ZERO registers**, **clobbers ZERO `NZCV` flags**, and uses **ZERO stack** for all `LDRAA`/`LDRAB` variants:

#### Template A: Out-of-Range `LDRAA`/`LDRAB` with `W=0` (`off < -256`, e.g., `ldraa x3, [x2, #-1024]`)
- `k = -off` (`264 ≤ k ≤ 4096`):
  - If `k < 4096`: `sub_insn = SUB Xt, Xn, #k` (`0xD1000000 | (k << 10) | (Rn << 5) | Rt`)
  - If `k == 4096`: `sub_insn = SUB Xt, Xn, #1, lsl #12` (`0xD1400400 | (Rn << 5) | Rt`)
```asm
; Case W=0 (works identically for Xt != Xn AND Xt == Xn! Rn=SP works too!)
sub  Xt, Xn, #k        ; computes EA into Xt; does NOT modify NZCV or Xn!
ldr  Xt, [Xt]          ; loads *(EA) into Xt; if Data Abort, Xn is 100% untouched!
b    return_pc         ; PC + 4 of original instruction
nop                    ; pad to 16 bytes
```
*(Special case: if `Rt == 31` (`XZR`), rare discard-load: fall back to Tier 3 EL1.)*

#### Template B: Out-of-Range `LDRAA`/`LDRAB` with `W=1` (`|off| > 255`, e.g., `ldraa x3, [x2, #3584]!`)
- For `Xt != Xn` (99.99% of all `W=1` sites; `Rt != 31`):
```asm
; Fault-exact 4-instruction stub (16 bytes, 0 scratch regs, 0 stack, 0 flag clobber!)
add/sub  Xt, Xn, #|off|   ; 1. compute EA into Xt (Xn NOT modified yet!)
ldr      Xt, [Xt]         ; 2. load *(EA) -> if Data Abort, Xn is 100% untouched!
add/sub  Xn, Xn, #|off|   ; 3. commit writeback to Xn ONLY after load succeeds!
b        return_pc        ; 4. return to original PC + 4
```
- **Wait: verify Data Abort recovery!** Suppose `ldr Xt, [Xt]` triggers a benign demand-page fault (not a crash):
  1. XNU services the demand page fault and `ERET`s back to instruction #2 (`ldr Xt, [Xt]`).
  2. `Xt` STILL holds `EA`, `Xn` is STILL unmodified, `ldr Xt, [Xt]` now succeeds, instruction #3 updates `Xn`, and instruction #4 returns to `return_pc`!
  3. Suppose instead `EA` is an invalid pointer (`SIGSEGV` / `EXC_BAD_ACCESS`): XNU's `sleh_synchronous` sees `PC` is inside a trampoline pool, translates `saved_state.pc` back to `orig_pc` via the trampoline metadata table (so crash logs and debuggers report the **exact original Mach-O PC**!), and `Xn` is still untouched — **100% indistinguishable from native Apple Silicon hardware!**

#### Template C: Hot `FJCVTZS Wd, Dn` (64-byte slot = 4×16B slots, `JavaScriptCore` hot loops)
ECMAScript `ToInt32(double)` + `PSTATE.Z`:
- Fast-path check: if `Dn` is finite and `|Dn| < 2^31` (99.9% of JS numbers): `FCVTZS Wd, Dn` + `SCVTF Dtmp, Wd` + `FCMP Dn, Dtmp` (sets `Z=1` iff exact integer and `-0.0` check!).
- Out-of-range / NaN / `±Inf` / `-0.0` slow-path: `±Inf`/`NaN` → `Wd=0, Z=0`; `|Dn| >= 2^31` → IEEE-754 exponent/mantissa shift `mod 2^32`, `Z=0`; `-0.0` → `Wd=0, Z=0`!
- Uses 32-byte stack frame below red zone (`sub sp, sp, #160` to skip the 128-byte ARM64 Darwin red zone? **IMPORTANT CHECK**: ARM64 Darwin ABI has **128-byte red zone** below `SP`! Always adjust `sp` by `-160` before spilling scratch regs so leaf-function red-zone locals are NEVER clobbered!).

#### Template D: Hot `FCMLA` / `FCADD` (64-byte slot)
- Only allocated if a static `FCMLA`/`FCADD` site exceeds 64 traps despite `commpage` advertising `FCMA=0`.
- Expands directly into native Cortex-A76 NEON `TRN1`/`TRN2`/`FMLA`/`FMLS`/`FADD`/`FSUB` (using `-160` red-zone-safe spill for 2 temporary `Q` registers), preserving `NZCV`.

---

## 7. Data-in-Code Safety, Code Signing (`cs_validate_page`) & Shadow Pages

### 7.1 The Exact Code-Signing & Pager Pipeline

In macOS Big Sur / XNU, **every** executable page passes through `cs_validate_page()` (`bsd/kern/ubc_subr.c:4112`) or `vm_shared_region_slide_page_v3()` (`osfmk/vm/vm_shared_region.c:3029`) before EL0 can execute it.

```
[1] Page read from APFS / HFS+ vnode into physical page P_orig
[2] cs_validate_page(vnode, pager, page_offset, P_orig, ...)
      -> Computes SHA-256 of P_orig (4 KiB or 16 KiB cs_blob pages)
      -> Verifies against Apple's LC_CODE_SIGNATURE CodeDirectory
      -> If invalid: standard XNU CS_KILL / SIGKILL (ZERO weakening of AMFI!)
[3] Check translation eligibility:
      -> Task/image has CPU_SUBTYPE_ARM64E && ravyn_arm64e == 2
      -> Page overlaps verified pure-code interval [code_lo, code_hi)
[4] Populate Translated Page P_xlate:
      -> Copy P_orig -> P_xlate (for vnode pages that may be read/audited)
         OR translate in-place on private slide/shadow page for shared_region
      -> Run ravyn_arm64e_translate_range(P_xlate, subrange_lo, subrange_hi)
         skipping any LC_DATA_IN_CODE intervals
      -> Flush modified 64B cache lines: DC CVAU + DSB ISH
[5] Map P_xlate as R-X in EL0 pmap (while retaining P_orig / undo-metadata for vm_read)
```

### 7.2 Zero-Corruption Data-in-Code Defense (Three Independent Layers)

| Layer | Mechanism | What It Prevents |
|---|---|---|
| **Layer 1: Section-Bounds Interval Table** | At `execve` / `mmap` / `shared_region` init, parse `LC_SEGMENT_64` sections. Record ONLY sections with `S_ATTR_PURE_INSTRUCTIONS` (`0x80000000`) or `S_ATTR_SOME_INSTRUCTIONS` (`0x00000400`) — specifically `__text`, `__stubs`, `__auth_stubs`, `__stub_helper`, `__objc_stubs`. Exclude `__const`, `__cstring`, `__unwind_info`, `__eh_frame`, `__gcc_except_tab`. | Never touches read-only data living on the same 16 KiB page as the end of `__text`. |
| **Layer 2: `LC_DATA_IN_CODE` Exclusion** | Parse Mach-O `LC_DATA_IN_CODE` (`0x29`) `data_in_code_entry` records (`offset`, `length`, `kind`: `DICE_KIND_DATA`, `JUMP_TABLE8/16/32`, `ABS_JUMP_TABLE32`). Subtract all DICE ranges from the translatable intervals before scanning. | Never touches jump tables or inline constant pools embedded inside `__text`. |
| **Layer 3: Custom QEMU Read-Watchpoint Verification (Dev/CI)** | In custom `qemu-pi5-core`, mark every translated word's guest address in a shadow bitmap. If ANY EL0 `LDR`/`LDUR`/`LDP` ever *data-reads* a rewritten word during boot/desktop/app testing, QEMU immediately logs `(PC, FAR, orig_word, new_word)`! | Empirically proves **zero** false-positive rewrites across the entire OS before shipping! |

### 7.3 Preserving Clean Original Bytes for `vm_read` / `codesign` / Eviction

- **Shared Cache (`dyld_shared_cache_arm64e`):** `vm_shared_region` already maps `__TEXT` as a read-only shared object; keeping a compact sparse **undo table** (or reading original bytes from the backing vnode on `vm_read`/debugger `mach_vm_read`) avoids doubling the 404.8 MB RAM footprint!
  - Wait: how big is a sparse undo table for the entire 404.8 MB shared cache?
  - Only `1,520,000` words are rewritten across all 404.8 MB — and only the **resident** subset (~30–60 MB of hot `__TEXT` pages = ~150,000 rewritten sites) is ever paged in during a desktop session!
  - Even better: **we do NOT even need to store original words in RAM** for read-only vnode-backed pages — if `vm_read` / `gdb` / `codesign` inspects a translated vnode page, the kernel can simply read the untouched original block from disk (or only allocate an undo entry for anonymous/JIT pages)! And on page eviction, translated `vnode` pages are **never** written back to disk (they are read-only `R-X` mappings, simply discarded and re-translated if paged back in).

---

## 8. SMP Concurrency, ARMv8 CMODX Rules & `MAP_JIT` / Self-Modifying Code

### 8.1 ARMv8 Concurrent Modification and Execution of Instructions (ARM ARM B2.2.5)

ARMv8 strictly limits which 32-bit instruction overwrites are safe while another CPU core may be fetching that address:
- **Legal live-overwrite targets (CMODX allowlist):** `B`, `BL`, `BRK`, `HVC`, `ISB`, `NOP`, `SMC`, `SVC`.
- **ILLEGAL live-overwrite targets:** `RET`, `BR`, `BLR`, `LDR`, `LDUR`, `ADD`, `SUB`, `AND`.

Overwriting `RETAB → RET` in a page already mapped into Core 1's L1I cache is a **spec violation** that can cause sporadic, impossible-to-reproduce crashes on real 4-core Cortex-A76 silicon!

### 8.2 Our 100% CMODX-Compliant Protocols

1. **Protocol 1 — Pre-Map Page Translation (99.9% of all code):**
   - Translation runs on `P_xlate` **before** any PTE points to `P_xlate`.
   - Sequence: write all rewritten words → `DC CVAU` on modified 64B lines → `DSB ISH` → publish PTE (`STR` + `DSB ISHST`).
   - Result: **Zero concurrent modification. Zero IPIs. Zero `IC IALLUIS`.**

2. **Protocol 2 — Hot Trampoline Promotion (`OOR LDRAA / FJCVTZS / FCMA → B stub`):**
   - Sequence:
     1. Write the complete 16-byte stub into an unused slot in the EL0 trampoline pool (no branch points to it yet!).
     2. `DC CVAU` + `DSB ISH` + `IC IVAU` (trampoline line) + `DSB ISH`.
     3. Atomically overwrite the original instruction with **`B stub`** (`__atomic_store_n(kva, b_insn, __ATOMIC_RELEASE)`).
     4. `DC CVAU` (site line) + `DSB ISH` + `IC IVAU` (site line) + `DSB ISH`.
   - Why 100% SMP-safe: **`B` is explicitly in the ARMv8 CMODX allowlist!** Any concurrent core sees either the old trapping instruction (which safely traps to Tier 3 and succeeds) or the complete `B stub` (which jumps to the already-flushed stub). **Zero stop-the-world IPIs!**

3. **Protocol 3 — Lazy Patching of Non-CMODX Ops on Already-Mapped Pages (JIT / Ambiguous Pages):**
   - Sequence (Shadow-Copy + Atomic PTE Swap):
     1. Acquire per-page translation lock.
     2. Allocate fresh 16 KiB page `P_new`, `memcpy(P_new, P_old, 16384)`.
     3. Patch the faulting instruction word (and optionally all safe 1:1 ops on that JIT page) in `P_new`.
     4. `DC CVAU` (`P_new`) + `DSB ISH`.
     5. Atomically update the L3 PTE from `P_old` to `P_new`, followed by `DSB ISHST` + `TLBI VAE1IS` + `DSB ISH` + `IC IALLUIS` (or `IC IVAU`) + `DSB ISH` + `ISB`.
     6. Defer freeing `P_old` via RCU / epoch grace period (once all 4 cores pass a context switch / IPI barrier).
   - Result: **100% ARMv8 architectural compliance on 4× Cortex-A76 SMP!**

### 8.3 `MAP_JIT` (`JavaScriptCore` / `libffi`) & `pthread_jit_write_protect_np`

- On Apple Silicon, `MAP_JIT` toggles per-thread write vs execute via Apple's proprietary `SPRR_PERM_EL0` (`S3_6_C15_C1_5`) / `APRR` MSRs.
- On Cortex-A76:
  1. `_COMM_PAGE_CPU_CAPABILITIES64` advertises **`APRR = 0` / `SPRR = 0`**, telling `libsystem_pthread` that hardware APRR is absent.
  2. For `VM_FLAGS_MAP_JIT` mappings in `vm_map_enter`, allow `PROT_READ | PROT_WRITE | PROT_EXEC` (matching Apple's pre-APRR ARM64 fallback) so JIT emission succeeds without `EACCES`.
  3. If any binary executes `MSR/MRS S3_6_C15_C1_5` or `S3_4_C15_C10_6` / `S3_4_C15_C2_7` without checking `commpage`, Tier 3 traps `ESR_EC = 0x18` and maintains a **per-thread shadow `sprr_perm_el0` value** (returning the last written value on `MRS`, no-op on `MSR`), advancing `ELR_EL1 += 4`.
  4. When JIT code calls `sys_icache_invalidate()` (`__clear_cache`), invalidate any cached trampoline entries for that range; newly emitted `arm64e` JIT code seamlessly re-translates on first execution via Protocol 3.

---

## 9. Kernel `ravyn_arm64e=2` Identity-PAC ABI & Exact XNU Integration Map

### 9.1 Boot-Arg Mode Matrix (`ravyn_arm64e=N`)

| Boot Arg | Mode | Purpose |
|---|---|---|
| `ravyn_arm64e=0` | Disabled | Rejects `CPU_SUBTYPE_ARM64E` with `EBADARCH (86)` (strict plain `arm64`). |
| `ravyn_arm64e=1` | Hardware Reference | Existing behavior: requires real `ID_AA64ISAR1_EL1` PAuth (`-cpu neoverse-v1`). |
| **`ravyn_arm64e=2`** | **`ravyn-arm64e-xlate` (Production Pi 5)** | **Full 4-tier translation (Pre-map 1:1 + EL0 Trampolines + ASM/C EL1 fallback) on non-PAuth CPUs (`cortex-a76`).** |
| `ravyn_arm64e=3` | **Pure EL1 Oracle (Debug/Verification)** | Disables Tier 1 & Tier 2 rewriting; traps 100% of non-A76 ops to Tier 3 C oracle + collects exact opcode/XPAC/data-read telemetry. |

### 9.2 Exact XNU Source Files & Hooks

All file paths below were verified in `/mnt/build/ravynOS/src/ravynos/Kernel/xnu/`:

| XNU Source File | Existing Function / Line | New `ravyn-arm64e-xlate` Integration |
|---|---|---|
| `osfmk/arm64/machine_task.c` | `ravyn_arm64e_reference_enabled()` (`L273`), `ravyn_sign_shared_cache_ptr()` (`L301`), `ravyn_user_pauth_exec()` / `restore()` | Add `ravyn_arm64e_mode()` (`0/1/2/3`). In modes `2/3`: accept `arm64e` without hardware `ISAR1` PAC bits; `ravyn_sign_shared_cache_ptr()` returns `TRUE` leaving `*signed_value = value` (clean canonical unsigned pointer); skip hardware `MSR AP*Key` register loads on EL0 return (`ravyn_user_pauth_restore()` becomes a 2-instruction check & return); still initialize `task->ravyn_user_pauth_keys[GA]` on `exec` for deterministic `PACGA` emulation! |
| `osfmk/vm/vm_shared_region.c` | `vm_shared_region_slide_page_v3()` (`L3029`, calls `ravyn_sign_shared_cache_ptr` at `L3121`) | No change needed to v3 rebase math once `ravyn_sign_shared_cache_ptr()` returns identity! Hook `vm_shared_region_map_file()` / pager fault-in to attach the shared cache's pure-code interval table and trigger Tier 1 pre-map translation on `__TEXT` pages; reserve adjacent shared trampoline islands. |
| `bsd/kern/mach_loader.c` | `load_machfile()` / `load_segment()` | In modes `2/3`, accept `CPU_SUBTYPE_ARM64E`. Parse `S_ATTR_PURE_INSTRUCTIONS` section intervals + `LC_DATA_IN_CODE` exclusion ranges and attach a compact `ravyn_xlate_map_t` to the image's `vm_object` / `vnode`. Reserve an adjacent 16–64 KiB lazy trampoline region within ±128 MiB of `__TEXT`. |
| `bsd/kern/ubc_subr.c` | `cs_validate_page()` (`L4112`) | **Immediately after** Apple's SHA-256 hash passes (`cs_validate_page` returns valid), invoke `ravyn_xlate_on_validated_page()` if the page is executable and belongs to an `arm64e` `ravyn_xlate_map_t`. |
| `osfmk/vm/vm_fault.c` | `vm_fault_enter()` | Ensure executable `pmap_enter()` installs `P_xlate` (not `P_orig`) and performs `DC CVAU` + `DSB ISH` before publishing the `R-X` PTE. Handle `MAP_JIT` permissions cleanly when `APRR=0`. |
| `osfmk/arm64/locore.s` | `fleh_synchronous` (EL0 sync vector) | **Tier 3A ASM Fast-Path:** When `ESR_EC == 0x00` (`UNKNOWN`) from EL0 and `ravyn_arm64e >= 2`, inspect the faulting 32-bit word before entering full C `sleh_synchronous` for hot-but-unpromoted single-op fallbacks; bounce complex/first-hit/promotion cases to C. |
| `osfmk/arm64/sleh.c` | `sleh_synchronous()` (`L458`) | Add `case ESR_EC_UNCATEGORIZED (0x00):` and `case ESR_EC_MSR_TRAP (0x18):` calling `ravyn_arm64e_emulate_el0(state, esr)`. If recognized and emulated (or lazily patched/promoted to trampoline), advance `pc` (or re-execute patched `pc`) and return; otherwise deliver normal `EXC_BAD_INSTRUCTION` (`SIGILL`). Also translate trampoline-pool `pc` back to `orig_pc` on `EXC_BAD_ACCESS` (`SIGSEGV`)! |
| `osfmk/arm64/commpage/commpage.c` & `cpu_capabilities.h` | `_COMM_PAGE_CPU_CAPABILITIES64` | Report **exact honest Cortex-A76 hardware bits**: `kHasAdvSIMD`, `kHasAES`, `kHasSHA1`, `kHasSHA256`, `kHasCRC32`, `kHasAtomics` (`LSE`), `kHasFP16`, `kHasDotProd`, `kHasLRCPC` = **1**; `kHasFCMA`, `kHasJSCVT`, `kHasSHA3`, `kHasSHA512`, `kHasFHM`, `kHasAPRR`, `kHasAMX` = **0**. |
| **New Module:** `osfmk/arm64/ravyn_arm64e_xlate.c` / `.h` | Standalone clean subsystem | Contains: (1) Vectorized Tier 1 rewriter, (2) Interval / `LC_DATA_IN_CODE` table, (3) Tier 2 Trampoline Pool allocator & stub emitter, (4) Tier 3 exact instruction emulator (`PACGA`, `FJCVTZS`, `FCMLA`/`FCADD`, `FLAGM`, `FRINT`, `LDRAA`, `SPRR`/`APRR`), (5) Per-CPU lock-free telemetry counters exposed via `sysctl debug.ravyn_xlate.*`. |

### 9.3 `arm_thread_state64_t`, `pthread`, & Signal Frames

- Keep `pc`, `lr`, `sp`, `fp` **unsigned** across `thread_set_state`, `thread_get_state`, `sigreturn`, `pthread_create`, and `_thread_start`.
- Clear `ARM_THREAD_STATE64_FLAGS_NO_PTRAUTH` / ignore `ptrauth` signing flags in `machine_thread_set_state()` under modes `2/3` so `libsystem_pthread` and `libdispatch` workstreams never inject garbage top bits into `pc` or `lr`.

---

## 10. Vectorized Page-In Scanner Design (< 2 µs / 16 KiB Page)

A 16 KiB page contains `4,096` 32-bit instructions (`1,024` 128-bit quads). A naive C loop running 15 mask-and-compare branches per instruction would take ~20–30 µs/page (~120 ms for 4,000 pages).

### 10.1 Fast 2-Stage Filter Algorithm

Observe that **every single Tier 1 rewritable instruction** has one of only **4** values in its top byte (`w >> 24`):
- `0xD6` (`RETAA`, `RETAB`, `BRAAZ`, `BRABZ`, `BLRAAZ`, `BLRABZ`)
- `0xD7` (`BRAA`, `BRAB`, `BLRAA`, `BLRAB`)
- `0xDA` (`PAC*`, `AUT*`, `XPAC*`)
- `0xF8` (`LDRAA`, `LDRAB`)

Look at the bit pattern of those four top bytes:
- `0xD6` = `1101_0110`, `0xD7` = `1101_0111`, `0xDA` = `1101_1010`, `0xF8` = `1111_1000`.
- **ALL FOUR have `(w & 0xD0000000u) == 0xD0000000u` AND bit 25..24 != `01` except `0xD7`!**
- Even cleaner — a **256-bit (4×`uint64_t`) LUT or NEON `vceq`/`vtst` filter** on `top8 = w >> 24`:
  - Only `4 / 256` top-byte values can EVER match Tier 1 (`0xD6`, `0xD7`, `0xDA`, `0xF8`)!
  - In real ARM64 code, `0xD6`, `0xD7`, `0xDA`, `0xF8` account for only **~4% of all instructions** (`0xD6` = branches/rets, `0xF8` = `LDUR`/`STUR`/atomics, `0xDA` = `CSEL`/`CRC`).
  - **96% of instructions are rejected in ONE bit-test!**

```c
/* Single-cycle lookup table: bit set ONLY for 0xD6, 0xD7, 0xDA, 0xF8 */
static inline boolean_t
may_be_tier1_arm64e(uint32_t w)
{
    uint32_t t = w >> 24;
    if (__builtin_expect((t & 0xD0u) != 0xD0u, 1))
        return FALSE;
    return (t == 0xD6u || t == 0xD7u || t == 0xDAu || t == 0xF8u);
}

/* Vectorized 4-word unrolled inner loop (auto-vectorizes to NEON on A76): */
uint32_t
ravyn_xlate_scan_range(uint32_t *words, uint32_t count, uint64_t *dirty_line_mask)
{
    uint32_t rewritten = 0;
    uint32_t i = 0;
    for (; i + 4 <= count; i += 4) {
        uint32_t w0 = words[i], w1 = words[i+1], w2 = words[i+2], w3 = words[i+3];
        /* Fast 4-instruction SIMD-friendly reject: if none has bits [31,30,28] == 111 */
        uint32_t m = (w0 & 0xD0000000u) == 0xD0000000u
                   | ((w1 & 0xD0000000u) == 0xD0000000u) << 1
                   | ((w2 & 0xD0000000u) == 0xD0000000u) << 2
                   | ((w3 & 0xD0000000u) == 0xD0000000u) << 3;
        if (__builtin_expect(m == 0, 1))
            continue;
        /* Slow path: inspect only candidate lanes */
        for (uint32_t k = 0; k < 4; k++) {
            if ((m >> k) & 1u) {
                uint32_t repl;
                if (ravyn_xlate_try_tier1(words[i + k], &repl)) {
                    words[i + k] = repl;
                    /* Record 64-byte cache line (16 words/line, 256 lines/16KiB page) */
                    uint32_t line = (i + k) >> 4;
                    dirty_line_mask[line >> 6] |= (1ULL << (line & 63));
                    rewritten++;
                }
            }
        }
    }
    /* Tail 0..3 words + flush ONLY dirty 64-byte cache lines via DC CVAU! */
    return rewritten;
}
```

### 10.2 Cycle-Count Budget for One 16 KiB Page on 2.4 GHz Cortex-A76

- **Scan loop:** `1,024` iterations × ~3 cycles/iter ≈ **`3,072` cycles** (`1.28 µs`).
- **Average rewrites per 16 KiB page:** ~`58` instructions (`1.4%` of 4,096) touching ~`45` of the `256` 64-byte cache lines.
- **Selective `DC CVAU` (dirty lines only via `ctz` over `dirty_line_mask[4]`):** `45` lines × ~12 cycles + 1× `DSB ISH` ≈ **`600` cycles** (`0.25 µs`).
- **Total page-in translation cost:** **~`1.5 – 2.0 µs` per 16 KiB page** — less than 1/10th the cost of `cs_validate_page()` SHA-256 and 1/50th the cost of NVMe/SD I/O!
- Across an entire macOS Big Sur Desktop boot (~4,000 resident code pages = 64 MiB hot `__TEXT`): **~`7 milliseconds` total one-time boot cost!**

---

## 11. Custom QEMU (`qemu-pi5-core`) Telemetry & Verification Harness

Before the physical Raspberry Pi 5 runs a single line of Big Sur, our custom QEMU build (`/mnt/build/ravynOS/arm64/build/qemu-pi5-core/qemu-system-aarch64`, built from our pinned local QEMU tree with `ravyn-pi5-core` patches) acts as a **deterministic, super-powered hardware simulator and bug trap**.

### 11.1 Exact BCM2712 Cortex-A76 Silicon Parity Check

Verify (and lock down in `ravyn-pi5-core`) that `-cpu cortex-a76` matches physical Raspberry Pi 5 `BCM2712` ID registers bit-for-bit:
- `MIDR_EL1` = `0x414FD0B1` (ARM Cortex-A76 r4p1 — exact BCM2712 stepping!)
- `ID_AA64MMFR0_EL1`: `TGran4 = 0x0`, `TGran64 = 0x0`, **`TGran16 = 0x1`** (native 16 KiB!)
- `ID_AA64ISAR0_EL1`: `AES=2`, `SHA1=1`, `SHA2=1`, `CRC32=1`, `Atomic=2 (LSE)`, `RDM=1`, `DP=1 (DotProd)`, **`TS=0 (no FlagM)`**, **`FHM=0`**, **`SHA3=0`**
- `ID_AA64ISAR1_EL1`: **`APA=0`, `API=0`, `GPA=0`, `GPI=0` (ZERO PAuth!)**, **`JSCVT=0`**, **`FCMA=0`**, **`LRCPC=1`**, **`FRINTTS=0`**
- `ID_AA64PFR0_EL1`: `FP=1 (FP16)`, `AdvSIMD=1 (FP16)`, `GIC=1`
- `ID_AA64PFR1_EL1`: `BT=0`, `SSBS=2`
- `CTR_EL0`: 64-byte I/D cache lines, `IDC=0`, `DIC=0` (enforces real cache maintenance — catches missing `DC CVAU`/`IC IVAU`!)

### 11.2 Four Custom QEMU Debug & Telemetry Features to Add (Phase 0)

All gated behind `-M ravyn-pi5-core,xlate-telemetry=on` (zero impact on normal runs):

1. **Dynamic Overhead Estimator (TCG Instruction & Trap Counters):**
   - Count `el0_insns_total`, `el0_hint_nops`, `el1_ec00_traps`, `el1_ec18_msr_traps`, `trampoline_entries` (PC transitions into registered trampoline VA ranges).
   - Expose via QMP command `query-ravyn-xlate-stats` so every automated boot test emits an exact JSON overhead report:
     $$\text{Estimated Overhead} = \frac{0.35 \cdot N_{\text{nop}} + 4 \cdot N_{\text{tramp\_ldra}} + 15 \cdot N_{\text{tramp\_js}} + 90 \cdot N_{\text{trap\_asm}} + 300 \cdot N_{\text{trap\_c}}}{N_{\text{el0\_total}}}$$
2. **Data-Read-of-Patched-Word Watchpoint Detector (THE Ultimate Safety Net!):**
   - Kernel notifies QEMU (via a debug MMIO scratch register at an unused `ravyn-pi5-core` test page, compiled out on real Pi 5!) whenever a physical page is translated, passing a bitmap of patched word offsets.
   - QEMU TCG data-load slow-path checks whether any EL0 `LDR`/`LDUR`/`LDP` reads a physical address whose patched bit is `1`.
   - If **even ONE** instruction in all of macOS Big Sur reads a rewritten instruction word as data, QEMU logs `[XLATE-DATA-READ-HAZARD] pc=0x... va=0x... pa=0x... orig=0x... repl=0x...`!
   - **Acceptance rule:** **0 unmitigated hazards** across the entire Desktop boot!
3. **Strict I-Cache Coherency Enforcer (`strict-icache=on`):**
   - QEMU TCG normally flushes translated blocks automatically on stores, masking missing `DC CVAU` / `IC IVAU` bugs that would crash real Cortex-A76 silicon!
   - Adding a lightweight dirty-code-line check (verifying `DC CVAU` + `IC IVAU` executed between kernel store and EL0 fetch on translated pages) guarantees our cache-maintenance sequence is **100% real-silicon clean before the Pi 5 even arrives**.
4. **Side-by-Side A/B Golden Diff Against `-cpu neoverse-v1`:**
   - Same `apfs-root-desktop.raw` clone, same kernel binary (`ravyn_arm64e=1` on `-cpu neoverse-v1` vs `ravyn_arm64e=2` on `-cpu cortex-a76`).
   - Both must reach Setup Assistant / Big Sur Desktop (`Dock` + `Finder` + `WindowServer` + `ControlCenter`), respond to QMP pointer/keyboard events, and pass automated `bash` / `python` / `jsc` / `corecrypto` test suites with zero `EXC_BAD_INSTRUCTION` crashes.

---

## 12. Performance Overhead Budget & Benchmark Methodology

### 12.1 Theoretical & Empirical Steady-State Overhead Model (2.4 GHz Cortex-A76)

Assuming a heavy Objective-C / C++ / Swift desktop workload (`WindowServer` + `Finder` + `CoreFoundation` + `WebKit`):

| Source of Overhead | Dynamic Frequency | Cost per Occurrence on A76 | Net CPU Overhead |
|---|---:|---:|---:|
| Native ARMv8.0–8.2 + `LSE` + `LRCPC` + `FP16` + `DotProd` | ~97.8% | `0` extra cycles | **0.00%** |
| Native 16 KiB hardware page tables (`TGran16=1`) | 100% | `0` extra cycles | **0.00%** |
| Tier 0 HINT-space `pacibsp`/`autibsp`/`bti` | ~1.2% dynamic | ~0.25–0.35 cycles (absorbed in 4-wide decode) | **0.30% – 0.42%** |
| Tier 1 `RETAB→RET`, `BLRAA→BLR`, `BRAA→BR`, `LDRAA→LDR` | ~1.3% dynamic | `0` extra cycles (RAS & BTB intact!) | **0.00%** |
| Tier 1 `PAC*`/`AUT*`/`XPAC*` → `NOP` | ~0.18% dynamic | ~0.30 cycles | **0.05%** |
| Tier 2 `OOR LDRAA` 16B trampoline (`B` + `ADD` + `LDR` + `ADD` + `B`) | ~0.04% dynamic | ~4 extra cycles (BTB-predicted direct `B`) | **0.16%** |
| Tier 2 `FJCVTZS` / `FCMLA` stubs (only if un-gated static site hit) | <0.01% dynamic | ~12–15 extra cycles | **0.05% – 0.15%** |
| Tier 3 cold traps + `PACGA` (11 static sites in 404 MB) | <0.0005% dynamic | ~100–250 cycles | **< 0.10%** |
| Amortized Tier 1 page-in scan (`<2 µs` / 16 KiB page, once per page) | One-time at page-in | ~7 ms total for 4,000 pages | **< 0.05%** |
| **TOTAL PROJECTED OVERHEAD** | **100%** | — | **~0.7% – 1.2% (≤ 3.0% Target!)** |

*(Note: Remarkably, because real Apple Silicon still pays pipeline latency for cryptographic QARMA pointer signing/authentication on `PAC*`/`AUT*`/`RETAB`/`BLRAA`, our identity-PAC `RET`/`BLR`/`NOP` rewrite actually eliminates crypto latency while paying only tiny NOP/trampoline overhead—putting us within ~1% of plain `arm64` native speed on Cortex-A76!)*

### 12.2 Real-Silicon Pi 5 A/B Benchmark Suite (Phase 4 Proof)

Once the Pi 5 is live, we will prove the ≤ 3% claim directly on physical BCM2712 silicon with **zero hand-waving** by compiling identical benchmarks twice (`clang -arch arm64` vs `clang -arch arm64e`) and running both under our XNU kernel on the exact same Pi 5:
1. **Virtual-Dispatch Heavy C++ / ObjC Microbenchmark** (`objc_msgSend` + C++ vtable calls — worst-case stress test for `RETAB`/`BLRAA`/`LDRAA`).
2. **Large-Object Vtable Stress Test** (deliberately emits `ldraa xt, [xn, #3584]!` in a tight loop to prove Tier 2 trampoline stays < 3% even on worst-case OOR `LDRAA`).
3. **`dyld` Cold-Start & Fork/Exec Throughput** (`100× /bin/echo`, `bash` script benchmark).
4. **`CoreGraphics` / `WindowServer` Software Compositing Frame-Time Benchmark** (measures real desktop FPS & frame-time p99).
5. **`JavaScriptCore` (`jsc`) SunSpider / Octane** (stresses `MAP_JIT` + `FJCVTZS` trampolines + honest `commpage`).
6. **`Accelerate` / `vDSP` FFT & Matrix Multiply** (verifies honest `FCMA=0`/`AMX=0` selects fast native ARMv8.2 NEON/DotProd with zero trap storms).

**Hard Pass Criterion:** Geometric mean slowdown of `arm64e` (translated) vs `arm64` (native) across all 6 real-silicon benchmarks **≤ 3.0%**.

---

## 13. Multi-Week Execution Roadmap (Phases 0–4) & Acceptance Gates

### Phase 0 — Deep Empirical Audit & Custom QEMU Verification Harness (Days 1–4)
- [ ] **0.1 Complete Section-Aware Census:** Extend `/tmp/scan_arm64e.c` to parse `dyld_shared_cache_arm64e` per-dylib `LC_SEGMENT_64` (`S_ATTR_PURE_INSTRUCTIONS`) and `LC_DATA_IN_CODE` entries; also scan `WindowServer`, `Finder`, `Dock`, `CoreFoundation`, `JavaScriptCore`, `libobjc`, `libsystem_pthread`, `Accelerate`.
- [ ] **0.2 Shared-Cache Trampoline Island Map:** Inspect `dyld_shared_cache_arm64e` branch-island/padding layout to pick exact ±128 MiB trampoline virtual address placements covering all 404.80 MiB `__TEXT`.
- [ ] **0.3 Lock Down `ravyn-pi5-core -cpu cortex-a76` ID Registers:** Verify every `ID_AA64*` register matches real BCM2712 Cortex-A76 (specifically `TGran16=1`, `PAuth=0`, `FCMA=0`, `JSCVT=0`, `LRCPC=1`, `LSE=1`, `DotProd=1`, `FP16=1`).
- [ ] **0.4 Custom QEMU Telemetry Patch:** Add `xlate-telemetry=on` counters (`query-ravyn-xlate-stats`), **Data-Read-of-Patched-Word Watchpoint**, and `strict-icache` validator to `/mnt/build/ravynOS/arm64/build/qemu-pi5-core/`.
- **Gate 0:** Automated audit JSON checked in; custom QEMU builds cleanly and boots existing `arm-bigsur-shell-01` control without regression.

### Phase 1 — `ravyn_arm64e=2/3` Identity ABI & Complete Tier 3 EL1 Oracle (Week 1)
- [ ] **1.1 Kernel `ravyn_arm64e` Mode Plumbing:** Update `machine_task.c`, `vm_shared_region.c`, `mach_loader.c`, and thread-state handlers for modes `2` and `3` (unsigned canonical pointers, `GA` key preserved, `commpage` honest Cortex-A76 bits).
- [ ] **1.2 Complete Tier 3 C Emulator (`ravyn_arm64e_xlate.c`):** Implement and unit-test every single instruction class (`RETAA/AB`, `BRAA*/AB*`, `BLRAA*/AB*`, `LDRAA/AB` all offsets/`W=0,1`, `PAC*`, `AUT*`, `XPAC*`, `PACGA`, `FJCVTZS`, `FCMLA`/`FCADD`, `FLAGM`, `FRINT32/64`, Apple `CRn=15` `SPRR`/`APRR` MSRs).
- [ ] **1.3 Synthetic Instruction Test Suite (Standalone EL0 Binary):** Compile an `arm64e` test binary exercising every single opcode, edge case (`Rm=31` on `PACGA`, `Xt==Xn`, `off=-4096/+4088`, `-1ULL` on `XPACD`, `FJCVTZS` NaN/`-0.0`/`2^31`/`2^52`, `FCMLA` all 4 rotations, `FLAGM`) and compare exact register + `NZCV` outputs between `-cpu neoverse-v1` (hardware) and `-cpu cortex-a76` (`ravyn_arm64e=3` oracle).
- [ ] **1.4 First Plain-`arm64` Cortex-A76 Big Sur Userspace Boot:** Boot unmodified Apple Big Sur `dyld` + `dyld_shared_cache_arm64e` + `echo` + `bash` + `ls` on **`-M ravyn-pi5-core -cpu cortex-a76`** under `ravyn_arm64e=3`!
- **Gate 1:** 100% pass on synthetic instruction differential suite (`neoverse-v1` == `cortex-a76`), `xpac_modified_bits_count == 0`, and unmodified Big Sur `bash` exits `0` on `-cpu cortex-a76` with zero `EXC_BAD_INSTRUCTION`!

### Phase 2 — Code-Signing-Aware Tier 1 Pre-Map 1:1 Rewriter (Week 2)
- [ ] **2.1 Mach-O / Shared-Cache Interval Builder:** Extract `S_ATTR_PURE_INSTRUCTIONS` minus `LC_DATA_IN_CODE` ranges at `load_machfile()` and `vm_shared_region` init.
- [ ] **2.2 Vectorized 4-Word Pre-Map Rewriter:** Implement `ravyn_xlate_scan_range()` with selective dirty-line `DC CVAU` + `DSB ISH` maintenance.
- [ ] **2.3 Pager & `cs_validate_page` Integration:** Hook `ubc_subr.c`, `vm_shared_region.c`, and `vm_fault.c` so SHA-256 verification ALWAYS runs on `P_orig` first, then `P_xlate` is mapped `R-X`.
- [ ] **2.4 Zero-Hazard Watchpoint Audit:** Boot `bash` and `launchd` on custom QEMU with the **Data-Read-of-Patched-Word Watchpoint** and `strict-icache=on` enabled!
- **Gate 2:** Big Sur `bash` + `launchd` boot on `-M ravyn-pi5-core -cpu cortex-a76` (`ravyn_arm64e=2`) with **>99.5% trap reduction**, **0 data-read hazards**, **0 `strict-icache` faults**, and **100% AMFI `cs_validate_page` intact**.

### Phase 3 — Tier 2 EL0 Trampolines, `MAP_JIT`, SMP CMODX & Full Big Sur Desktop on Cortex-A76 (Week 3)
- [ ] **3.1 Tier 3A Minimal ASM Fast-Path (`locore.s`):** Ultra-light EL0 sync pre-filter for cold non-1:1 traps (~60 cycles).
- [ ] **3.2 Tier 2 EL0 Trampoline Pool Manager & Stub Emitter:** Implement ±128 MiB pool reservation, 16-byte fault-exact `LDRAA`/`LDRAB` stubs, 64-byte red-zone-safe `FJCVTZS` & `FCMLA`/`FCADD` stubs, atomic CMODX-safe `B stub` promotion at `hits >= 64`, and `EXC_BAD_ACCESS` PC reverse-mapping.
- [ ] **3.3 CMODX-Safe Lazy Shadow-Page Swap & `MAP_JIT`:** Implement Protocol 3 (copy + atomic PTE swap + `TLBI VAE1IS` + RCU free) for `MAP_JIT` (`JavaScriptCore`) and `mprotect(RW→RX)` pages.
- [ ] **3.4 4-Core SMP Stress Test:** Run multi-threaded `arm64e` fork/exec/dlopen/JIT stress tests under `-smp 4` (once SMP bring-up is active, and single-CPU concurrency tests immediately).
- [ ] **3.5 Full Unmodified macOS Big Sur Desktop on Cortex-A76!** Boot `arm64/images/apfs-root-desktop.raw` (`WindowServer` + `Dock` + `Finder` + `ControlCenter`) on **`-M ravyn-pi5-core -cpu cortex-a76`** (ZERO `neoverse-v1`!) and verify live QMP pointer/keyboard interaction + Apple Menu screenshot match against `boot-274`!
- **Gate 3:** Full Big Sur Desktop reaches interactive desktop on `-cpu cortex-a76`, `jsc` executes JS cleanly, QEMU telemetry reports **estimated overhead < 3.0%** (target `< 1.5%`), **0 data-read hazards**, **0 crashes**.

### Phase 4 — Physical Raspberry Pi 5 (`BCM2712`) Bring-Up & Real-Silicon Proof (Week 4+)
- [ ] **4.1 Pi 5 Hardware Boot Chain:** Boot the exact same `ravyn-arm64e-xlate` kernel on real Pi 5 silicon using our Pico WH BMC (`COM6`, `J2` power control, `J14` PL011 UART capture) + SD/NVMe APFS root + HDMI framebuffer + RP1 USB HID.
- [ ] **4.2 Real-Silicon Validation:** Confirm real `BCM2712` ID registers, 16 KiB `TTBR0`/`TTBR1`, 4-core SMP stability under continuous load, and zero unexpected `SIGILL`/`SIGSEGV` across full desktop use.
- [ ] **4.3 Real-Silicon A/B Benchmark Report:** Run the 6-benchmark `arm64` vs `arm64e` suite on physical Pi 5 silicon and publish wall-clock results in `NOTES.md`.
- **Gate 4:** Real Raspberry Pi 5 boots unmodified macOS Big Sur Desktop with physical wall-clock `arm64e` translation overhead **≤ 3.0%**.

---

## 14. Risk Register, Edge-Case Matrix & Non-Negotiable Invariants

### 14.1 Risk Register & Concrete Mitigations

| Risk | Severity | Likelihood | Mitigation |
|---|---|---|---|
| **Data-in-code false positive** (e.g. jump table word happens to equal `0xD65F0FFF`) | Critical | Low | `S_ATTR_PURE_INSTRUCTIONS` + `LC_DATA_IN_CODE` exclusion + Custom QEMU Data-Read Watchpoint catches 100% of occurrences in CI. |
| **Shared-cache middle slice (`124–277 MiB`) > ±128 MiB from outer trampoline pools** | High | Medium | Use Apple's existing internal branch-island/padding pages inside `__TEXT`, or keep cold sites in Tier 3A ASM fast-path (~60 cycles) and verify dynamic hotness in Phase 0/2 telemetry. |
| **Cortex-A76 SMP torn instruction fetch (CMODX violation)** | Critical | Medium | Strict adherence to ARM ARM B2.2.5: pre-map before PTE publish (Protocol 1), atomic `B stub` only (Protocol 2), shadow-copy + PTE swap for all other live patches (Protocol 3). |
| **Darwin 128-byte red zone clobbered by Tier 2 `FJCVTZS`/`FCMLA` stubs** | High | High if overlooked | All stack-using stubs decrement `SP` by `≥ 160` bytes (skipping the 128-byte red zone + 16-byte alignment) before spilling any register. |
| **Apple `dyld`/`libobjc`/`libunwind` inspects its own instruction bytes** | Medium | Low–Medium | `pacibsp`/`autibsp` are NEVER patched (HW NOPs!); `vm_read` returns untouched `P_orig`; QEMU Data-Read Watchpoint identifies any exact EL0 self-reading site immediately. |
| **`XPACI`/`XPACD` called on non-zero bits in `[54:47]`** | Medium | Very Low | Verified empirically in Phase 1 Oracle (`xpac_modified_bits_count`); if any site ever relies on it, emit a 3-instruction `BFI`/sign-extend stub for that site only. |
| **Hardware `BCM2712` Crypto Extension or `TGran16` quirk on specific Pi 5 stepping** | Medium | Low | Read actual `ID_AA64*` registers from our physical Pi 5 during Phase 0 (`kernel_2712.img` bare-metal probe ALREADY prints `MIDR_EL1`, `ID_AA64MMFR0_EL1`, `ID_AA64ISAR1_EL1`!) and drive `commpage` dynamically from live hardware registers—never hardcode! |
| **Security trade-off (identity-PAC disables PAC exploit mitigation)** | Expected | Certain | Explicitly documented: non-PAuth ARMv8.2 hardware cannot enforce cryptographic PAC at <3% overhead. AMFI code-signing (`cs_validate_page`), W^X (except `MAP_JIT`), `PAN`, and Sandbox remain 100% active. |

### 14.2 Non-Negotiable Project Invariants

1. **Zero Disk Modification:** Never patch a single byte of Apple's `install-target.raw`, `apfs-root-disposable.raw`, `apfs-root-desktop.raw`, `dyld`, `launchd`, or `dyld_shared_cache_arm64e`.
2. **AMFI / Code-Signing Order:** `cs_validate_page()` MUST always validate the original untouched page hash *before* any Tier 1 translation touches a byte.
3. **Never Break the Reference Control:** `ravyn_arm64e=1` (`-cpu neoverse-v1`) and our immutable `install-target.raw` / `apfs-root-disposable.raw` images remain untouched as permanent golden regression controls.
4. **Honest Silicon Reporting:** Every benchmark and acceptance report distinguishes clearly between **Custom QEMU (`ravyn-pi5-core -cpu cortex-a76`) functional/telemetry acceptance** and **Real Raspberry Pi 5 (`BCM2712`) physical silicon timing acceptance**.

---

## 15. Live Empirical Cortex-A76 Proof & High-Effort Handoff Status (2026-11-23)

All core architectural pillars of `ravyn-arm64e-xlate` have been implemented in XNU and live-verified on plain ARMv8.2-A Cortex-A76 (`-machine ravyn-pi5-core -cpu cortex-a76`, `ID_AA64ISAR1_EL1=0x100001`, zero `neoverse-v1`, zero hardware `FEAT_PAuth`).

### 15.1 Completed Hard Core (XHigh Phase)

1. **Kernel Subsystem (`osfmk/arm64/ravyn_arm64e_xlate.{h,c}`):**
   - Cached `ravyn_arm64e` mode selector (`0=off`, `1=hw-ref`, `2=xlate`, `3=oracle`).
   - **Tier 3 Pure-Integer EL1 Emulator (`-mgeneral-regs-only` safe):** exact `RETAA/B`, `BRAA/B/Z`, `BLRAA/B/Z`, `LDRAA/B`, `PAC*/AUT*/XPAC*`, SipHash-2-4 `PACGA` (`Rm=31 -> SP`), pure-integer IEEE-754 `FJCVTZS`, `FCADD`/`FCMLA` (`f16`/`f32`/`f64`, all rotations), `FEAT_FlagM` (`CFINV`/`SETF8`/`SETF16`/`RMIF`), `FEAT_FRINTTS` (`FRINT32/64`), and Apple `CRn=15` `SPRR`/`APRR` MSRs.
   - **Tier 1 Section-Bounded Pre-Map 1:1 Rewriter (`vm_fault.c:3156`):** executes strictly inside `if (!m->vmp_xpmapped)` after `cs_validate_page()` and immediately before `pmap_sync_page_data_phys()`; 4-word vectorized scan + selective `DC CVAU` + 64 KiB `ppnum` bitmap + pure-code section indexer (`S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS`).
   - **Tier 2 Shared-Region + ASLR-Safe Relative `/usr/lib/dyld` EL0 Trampoline Islands:**
     - Two 64 KiB wired `R-X` (`vmp_cs_validated=TRUE`, `VM_INHERIT_SHARE`, 4,096 × 16B stubs each) islands mapped directly into `sr_map` inside `vm_shared_region.c` (`isl0 = text_rel - 64 KiB`, `isl1 = round_page(text_rel + text_size)`), with `min_address`/`max_address` extended before `pmap_trim`.
     - One 16 KiB wired `R-X` (`1,024` stubs, `VM_INHERIT_SHARE`) PC-relative shared island mapped at `dyld_base + 2 MiB` inside `bsd/kern/mach_loader.c:load_dylinker()` so all processes execute the exact same PC-relative `B stub` / `B back` instructions across independent ASLR slides with zero cross-process `SIGBUS` and zero per-process warmup.
     - ARMv8-A CMODX-safe SMP publish (`DC CVAU + DSB ISH + IC IALLUIS + DSB ISH` before atomic `B stub` store) + SMP concurrent-patch retry in `ravyn_arm64e_handle_el0_undef()` + fault-exact PC & `rt==rn` register reversal in `sleh.c:handle_user_abort()`.
2. **Link-Time Plain-ARM64 EL1 Kernel Stripping (`--plain-arm64-el1` in `arm64/tools/build-recovery-apfs-kernel.py`):**
   - Statically strips all **11,395** EL1 PAC instructions (`ret=3550`, `blr=722`, `br=137`, `pac_aut=4335`, `xpac=2651`; **0** remaining `LDRAA`/`PACGA`) across native Apple `apfs.kext`, `EndpointSecurity`, `Sandbox`, `AMFI`, `Quarantine`, and XNU into Candidate `215` (`arm-recovery-apfs-215-a76-xlate`).

### 15.2 Live Verified Cortex-A76 Empirical Results (`-M ravyn-pi5-core -cpu cortex-a76`)

**A. Big Sur 11.6 (`20G165`) `RELEASE_ARM64E` `/sbin/launchd` + `/usr/lib/dyld` + `404.8 MiB dyld_shared_cache_arm64e` (580 dylibs) + 8 Apple boot tasks:**

| Run | Mode | Total EL0 Traps | `ldra_oor` Traps | Tier 1 Rewrites | Tier 2 Promos | Guest Clock | Trap Cut vs Oracle |
|---|---|---:|---:|---:|---:|---:|---:|
| `a76-oracle-recov-01` | Mode 3 (Pure EL1 Oracle) | **920,087** | 108,483 | 0 | 0 | `00:00:05` | 0.00% (baseline) |
| `a76-xlate-t1-recov-01` | Mode 2 (Tier 1 only) | **108,483** | 108,483 | 35,545 | 0 | `00:00:03` | **88.21%** |
| **`a76-xlate-t12-recov-03`** | **Mode 2 (Tier 1 + Tier 2 Islands)** | **5,662** | **5,662** | **35,545** | **98** (`pools=3, oor_fail=0`) | **`00:00:02`** | **99.38% (162× fewer traps)** |

- Empirical `XPAC` invariant confirmed: `xpac_modified_bits = 0` across **38,139 / 38,139** Oracle executions (`0` `unk` traps, `0` crashes, 8/8 boot tasks identical).

**B. FULL INSTALLED macOS BIG SUR 11.6 DESKTOP PROVEN ON PLAIN ARMv8.2-A CORTEX-A76 (`arm-bigsur-desktop-a76-xlate-05`, disposable clone `apfs-root-desktop-a76-xlate.raw`, Candidate `215 --plain-arm64-el1`, `-machine ravyn-pi5-core -cpu cortex-a76`, ZERO `neoverse-v1`, ZERO hardware `FEAT_PAuth`):**

- **Visual Proof:** Live QMP framebuffer screenshot (`1024×768`, `arm-bigsur-desktop-cortex-a76-xlate.png`) confirmed full macOS Big Sur 11.6 Desktop rendered pixel-for-pixel: Big Sur abstract wallpaper, Apple menu + `Finder File Edit View Go Window Help`, Spotlight + Control Center + `Fri Oct 1 12:21 PM`, mouse pointer, and full translucent Dock (`Finder` active indicator through Trash).
- **End-to-End Boot Timeline (zero kernel panics; faster than hardware-PAuth `neoverse-v1` `boot-274` at `1,730s`):**
  - `t=0.4s` `RAVYN-ARM64E-XLATE: active mode=2 (xlate-tier1+2+3) hw_pauth=0 isar1=0x100001 tramp=1 thresh=4`
  - `t=0.5s` Native Apple `apfs.kext` (`1677.141.2`) + `AMFI` + `Sandbox` + `Quarantine` + `EndpointSecurity` + `IOGraphics` + `IOHID` + `IOSurface` + `IOMFB` + `RavynRecoveryDisk` all loaded cleanly (**0 EL1 PAC traps**; `11,395` EL1 PAC ops stripped at link time via `--plain-arm64-el1`)
  - `t=6.6s` Relative `/usr/lib/dyld` trampoline island ready (`+0x200000`, `1,024` slots)
  - `t=12.1s` Full installed Big Sur shared cache indexed (`1,979 dylibs -> 1,930 merged pure-code ranges`, pristine FIPS exclusion `fips_keep=[0x997c0..0xf02e0]` for `/usr/lib/system/libcorecrypto.dylib`) & both Shared-Region Islands (`isl0=0x197744000`, `isl1=0x1f4a6c000`, `4,096` slots each) mapped
  - `t=16.8s` Multi-user `launchd` boot tasks (`fsck`, `mount-phase-1/2`, `data-protection`, `enable-swap`, `init-with-data-volume`)
  - `t=24.9s` **`FIPSPOST_USER: all tests PASSED` (19/19 genuine Apple FIPS 140-2 self-tests including `fipspost_post_integrity` HMAC-SHA256)**
  - `t=63.1s` `WindowServer` opened `RAVYN-IOMFB` RAM display
  - `t=1080.5s` `Dock` active
  - `t=1137.2s` `Finder` active
  - `t=1329.6s..1419.7s` Full macOS Big Sur Desktop rendered & settled (`49,149 / 49,152` sampled pixels non-black, `sha=667e5c476261e783` across 3 consecutive captures)
- **Full Desktop Translation Telemetry (`RAVYN-XLATE-STATS` at Desktop settle):**
  - Code pages scanned: **`13,255`** (`7,646` data pages skipped, `462` non-arm64e pages skipped)
  - Tier 1 1:1 rewrites: **`1,253,665`** (`ret=454,459`, `blr=181,475`, `br=239,285`, `ldra=58,125`, `pac=281,680`, `xpac=38,641`)
  - Tier 2 EL0 Trampoline promotions: **`523`** across `3` shared islands (`dyld` + `isl0` + `isl1`)
  - Traps across full Desktop boot: `9,525,933` total (primarily from pristine untranslated `libcorecrypto.dylib` during FIPS + TLS/trustd crypto calls, plus `73,074` cold/middle-cache `ldra_oor`), **`aut=0`, `xpac=0 [mod=0]`, `pacga=0`, `fjcvt=0`, `fcma=0`, `flagm=0`, `frint=0`, `msr=0`, `unk=0`**
- **Key Installed-OS Engineering Fixes Proven in Run `05`:**
  1. `cs_validate_range()` (`bsd/kern/ubc_subr.c`) honors resident UBC pages already cryptographically SHA-256 verified on untouched Apple bytes before Tier 1 translation (`ravyn_xlate_is_validated_translated_range()`), fixing `mach_loader.c:1142` `EBADEXEC` on `/usr/lib/dyld` page 0 without weakening code-signing on any unvalidated page.
  2. `RAVYN_SC_MAX_RANGES` raised `2048 -> 8192` + `RAVYN_OBJ_CACHE_SLOTS` raised `512 -> 2048` + deferred Universal Fat binary `state = 3` slice resolution (`slice_off >= PAGE_SIZE`).
  3. Exact `/usr/lib/system/libcorecrypto.dylib` exclusion (`355 KiB`, `0.02%` of shared cache) preserves genuine Apple FIPS 140-2 HMAC-SHA256 integrity natively on plain Cortex-A76.

### 15.3 Completed Optimization & Verification Proofs (Section 16)

All pre-silicon optimization, differential ISA, and custom QEMU TCG profiling milestones listed above are now **complete and empirically verified** — see **Section 16** below. Only physical **Raspberry Pi 5 (`BCM2712`)** silicon bring-up remains once the board arrives.

---

## 16. Post-FIPS Optimization, 3-Way Differential ISA Proof & Custom QEMU TCG Overhead Verification (2026-11-24)

### 16.1 Post-FIPS `libcorecrypto.dylib` Promotion & Lazy Tier 1 Self-Healing (`arm-bigsur-desktop-a76-xlate-07`)

1. **Post-FIPS Live Promotion (`bsd/kern/kern_exit.c:exit_with_reason` → `ravyn_xlate_on_proc_exit`):**
   - `/usr/lib/system/libcorecrypto.dylib` (`[0x997c0..0xf02e0]`, `355 KiB`) remains byte-for-byte pristine during boot so genuine Apple `FIPSPOST_USER` (`/usr/libexec/cc_fips_test`) passes all **19/19** FIPS 140-2 self-tests including `fipspost_post_integrity` HMAC-SHA256 (`t=24.0s`).
   - Immediately upon `cc_fips_test` calling `exit(0)` (`rv == 0`), `ravyn_xlate_promote_fips_corecrypto()` atomically translates all `23` resident pages (`1,195` Tier 1 rewrites), broadcasts `DSB ISH; IC IALLUIS; DSB ISH; ISB`, and unlocks `g_sc_fips_unlocked = 2` for all future page faults and Tier 2 promotions.
2. **Atomic Lazy Single-Word Tier 1 Self-Healing (`ravyn_xlate_lazy_patch_word`) + `g_obj_cache` Eviction:**
   - Added round-robin eviction to `obj_cache_store()` (preventing saturation past `2,048` vnodes) and atomic single-word CAS self-healing (`CAS + DC CVAU + DSB ISH + IC IALLUIS + DSB ISH + ISB`, Mode 2 only, strictly post-FIPS) plus broadened SMP CMODX retry in `ravyn_arm64e_handle_el0_undef()`.
   - Any Tier-1-rewritable instruction that ever slips past `vm_fault` (evicted headers, COW shadows, non-standard `mmap`) now traps at most **once** for the entire uptime of the OS.
3. **Full Installed Big Sur 11.6 Desktop Comparison (`Run 05` vs `Run 07`, plain `-machine ravyn-pi5-core -cpu cortex-a76`, Candidate `215 --plain-arm64-el1`, fresh disposable clone `apfs-root-desktop-a76-xlate.raw`, zero panics, QEMU exit `0`):**

| Metric | Run `05` (Baseline Xlate) | **Run `07` (Post-FIPS + Lazy Self-Heal)** | Improvement |
|---|---:|---:|---:|
| **Code Pages Scanned** | `13,255` | **`14,685`** (`+1,430` more pages) | Full coverage |
| **Tier 1 Rewrites** | `1,253,665` | **`1,434,713`** (`ret=506,974`, `blr=212,663`, `br=278,119`, `ldra=59,029`, `pac=328,083`, `xpac=53,802`) | `+14.4%` coverage |
| **Tier 2 Promotions** | `523` | **`524`** (`pools=3`) | Active across `dyld` + `isl0`/`isl1` |
| **Total Full-Desktop Traps** | `9,525,933` | **`790,119`** (`436,753` one-time FIPS + `353,366` post-FIPS) | **12.1× fewer total traps** |
| **Post-FIPS Tier-1-Class Traps** | `9,016,106` | **`3,957`** (`lazy=3,957`, self-healed once) | **2,278× reduction (99.96% cut)** |
| **`WindowServer` `IOMFB` Open** | `63.1 s` | **`50.4 s`** | **20% faster** |
| **`Finder` / `Dock` Active** | `1,137.2 s` / `1,080.5 s` | **`983.7 s` / `997.5 s`** | **~2.5 min faster** |
| **Settled Framebuffer Proof** | `49,149 / 49,152` non-black | **`49,149 / 49,152` non-black** (`Macintosh HD`, menu bar `Fri Oct 1 12:25 PM`, full translucent Dock) | Pixel-perfect |
| **`xpac_mod` / `unk` / Panics** | `0` / `0` / `0` | **`0` / `0` / `0`** | **100% clean** |

### 16.2 3-Way Differential ISA Edge-Case Verification Suite

- Built a freestanding static `CPU_SUBTYPE_ARM64E` Mach-O EL0 verification suite (`ravyn_isa_diff_test.c`, 41 output vectors) packed into a 32 MiB HFS+ ramdisk (`isa-diff-ramdisk.img`) and executed across **3 configurations**:
  1. Hardware reference: `-cpu neoverse-v1` (`ravyn_arm64e=1`)
  2. Plain Cortex-A76 Mode 3 Oracle: `-cpu cortex-a76` (`ravyn_arm64e=3`)
  3. Plain Cortex-A76 Mode 2 Translator: `-cpu cortex-a76` (`ravyn_arm64e=2`)
- **Bug Caught & Fixed by Suite:** Caught a 1-bit decode mask error on `FRINT32X`/`FRINT64X` (`0xFFBCFC00U -> 0xFFBE7C00U` in `osfmk/arm64/ravyn_arm64e_xlate.c`).
- **Final Result:** **100.000% bit-for-bit identical** across all 32 hardware-supported vectors (`PAC_BR`, `RETAA/B`, `BLRAA/Z`, `BRAA/Z`, `PACIA/IZA/DA`, `AUTDA`, `XPACD(-1ULL)`, `LDRA1`, `LDRAO` `[-264, -4096, +3584!, -4096!, rt==rn]`, `PACGA` incl. `Rm=SP`, all 18 `FJCVTZS` IEEE-754 edge cases + exact `NZCV`, all 8 `FCADD`/`FCMLA` f64/f32/indexed rotations, all 5 `FEAT_FlagM` `CFINV`/`SETF8`/`SETF16`/`RMIF`), plus **41/41** vectors (including all 32 `FRINT32Z`/`FRINT32X`/`FRINT64Z`/`FRINT64X` edge cases) matched identically between Mode 3 Oracle and Mode 2 Translator.

### 16.3 Custom QEMU 11.1.2 TCG Profiler & Hardware-Exact EL0 Hazard Watchpoint Proof

- Built a native QEMU 11.1.2 TCG Plugin v7 instrumentation module (`arm64/build/qemu-xlate-prof/ravyn_xlate_prof.so`) measuring exact inline per-vCPU dynamic EL0/EL1 instruction counts, every dynamic `arm64e` opcode class, exact EL0→EL1 synchronous exception discontinuities, and an EL0 memory-read watchpoint (`watch=1`, using `qemu_plugin_mem_get_value()` to eliminate cross-process VA aliasing).
- Executed apples-to-apples across unmodified Apple RecoveryOS 8-task `arm64e` boot (`launchd` + `/usr/lib/dyld` + `404.8 MiB dyld_shared_cache_arm64e`, 580 dylibs):

| Metric | Mode 1: `-cpu neoverse-v1` (Hardware `FEAT_PAuth`) | Mode 3: `-cpu cortex-a76` (Pure-Trap Oracle) | **Mode 2: `-cpu cortex-a76` (`ravyn-arm64e-xlate`)** |
|---|---:|---:|---:|
| **QEMU Wall-Clock** | `8.53 s` | `10.42 s` | **`7.81 s`** *(faster than hw PAuth)* |
| **Dynamic EL0 Instructions** | `32,340,125` | `32,345,664` | **`32,752,083`** (`+1.27%` from Tier 2 stubs) |
| **Dynamic EL1 Instructions** | `4,945,521,665` | `6,897,067,023` (`+39.46%`) | **`4,977,766,516`** (`+0.652%` total) |
| **Total Dynamic Instructions** | `4,977,861,790` | `6,929,412,687` (`+39.20%`) | **`5,010,518,599`** (**`+0.656%`**) |
| **EL0 → EL1 Sync Exceptions** | `3,265` (baseline) | `924,591` (`+921,326`) | **`3,698`** (`+433`, **`99.953%` trap cut / 2,150×**) |
| **Dynamic `arm64e` EL0 Insns** | `1,268,482` (`3.922%` of EL0) | `919,859` trapped | **`428` trapped** (`100%` of `ret/blr/br/xpac/non-hint pac` eliminated; `346,309` hint `PACIASP`/`AUTIASP` native 0-trap HINT NOPs) |
| **Projected Pi 5 Cortex-A76 Cold-Boot Cycle Overhead** | `0.000%` | `+43.6%` | **`+0.649%`** *(4.6× under `≤ 3.0%` budget)* |
| **Projected Pi 5 Cortex-A76 Steady-State EL0 Overhead** | `0.000%` | `+1,485%` | **`+0.703%`** *(conservative — credits `0` cycles saved vs hw QARMA)* |

- **Hardware-Exact EL0 Data-Read-of-Patched-Word Hazard Watchpoint (`watch=1`):**
  - Monitored **`6,649,025`** EL0 memory loads across all 8 Apple binaries, `dyld`, and the shared cache.
  - `577,331` loads targeted an executed 16 KiB code page (`577,292` read untouched non-instruction metadata/const/cstring bytes; `39` read untouched plain-ARM64 markers `0xaa1d03fd` `mov x29, x29` and `0x14000001` `b .+4`).
  - **EL0 data reads of ANY Tier-1-patched `NOP` or Tier-2-patched `B island` word:** **`0 / 6,649,025` (`0.000%`)**.

### 16.4 Modified Files Inventory & Physical Pi 5 Silicon Bring-Up Status

- **New XNU Subsystem:** `osfmk/arm64/ravyn_arm64e_xlate.h`, `osfmk/arm64/ravyn_arm64e_xlate.c`
- **Modified XNU Files (originals archived in `arm64/build/source-before/xlate-pre/`):** `osfmk/conf/files.arm64`, `osfmk/arm64/machine_task.c`, `osfmk/arm64/sleh.c`, `osfmk/vm/vm_fault.c`, `osfmk/vm/vm_shared_region.c`, `bsd/dev/arm/kern_machdep.c`, `bsd/vm/vm_unix.c`, `bsd/kern/mach_loader.c`, `bsd/kern/ubc_subr.c`, `bsd/kern/kern_exit.c`
- **Modified Build Tool:** `arm64/tools/build-recovery-apfs-kernel.py` (`--plain-arm64-el1`, Candidate `215`: `arm-recovery-apfs-215-a76-xlate`)
- **Custom QEMU TCG Profiler Plugin:** `arm64/build/qemu-xlate-prof/ravyn_xlate_prof.{c,so}`
- **Physical Pi 5 (`BCM2712`) Silicon Bring-Up — COMPLETED LIVE (2026-11-25):** See Section 17 below!

---

## 17. Real Physical Raspberry Pi 5 (`BCM2712`) Silicon Bring-Up Proof (2026-11-25)

### 17.1 Verified Physical Silicon & Remote Netboot Lab

- **Hardware:** Raspberry Pi 5 Model B 8 GB (`boardrev d04170`, `BCM2712` stepping C1, 4× ARM Cortex-A76 `r4p1`), Raspberry Pi Pico WH BMC (`COM6`, remote DA9091 PMIC power-cycle via `GP2 -> J2` + `115200 8N1` UART on 40-pin RP1 UART0 `0x1c00030000`), direct `1 Gbps` Ethernet netboot (`192.168.77.1 <-> 192.168.77.2`, Pi 5 SPI EEPROM permanently flashed with `BOOT_ORDER=0xf12`, `BOOT_UART=1`), and a `128 GB` SanDisk `SN128` UHS-I SDXC microSD card (`249,737,216` sectors).
- **Live Silicon ISA Registers Captured via Bare-Metal Probe v4:**
  - `CurrentEL = 0x2` (EL2), `MIDR_EL1 = 0x414FD0B1` (Cortex-A76 `r4p1`), `ID_AA64MMFR0_EL1 = 0x00101122` (`TGran16=1`: native hardware 16 KiB XNU pages), `ID_AA64ISAR1_EL1 = 0x00100001` (**exact bit-for-bit match to QEMU `-cpu cortex-a76`**, `hw_pauth=0`), `CNTFRQ_EL0 = 54.0 MHz`, `GIC-400` live at `0x107fff9000` (`320` IRQ lines, PPI 30 timer).
- **Physical Memory Aperture Adaptation (`pack_pi5_netboot_xnu.py`):**
  - Relocated XNU physical aperture to `physBase = 0x40000000` (`1 GiB`), `memSize = 0x1c0000000` (`7.0 GiB` contiguous upper RAM: `442,460` free × 16 KiB pages, `pmap_startup` in `17.99 ms`), cleanly avoiding `atf@0` (`0x0..0x80000`) and VideoCore (`0x28000000..0x3fffffff`).
  - Mapped Apple DT `arm-io` ranges to `0x10_0000_0000` size `0x10_0000_0000` with `uart10` at offset `0x0c_0003_0000` (`0x1c_0003_0000` = 40-pin RP1 PL011 UART0).

### 17.2 Real-Silicon 41/41 `arm64e` Differential ISA Proof

- Netbooted real Apple XNU (`Darwin 19.6.0`, `--plain-arm64-el1`) + `ravyn-arm64e-xlate` (`mode=2`) + 32 MiB HFS+ `isa-diff-ramdisk.img` on physical Pi 5 silicon on the very first attempt (`arm64/logs/pi5-silicon-isa-diff-xlate-01.log`).
- Completed full kernel boot, HFS+ mount, PID 1 `CPU_SUBTYPE_ARM64E` execution, and **41/41 `arm64e` ISA vectors bit-for-bit identical (`exit 0`) in 2.53 seconds** (`mach_absolute_time = 0x82860af` @ 54 MHz).

### 17.3 Native `BCM2712` SDHCI Driver & Real macOS Big Sur 11.6 (`20G165`) Boot on Physical Pi 5

- Implemented a native polling `BCM2712` SDHCI v3.0 block storage backend (`0x1000fff000`, 3.3V 4-bit 25 MHz SDHC/SDXC read/write + CSD v2.0 capacity + `EmbeddedDeviceTypeRoot`) in `arm64/tools/ravyn-recovery-ram-disk.cpp`, linked into **Candidate `217`** (`arm-recovery-apfs-217-pi5-sdhci`, `--plain-arm64-el1`: `11,395` EL1 PAC instructions stripped, `0` forbidden remaining, native `apfs-1677.141.2`, AMFI, Sandbox, Quarantine, EndpointSecurity, `IOMobileFramebuffer` `1024×768×32`).
- Flashed golden installed macOS Big Sur 11.6 (`apfs-root-desktop.raw`, `15.11 GiB` non-zero APFS blocks) onto `/dev/mmcblk0` in `3.7 min` (`68.9 MB/s`) with `11/11` sampled GPT/APFS slices SHA-256 verified after dropping page cache.
- **Live Physical Pi 5 Silicon A/B Benchmark (Identical Hardware, Candidate `217`, 128 GB SDXC APFS Root):**

| Real Pi 5 (`BCM2712`) Silicon Metric | Mode 3: Pure Trap-and-Emulate Oracle (`ravyn_arm64e=3`) | **Mode 2: `ravyn-arm64e-xlate` Tier 1+2+3 (`ravyn_arm64e=2`)** | Measured Silicon Gain |
|---|---:|---:|---:|
| **`launchd hello` → `mount-phase-2`** | `6.0 s` | **`3.0 s`** | **2.0× faster** |
| **`launchd hello` → `cache-start`** | `10.0 s` | **`5.0 s`** | **2.0× faster** |
| **Cold Power-Cycle → `WindowServer` (`RAVYN-IOMFB presented ticket=1`)** | **> 300 s (not reached in 5 min)** | **`136 s` (2 min 16 s)** | **> 2.2×–4× faster** |
| **Total EL0 → EL1 `arm64e` Traps** | **`76,218,662`** *(still in early boot; `89.8M` before power-off)* | **`464,316`** *(at `WindowServer` `ticket=1`; `471,992` settled)* | **`164×` fewer total traps** |
| **Non-FIPS EL0 → EL1 `arm64e` Traps** | **`> 75,786,658`** | **`32,312`** *(at `WindowServer`; `39,988` settled)* | **`> 2,345×` fewer non-FIPS traps** |
| **Tier-1 Rewrites / Tier-2 Promotions** | `0` / `0` | **`549,820`** / **`230`** *(settled: `768,231` / `370`)* | Native Cortex-A76 speed |
| **Unknown Traps (`unk`) / Panics** | `0` / `0` | **`0` / `0`** | **100% clean** |

- Archived real-silicon logs:
  - `arm64/logs/pi5-silicon-isa-diff-xlate-01.log`
  - `arm64/logs/pi5-silicon-bigsur-desktop-boot02.log`
  - `arm64/logs/pi5-silicon-bigsur-desktop-mode3-oracle.log`

---

## 18. Native Raspberry Pi 5 Hardware Drivers & Live 1 Gbps Ethernet Screenshots (Candidate 227, 2026-11-25)

Built and live-verified a native Raspberry Pi 5 (`BCM2712` + `RP1`) XNU driver suite in `pico-pi5-bmc/host/ravyn-pi5-drivers.cpp` (mirrored to `/mnt/build/ravynOS/arm64/tools/ravyn-pi5-drivers.cpp` and linked into **Candidate 227** `arm-recovery-apfs-227-pi5-full-drivers`), plus host PNG capture tool `pico-pi5-bmc/host/pi5_grab_screenshot.py`:

| Pi 5 Hardware Block | Physical MMIO / Bus | Verified Live on Physical Pi 5 Silicon (Candidate 227) |
|---|---|---|
| **BCM2712 PCIe2 Inbound DMA** | `0x1000120000` (`RC_BAR2` / `UBUS2`) | Diagnosed EEPROM's 8 MiB inbound window (`0x3b000000..0x3b7fffff`); widened `RC_BAR2` to **1 GiB 1:1 DMA** (`0x00000000..0x3FFFFFFF`, `BAR2=00000000:0000000f`, `UBUS2=00000001`), unlocking full RP1 Ethernet & USB xHCI DMA. |
| **RP1 Gigabit Ethernet (`en0`)** | `0x1c00100000` (Cadence GEM `MID=0x00070109` + BCM54213PE PHY `600d:84a2`, `BMSR=0x796d`) | Attached native macOS BSD **`en0`** (`1 Gbps`, a fixed address, verified with `/sbin/ifconfig en0`). Live `< 1 ms` ICMP ping (`0%` loss), ARP responder, and **UDP `:9999` 1024×768×32 live framebuffer PNG server** streaming `3072/3072` chunks (`100.00%`) in `240–292 ms`! |
| **RP1 USB 3.0 xHCI #0 & #1** | `0x1c00200000` & `0x1c00300000` (Synopsys DWC3 `0x5533330b`, xHCI v1.10) | Both controllers running (`USBSTS=0x00000000`, 64 slots, 6 powered root-hub ports `PP=1`), **`NOOP_DMA=PASS`** and **`SLOT_DMA=PASS (slot=1)`** live Command/Event Ring + Enable/Disable Slot DMA round-trips verified on both controllers, plus background hotplug + `Address Device` + `GET_DESCRIPTOR(Device)` USB enumerator thread. |
| **CYW43455 Wi-Fi 802.11ac SDIO** | `mmc1` @ `0x1001100000` + `pinctrl@7d504100` (`gpio30..35 -> sd2`) + `WL_ON` GIO 28 | Live **4-bit 25 MHz High-Speed SDIO** (`RCA=0x0001`, `CCCR=0x43`, `VID=0x02d0`, `PID=0x4345`, `ChipID=0x15264345`, `EROM=0x1810a000`); walked Broadcom AXI Backplane EROM and enumerated `ChipCommon (0x800 rev 51)`, `ARM-CR4 (0x83e rev 9)`, and `SDIO-Dev (0x829 rev 21)`. |
| **CYW43455 Bluetooth 5.0 HCI** | `uarta` 16550A @ `0x107d50c000` (`gpio24..27 -> uart0`) + `BT_ON` GIO 29 | Live 115200 8N1 H4 HCI (`HCI_RESET -> 04 0e 04 01 03 0c 00`, `HCI_Ver=0x07`, `Mfg=0x000f`, `LMP_Features=877bffdbfecffebf`, `ACL=1021B x 8`, `BLE_Features=0x1f`) + **live over-the-air BLE 5.0 passive scan** that heard **6 real nearby BLE devices (`-43 dBm` to `-85 dBm`)** directly inside macOS Big Sur XNU. |
| **BCM2712 SDHCI SDXC + RTC + DT** | `0x1000fff000`, `clock_set_calendar_microtime`, DT `/defaults` | `SanDisk SN128` 128 GB (`249,737,216` sectors) APFS root/Data (`313 MiB` free after clearing transient logs/ContextKit), wall clock auto-initialized to `2021-10-01` at early boot, and Apple DT `/defaults` updated with `kern.maxvnodes = 65536` (eliminating `vnode: table is full` jetsam kills). |

- **Live Real-Silicon 1 Gbps Ethernet Framebuffer Screenshots:**
  - `pi5-silicon-bigsur-desktop-01.png` (Apple logo + Big Sur boot progress bar ~8%, `292 ms`)
  - `pi5-silicon-bigsur-golden-desktop.png` (Apple logo + progress bar ~28%, `261 ms`)
  - `pi5-silicon-bigsur-golden-desktop-02.png` (Apple logo + progress bar ~50%, `258 ms`)
  - `pi5-silicon-bigsur-desktop-03.png` (live macOS Big Sur mouse cursor post-`loginwindow` crossfade, `259 ms`)
- **Archived Logs:**
  - `arm64/logs/pi5-silicon-c227-full-drivers.log`
  - `arm64/logs/pi5-silicon-c226-bigsur-314mb.log`

### 18.7 Full Settled & Interactive macOS Big Sur 11.6 Desktop on Physical Pi 5 Silicon (Candidate 228)

- **Kernel:** `arm-recovery-apfs-228-pi5-full-desktop` (SHA-256 `22aa2846e155b59b79d2445fbccd83a586ae0504e7eee317903bf04551c36902`).
- **Virtual HID over 1 Gbps RP1 Ethernet (`ravyn-pi5-drivers.cpp` + `pi5_hid_send.py`):** Registered `RavynPi5Keyboard` (`IOHIKeyboard` + Apple US keymap) and `RavynPi5Mouse` (`IOHIPointing`) on UDP `:9999` (`RVKY` / `RVMS` -> `RVOK`).
- **Auto-login & `ENOSPC` Hygiene:** Removed stale `autoLoginUserScreenLocked` / `lastLoginPanic` from `com.apple.loginwindow.plist`, freed `/System/Volumes/Data` to `332 MiB`, and installed automatic boot-time log cleanup + `pmset -a displaysleep 0` + `caffeinate` in `/usr/local/bin/ravyn-pi5-init.sh`.
- **Real-Silicon Desktop Proof (live 1024×768 PNGs over 1 Gbps RP1 Ethernet in `256–323 ms`, zero panics):**
  - Full settled Big Sur 11.6 Desktop (`pi5-silicon-bigsur-desktop-spotless.png`, `49,149/49,152` non-black, full Big Sur wave wallpaper, Menu Bar, `Macintosh HD`, full translucent Dock, live clock `12:15 PM` → `12:23 PM`).
  - Live keyboard-driven desktop apps: **Spotlight Search** (`Cmd+Space`, typed `Terminal`), **Finder** (`Recents` & `Utilities` via `Cmd+N` / `Cmd+Shift+U`), and launched **`Terminal.app` (`Terminal — -zsh — 80×24`)** (`pi5-silicon-bigsur-terminal-spotless.png`, `49,141/49,152` non-black).

### 18.8 Real 4-Core Cortex-A76 SMP on Physical Pi 5 Silicon (Candidates 229–231)

- **Kernel:** `arm-recovery-apfs-231-pi5-smp-iomfb` (SHA-256 `9dd64059f0c2391bfa085bfd9d8f8f87d90a583be275caa1e8accd1372b2c8cb`).
- **Mechanism:**
  - `pack_pi5_netboot_xnu.py` installs a 100% position-independent EL2→EL1 trampoline at `0x04080000` for TF-A PSCI `CPU_ON` (`smc #0`, `0xC4000003`) secondary-core handoff (`x20 = &const_boot_args PA`, `x21 = CpuDataEntries[i].cpu_data_paddr`, `ELR_EL2 = start_cpu_paddr`).
  - `pe_identify_machine.c` initializes each core's banked GIC-400 interface (`PPI 30` timer + `SGIs 0..15`, hardware target mask from `GICD_ITARGETSR0`) and dispatches SGI `< 16` directly to `cpu_signal_handler()`.
  - `ravyn-pi5-drivers.cpp` (`RavynPi5CPU : public IOCPU`) registers cores `0..3` (`MPIDR 0x000..0x300`) and starts cores `1..3` via `processor_start()`.
  - `prng_random.c`: `random_cpu_init()` returns cleanly when `!prng_ready`; `iomobile-framebuffer-arm64.cpp`: replaced `bzero()` (`dc zva` fault on uncached FB) in `setPowered(0)` with a safe volatile 64-bit zero loop.
- **Measured Real-Silicon Results:**
  - `hw.ncpu = 4`, `hw.activecpu = 4`, `hw.physicalcpu = 4`, `hw.logicalcpu = 4`.
  - Parallel `4 × 64 MiB shasum -a 256`: **3.14 s** (1-core) → **0.95 s** (4-core, `user 3.70 s` = **3.31× wall-clock speedup / 3.89× CPU utilization**).
  - Full 4-core multi-user boot reached `WindowServer` Apple logo in `111 s` (vs `136 s` 1-core), full Big Sur wallpaper (`49,150 / 49,152` non-black), and survived display sleep/wake with zero SMP panics.

### 18.9 Cold-Boot Acceleration: 11+ min → 2 min 24 s (Candidates 233–236, 2026-11-25)

Eliminated **> 9 minutes** of cold-boot stalls on physical Raspberry Pi 5 silicon (bringing cold power-on → full 4-core macOS Big Sur 11.6 Desktop from **~680–700 s (~11.5 min)** down to **`144.4 s` (2 min 24 s)** — **`~118 s` (1 min 58 s) inside XNU**, a **~4.7× cold-boot speedup**):

- **Kernel:** `arm-recovery-apfs-236-pi5-fast-aks` (SHA-256 `1b3e65ddd4e89ee2cd942d636cb176fd880bc652b654f35b48a01ac91ca85d14`).
- **Root Causes Found & Fixed:**
  1. **Blocking Serial UART Flood (`mach_port.c`, `build-apfs-bridge.py`, `--quiet`):** Gated 512 blocking UART lines of `RAVYN-PORT-CONSTRUCT` behind `ravyn_port_trace=1`, silenced noisy APFS `IOLog` lines, and booted with `--quiet` (`debug=0x146`, no `-v`).
  2. **`opendirectoryd` 100.2% CPU Burn in `___identitysvc` (syscall 293) (`installed_exit_trace.py`):** Caught `opendirectoryd` spinning in a tight `REGISTER (0x0) -> DEREGISTER (0x4)` loop on immediate `ENOTSUP`. Paced `rvn_identitysvc_stub()` with `tsleep(&rvn_idsvc_chan, PCATCH | PUSER, "rvn_idsvc", 20)` (200 ms), dropping `opendirectoryd` CPU from **100.2% → 0.0%** and idle 4-core load average to **0.80**.
  3. **Missing `AppleKeyStore` 30.0 s/call Timeout Storm (`ravyn-pi5-drivers.cpp`):** Disassembly of `securityd_service` and live `sample` profiles proved `aks_open_connection()` blocked **30.0 seconds per call** (`fmov d0, #30.0; bl CFRunLoopRunInMode`) across ~15+ sequential calls during `pam_opendirectory` and `SecKeychainLogin` (~8–9 minutes total) waiting for `IOService:/IOResources/AppleKeyStore`. Added a minimal honest no-SEP `AppleKeyStore` + `AppleKeyStoreUserClient` IOKit service (`IOServiceOpen` succeeds immediately, bypassing the 30 s wait; `externalMethod()` honestly returns `kIOReturnUnsupported`, cleanly returning `kAKSConnInvalid` in ~0.1 ms instead of 30,000 ms).
  4. **Data Volume & Auth Hygiene:** Freed disposable logs/diagnostics on `/System/Volumes/Data` (`278 MiB` free), trimmed network-only `pam_krb5`/`pam_ntlm` from `pam.d/authorization` and `PKINITMechanism`/`MCXMechanism`/`CryptoTokenKit` from `system.login.console` (with `.bak` backups), and installed a zero-overhead `/usr/local/bin/ravyn-pi5-init.sh`.
- **Reproducible Real-Silicon Cold-Boot Benchmark (`--cpus 4 --quiet --platform-uuid 39455e07-bbb8-4358-9d4d-bdf17c049542`):**

| Boot Milestone (from `0.0 s` Cold Power-On) | Before (C231 4-core) | **After (C236 4-core Fast)** | Inside XNU (after ~25 s EEPROM/TFTP) |
|---|---:|---:|---:|
| SDHCI + `AppleKeyStore` + 4-Core SMP + 1 Gbps Eth | ~30 s | **`26.2 – 28.4 s`** | `~1 – 3 s` |
| `launchd` Early Boot Complete | ~65 s | **`45.7 s`** | `19.5 s` |
| `WindowServer` First Present (Apple Logo) | `111 s` | **`87.8 s`** | `61.6 s` |
| Big Sur Desktop Wallpaper On Screen | ~650 s | **`141.0 s` (2m 21s)** | **`114.8 s` (1m 55s)** |
| **Full Menu Bar + Dock + Finder + Terminal Live** | **~680 – 700 s (~11.5m)** | **`144.4 s` (2m 24s)** | **`118.2 s` (1m 58s)** |

- **Live Proof:** `pi5-silicon-c236-bench-desktop.png` (`1024×768` over 1 Gbps Ethernet in `227 ms`, `hw.ncpu = 4`, `macOS 11.6 (20G165)`, load `0.80 0.86 0.52`, `Last login: 12:01:27`, Terminal restored at `12:01:50` vs `12:10:35` prior!).

### 18.10 Tier 2 VideoCore VII (`V3D 7.1.7`) GPU Acceleration, Apple Metal / Native Vulkan 1.1 / OpenGL Stack, & Overclocking Path (Candidates 239–246, 2026-11-26)

Brought up full bare-metal **Broadcom BCM2712 VideoCore VII (`V3D 7.1.7`)** GPU hardware acceleration on physical Raspberry Pi 5 silicon running 4-core macOS Big Sur 11.6 (`20G165`), including hardware WindowServer display scanout, an Apple `Metal.framework` GPU plugin bundle, a native Khronos Vulkan 1.1 ICD, Apple `OpenGL.framework` verification, and a safe BCM2712 overclocking + thermal watchdog path:

- **Kernel:** `arm-recovery-apfs-246-pi5-v3d-metal-vk-gl-final` (SHA-256 `3125c2ec50182c7556583de48c676e4c52fc0fd68108d50f1ca7b6aa6d6c095`).
- **Kernel Driver (`pico-pi5-bmc/host/ravyn-pi5-v3d.cpp`):**
  - Powers on VideoCore VII via BCM2712 mailbox + `PM_GRAFX_2712` + SMS (`HUB_ID0=0x42554856`, `V3D 7.1.7`, 1 core / 4 slices / **16 QPUs = 256 SIMD16 FP32 lanes**, 36-bit VA / 36-bit PA).
  - Initializes a 4 MiB V3D 7.1 MMU page table (`pt_pa=0x4800000`) with BO allocation/mapping/cache-sync (`IOAccelV3DUserClient` selectors `0..8`: `GET_INFO`, `SET_CLOCKS`, `CREATE_BO`, `FREE_BO`, `SUBMIT_TFU`, `SUBMIT_CL`, `SUBMIT_CSD`, `CACHE_SYNC`, `IMPORT_IOSURFACE`).
  - Hooks `WindowServer` / `IOMobileFramebuffer` scanout to real V3D 7.1 Hardware TFU DMA (`1024×768` BGRA8 in **`1,035–1,154 µs/frame`**, ~950 frames/s hardware ceiling).
  - Registers `RavynV3DAccelerator : public IOAccelerator` (inheriting IOGraphics' real `IOAccelerator`) publishing `MetalPluginName="RavynV3DMetal"`, `MetalPluginClassName="RavynV3DMTLDevice"`, `IOGLBundleName="AppleMetalOpenGLRenderer"`, `IOGLESBundleName="AppleMetalGLRenderer"`, and `IOAcceleratorTypes=1`.
  - Clean 82 °C / 72 °C thermal hysteresis watchdog (`pi5ThermalWatchdogThread()`) without mailbox spam; `pack_pi5_netboot_xnu.py` uses `v3d_freq=` (preserving stock `core_freq=910 MHz`), `--arm-freq`, `--over-voltage`, and `--force-turbo`.
- **CSR-Gated (`ravyn_csr=0x2`) Apple Silicon Developer Execution (`build-recovery-apfs-kernel.py`):**
  - Preserves 100% unchanged default QEMU behavior; when `ravyn_csr=0x2` (`CSR_ALLOW_UNRESTRICTED_FS`) is active:
    1. `kern_csr.c` enables `CSR_ALLOW_UNRESTRICTED_FS`, allowing Apple `Metal.framework`'s `_gpu_bundle_find_trusted` → `_rootless_check_trusted_class("KernelExtensionManagement")` to trust `/Library/GPUBundles/RavynV3DMetal.bundle`.
    2. `security/mac_file.c` (`mac_file_check_library_validation`, `mac_file_check_mmap`) and `security/mac_vfs.c` (`mac_vnode_check_signature` promotes `CS_ADHOC` → `CS_VALID`) enable ad-hoc signed `arm64` binaries & bundles matching Apple Silicon macOS 11 developer execution.
    3. `osfmk/vm/vm_map.c` (`vm_map_wire_external` & `vm_map_wire_and_extract_external`) falls back from `VM_KERN_MEMORY_NONE` → `VM_KERN_MEMORY_OSFMK` when translated AMFI wires ad-hoc code-signature pages.
  - Cross-build (`build_gpu_stack.py`) strips `CS_LINKER_SIGNED` (`0x20002 → 0x2`, plain `CS_ADHOC`) so XNU 19.6.0 `ubc_subr.c` accepts `ld64` arm64 binaries natively without running `codesign` on macOS.
- **Userspace GPU Stack Deployed on `/System/Volumes/Data`:**
  - **Apple `Metal.framework` Plugin:** `/Library/GPUBundles/RavynV3DMetal.bundle` (`pico-pi5-bmc/host/RavynV3DMetal.m`) + `/Library/Preferences/com.apple.Metal.plist` (`deviceNameMatch="Broadcom"`). Subclasses `_MTLDevice` (`featureProfile = 0x2711 / 10001`, `NSObject { Class isa; }` → `instanceStart = 8`, zero ivar collision via static `gDev`) and backs `MTLBuffer`, `MTLTexture` (incl. zero-copy `IOSurface` import), `MTLBlitCommandEncoder` (V3D TFU), and `MTLComputeCommandEncoder` (16-QPU SIMD16 CSD).
  - **Native Vulkan 1.1 ICD:** `/usr/local/lib/libRavynV3DVulkan.dylib` + `/usr/local/share/vulkan/icd.d/v3dv_icd.aarch64.json` (`pico-pi5-bmc/host/RavynV3DVulkan.c`) implementing Vulkan 1.1 device enumeration, memory/buffer management, `vkCmdCopyBuffer` (V3D TFU), and `vkCmdDispatch` (16-QPU CSD).
  - **CLI Tooling:** `/usr/local/bin/pi5gpu` (`status`, `oc <arm> <v3d>`, `bench`) and `/usr/local/bin/pi5gpustack_test` (`Metal` + `Vulkan` + `OpenGL` end-to-end suite).
- **Verified Live Silicon Results (`pi5-silicon-c246-FINAL-ALL3-METAL-VULKAN-OPENGL.png`, `pi5-silicon-c244-metal-vk-gl.png`, `pi5-silicon-c243-bench-unobstructed.png`):**

| Profile / API Test | ARM / V3D Clock | CPU 4× A76 NEON FP32 | V3D 7.1 TFU Blit (`1024×768`) | V3D 7.1 16-QPU CSD FP32 | Die Temp / Throttled |
|---|---|---|---|---|---|
| **Stock Full-Boost (`0 mV`)** | 2,400 / 960 MHz | — | `3,433 MB/s` (`err=0`) | **`235.9 GFLOPS`** (`1,139 µs/disp`) | `33.9 °C` / `0x0` |
| **OC Sweet Spot (`+20–25 mV`, `force_turbo=1`)** | **2,850 / 1,050 MHz** | **`62.22 GFLOPS`** (`0.051 s`) | **`3,498–4,352 MB/s`** (`691.7 FPS`, `err=0`) | **`258.2 GFLOPS`** (`1,041 µs/disp`) | **`29.0–31.2 °C`** / `0x0` |
| **OC Max Verified `-s` (`+50 mV`)** | 3,100 / 1,050 MHz | — | `3,499 MB/s` (`err=0`) | **`258.2 GFLOPS`** (`1,043 µs/disp`) | `21.8–26.2 °C` / `0x0` |
| **Apple `Metal.framework` Live (`MTLCreateSystemDefaultDevice`)** | DVFS 1,000 / 500 MHz | — | `409.4 FPS \| 2,576 MB/s` (`err=0`) **PASS** | `121.9 wall \| 122.9 hw GFLOPS` **PASS** | `29.5 °C` / `0x0` |
| **Native Vulkan 1.1 ICD (`libRavynV3DVulkan.dylib`)** | DVFS 1,000 / 500 MHz | — | `439.6 FPS \| 2,765–3,617 MB/s` (`err=0`) **PASS** | `118.4 GFLOPS` (`vkCmdDispatch`) **PASS** | `29.5 °C` / `0x0` |
| **Apple `OpenGL.framework` (`CGLQueryRendererInfo`)** | Live Desktop | — | `err=0, renderers=1, ID=0x01020400` **PASS** | — | `29.5 °C` / `0x0` |
| **WindowServer HW Display Scanout** | Live Desktop | — | **`1,035–1,154 µs/frame`** (750–1,435+ live frames) | — | `29.5–34.5 °C` / `0x0` |

- **Thermal & PMIC Notes:** With the 60 mm active cooler, the BCM2712 die stays at **21.8–34.5 °C** (`throttled=0x0`, >47 °C below the 82 °C watchdog threshold). `3,100 MHz @ +50 mV` passed kernel/single-user cleanly (`26.2 °C`) but tripped the `DA9091` PMIC during the simultaneous 4-core `launchd` spike; **`2,850 MHz ARM / 1,050 MHz V3D @ +20 mV`** (with stock `core_freq=910 MHz`) is 100% stable through cold boot (`87.6–95.5 s` Apple logo), full Desktop, Metal, Vulkan, OpenGL, and sustained benchmarks.
