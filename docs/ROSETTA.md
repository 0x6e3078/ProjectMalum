# Rosetta 2 on the Pi (experimental)

macOS can run Intel (x86_64) apps on the Pi through Apple's Rosetta 2. It works, and it is slow: translated
code runs 8 to 80 times slower than native, depending on the program. It is meant for the odd tool or app that
has no Apple silicon build.

## What it takes

The Cortex-A76 lacks several things Rosetta relies on. Malum supplies them:

| Rosetta needs | The A76 | Malum |
|---|---|---|
| The kernel's x86_64 exec gate (AIDR_EL1 bits) | No Apple bits | The EL2 stub answers AIDR_EL1 reads with the bits the gate checks. On by default; build with `MALUM_EL2_ROSETTA_AIDR=0` to leave it out. |
| FEAT_FlagM / FlagM2 (CFINV, RMIF, SETF8/16, AXFLAG, XAFLAG) | Missing | Emulated in the EL1 shim (`core/kernel/flagm_emulate.h`) |
| FEAT_FRINTTS, FEAT_JSCVT | Missing | Emulated in the EL1 shim (`core/kernel/el0_translate.h`), also used by native JavaScriptCore |
| Apple's TSO memory-ordering mode | Missing | Every translated thread runs on CPU 3, so translated threads never run in parallel and can't see each other's reordering |
| Apple IMPDEF registers on translated threads' kernel entry/exit | Missing | Reads return 0 and writes are ignored |
| AFPCR_EL0, which holds MXCSR's FTZ and DAZ | Missing | FPCR.FZ is set when both are on (`nep_afpcr` in `core/kernel/nep_emulate.h`) |

You also need Apple's Rosetta software, which Malum doesn't ship:

1. **The Rosetta runtime**, `/Library/Apple/usr/libexec/oah/`. On a Mac this is the `RosettaUpdateAuto` package that
   `softwareupdate --install-rosetta --agree-to-license` installs. Whether Apple's update server offers it to the Pi
   is untested. Copying `/Library/Apple/usr/libexec/oah` from your own Mac (same or newer macOS) works.
2. **The Rosetta cryptex** (the x86_64 system libraries). It is a disk image inside the macOS IPSW you install from
   (for 27.2.1 / 26B131: `141-12278-177.dmg`). Copy its contents as plain files into
   `/System/Volumes/Preboot/Cryptexes/Rosetta`, so that folder holds `System` and `usr`, as on a Mac. It takes
   about 6 GB with APFS compression, as Apple stores it, and more than twice that without.

Then `arch -x86_64 /usr/bin/true` should exit 0, and Intel apps open normally.

AVX/AVX2/FMA are off unless the app runs with `ROSETTA_ADVERTISE_AVX=1` in its environment.

## Scalar SSE: patching the translator

This takes two steps: patch the translator (this section), then translate the system libraries again with it
([next section](#the-system-libraries)). The first covers only code the Pi translates itself.

Without it, translated `addsd`, `mulss`, `minsd`, `cmpltsd`, `roundsd` and similar instructions clear the
upper bits of the XMM register (see the first known limit). Rosetta translates each of them into one AArch64
scalar instruction that writes the XMM register in place (`addsd %xmm1, %xmm0` becomes `fadd d0, d0, d1`). On
Apple's cores Rosetta turns on an alternate FP mode for translated threads (the same thing FEAT_AFP's FPCR.NEP and
FPCR.AH do) in which such instructions keep the rest of the register and follow x86 NaN, min/max and compare rules.
The Cortex-A76 has no such mode, and Rosetta on macOS has no other code path: at startup it requires either
Apple's mode or FEAT_AFP and stops with "Unsupported floating point mode" otherwise.

`core/kernel/rosetta_nep_patch.py` patches your copy of the two translators. It hooks the function both use to
append each AArch64 instruction word to the translated code, and replaces the words that depend on Apple's FP mode or
that the A76 lacks with a few ordinary instructions:

| x86 | Translated code on the Pi |
|---|---|
| `addsd`, `mulss`, ... | The operation into a temporary register, a check of the result for NaN, and an insert of the low part |
| `minsd`, `maxps`, ... (scalar and packed) | FCMGT and BSL, which pick x86's operand for NaN and signed zero |
| `cmpltsd`, `vcmpsd`, in-place `sqrtsd`, `roundsd`, `cvtsd2ss` | The operation into a temporary register, then an insert |
| `cvttsd2si` and others that use FRINT32/FRINT64 | FCVTZS, FRINT and a range check |
| `ucomisd`, `comisd` | AXFLAG becomes three instructions that keep V set for "unordered" |

The method and most of the hook (`core/kernel/rosetta_hook.c`) are Pectin's (github.com/Cosmo/pectin, MIT). The
replacements borrow v30 and v31, and only if the translator's register allocator lists them as free at that point, and
x30, which translated code uses only for calls. `core/kernel/build_rosetta_hook.py` compiles the hook and writes it into
the patch script; it is needed only after a change to the hook.

What the hook can't replace it marks: the instruction becomes an UNALLOCATED variant with the same register fields and
traps to the EL1 shim, which computes what an M1 computes (`core/kernel/nep_emulate.h`). That happens when

- the result is NaN, since x86 and Arm choose different ones,
- v30 or v31 is taken,
- the instruction is FRECPE or FRSQRTE, which `rcpps`, `rsqrtps`, `rcpss` and `rsqrtss` become. In Apple's mode they have
  12 correct bits, as x86 promises; on the A76 they have 8, and code that refines them with one Newton step (Accelerate's
  `vDSP_vdiv`, for example) ends up with about 16 bits instead of 23. The emulation gives an M1's results bit for bit,
  for every input fraction, and runs in the EL0 exception vector (`core/kernel/flagm_fast.S`), not in XNU's full
  exception path.

On any other machine a marker raises SIGILL, so a patched Rosetta is only for the Pi. Native code is not affected: the
shim only takes the markers from Rosetta threads.

The same hook fixes x86 PF after `ucomisd`/`comisd`. Rosetta reads PF from NZCV bit 26 (`mrs x24, nzcv` then
`ubfx w24, w24, #26, #1`), an Apple-only bit that is always 0 on the A76, so a NaN compared "equal" to any
number. The patched translator reads bit 28 (V) there instead. Rewritten are only such UBFX and SBFX words that follow an
`mrs Xn, nzcv` of the same register within 4 instructions, with no instruction writing that register in between.

Copy `/Library/Apple/usr/libexec/oah/libRosettaRuntime` and `/Library/Apple/usr/lib/libRosettaAot.dylib` from the
Pi to a Mac (the patching itself works anywhere Python 3 runs; the signing needs macOS `codesign`) and patch them:

```sh
python3 core/kernel/rosetta_nep_patch.py --sign libRosettaRuntime     # keeps libRosettaRuntime.nep-orig
python3 core/kernel/rosetta_nep_patch.py --sign libRosettaAot.dylib
```

`--sign` re-signs the file ad hoc (keeping its identifier) and prints its CDHash. A file patched by an older
version of the script is upgraded in place; `--check` exits 0 only for the current version. The
Rosetta runtime and `oahd-helper` only load libraries the kernel trusts, so build the next boot image with both
patched files in the TrustCache (add them to any `--extra-bins` list you already pass; the single-module `--trustcache` path ignores
`--extra-bins`, see [core/kernel/README.md](../core/kernel/README.md)):

```sh
python3 boards/raspberry-pi-5/boot/malum_pack.py --trustcaches ... --extra-bins libRosettaRuntime,libRosettaAot.dylib
```

Then, on the Pi with SIP off, put the files in place and throw away the translations the old translator made:

```sh
sudo cp libRosettaRuntime /Library/Apple/usr/libexec/oah/libRosettaRuntime.new   # new file, then rename:
sudo mv /Library/Apple/usr/libexec/oah/libRosettaRuntime.new /Library/Apple/usr/libexec/oah/libRosettaRuntime
sudo cp libRosettaAot.dylib /Library/Apple/usr/lib/libRosettaAot.dylib.new          # running x86 programs keep
sudo mv /Library/Apple/usr/lib/libRosettaAot.dylib.new /Library/Apple/usr/lib/libRosettaAot.dylib   # the old one
sudo launchctl kill TERM system/com.apple.oahd
sudo rm -rf /var/db/oah/*
```

Boot the new image before running anything x86: until the CDHashes are in the TrustCache, every x86 program fails
to start. `/var/db/oah` holds the translations the Pi made, not those of the system libraries.

The patched AOT library also needs a kernel built from this tree. Apple lists the CDHash of every AOT file its own
translator makes for a system binary (`dyld.aot`, the AOT of `/usr/bin/true`, ...) in the static TrustCache, and
AMFI requires the AOT of a trust-cached binary to be listed too. AOT made by the patched library differs, so every
x86 launch failed with `Attachment of code signature supplement failed: 1`. `inject_el1_shim.py` turns that
requirement off (one instruction in `supplementalVnodeCheckSignature`). Such AOT files then need the AMFI
signature that `oahd-helper` gets from the kernel for each file, as the AOT of every non-system x86 program
always has.

`rosetta_nep_patch.py --check FILE` says whether a file is patched. The script finds the emitter and the register
allocator by the shape of their code and refuses, changing nothing, on a Rosetta build where either doesn't match. To undo, put the
`.nep-orig` files (Apple's originals, which need no TrustCache entry) back the same way and clear `/var/db/oah`
again.

What the two steps do not fix:

- Packed arithmetic (`addps`, `mulpd`, `dpps`, ...) and FMA with NaN: which NaN comes out, and the sign of the NaN for an
  invalid operation, follow Arm. That it is a NaN is right. The same goes for the few scalar operations Rosetta computes
  in a temporary register (`sqrtsd` into another register, for example).
- OF reads 1 after an unordered `ucomisd` instead of 0. ZF, PF and CF are right.
- The exception flags in MXCSR can differ from an M1's.
- If v31 is taken, a packed min/max that writes over one of its operands follows Arm's rules for NaN and signed zero, and
  a compare into its second operand clears the upper part. No program translated in the tests had such a place.

## The system libraries

libSystem, libm, Accelerate, AppKit and the other Intel system libraries live in the x86_64 shared cache, and Apple
ships that already translated: `aot_shared_cache.0` to `.6` beside `dyld_shared_cache_x86_64*` in the cryptex's
`System/Library/dyld`. Apple's translator made them, so they lack the replacements, and patching the Pi's translator doesn't
change them. Programs then compute correctly in their own code and wrongly in the libraries: on a Pi 5 with the patched
translator, 25 of 117 library functions still differ from an M1, and `sinf` returns 0 instead of 0.84.

Make new ones on a Mac with Rosetta, from your own copy of the cryptex and the patched `libRosettaAot.dylib`:

```sh
python3 core/kernel/rosetta_aot_cache.py --translator libRosettaAot.dylib 141-12278-177.dmg aot
```

It runs the Mac's own `oahd-helper` with the patched library, one cache at a time, and stops if the Mac's Rosetta is
another version than the cryptex's. macOS 27.4 beta has the version of 27.2.1. Expect half a minute and up to 5 GB of
memory for each cache on an M1, and about 3 GB for the result. Then replace Apple's files on the Pi, with SIP off, and
restart:

```sh
tar -C aot --uid 0 --gid 80 -cf - . | ssh PI \
  'sudo tar -C /System/Volumes/Preboot/Cryptexes/Rosetta/System/Library/dyld -U --no-fflags --hfsCompression -xpf -'
```

(`sudo` must not ask for a password there. Otherwise copy the folder over first.) `-U` writes new files, so running
x86 programs keep the old ones, and `--hfsCompression` keeps them at about a third of their size.

What checks these files when an x86 program starts (26B131):

- Rosetta's `runtime` compares the UUID with the x86_64 cache, the version with its own, and the sizes with the file.
  The patch makes the code longer, so the sizes differ from Apple's, but they still match the file.
  `rosetta_aot_cache.py` checks that, and that each file stays inside its 4 GB of address space. The runtime then attaches the ad hoc
  signature in the file, which must cover all of it.
- The kernel maps a file into the shared region only if its CDHash is in a trust cache or root owns the file, so the
  new files need no TrustCache entry but must belong to root. It also wants the SIP flag `restricted` on the file
  unless SIP's file system protection is off, as in Malum's images. Apple's files have it (`chflags restricted`).
- They are not AOT supplements, so `supplementalVnodeCheckSignature` and its patch above don't matter for them.

Don't just delete Apple's files. According to Pectin, macOS then translates the libraries on the Pi for over ten
minutes, and Intel programs can't load the result. Translate again whenever `rosetta_nep_patch.py` changes. To undo,
copy Apple's files from the cryptex image back.

The method is Pectin's (github.com/Cosmo/pectin). The tool is tested on a Mac, where Apple's translator run this way
gives Apple's file byte for byte. The new files have not run under Malum on the Pi yet.

`core/kernel/insncheck/x86libs.c` compares 117 results of libm, libc and Accelerate with an M1
(`./x86libs x86libs_m1.txt`), and three of its own code, which tell a wrong library from a wrong translator.

## Tests

`tests/test_rosetta_hook.py` runs the hook out of a patched file, and the code it writes, in QEMU as a Cortex-A76 and
compares each replacement with the emulation of an M1, with v30 and v31 free and taken.

`core/kernel/insncheck/sselanes.c` tests the scalar instructions from the x86 side; `sselanes_m1.txt` and `sselanes_m1_avx.txt`
are its output on an M1 (`./sselanes`, `ROSETTA_ADVERTISE_AVX=1 ./sselanes`). `core/kernel/insncheck/pfcheck.c` does
the same for PF after FP compares (`pfcheck_m1.txt`, identical to a real x86 CPU). On the Pi, with the patched
translator, expect its `OF=` column to read 1 for unordered compares, and its `int` lines (PF after `test`/`add`)
and the `lahf` AF bit to differ.

`core/kernel/insncheck/x86signal.c` computes while a timer signal arrives every 50 microseconds and its handler uses the
same registers. It must report 0 wrong rounds and the hash 77916ce61f4fe149 on an M1, 3890ea4d6e47fd1e on the Pi. The only
difference behind it: `sqrtsd` and `sqrtss` of a negative number give a NaN with the sign clear, x86 one with the sign set.

## Tested

On a Pi 5 at 3.1 GHz:

- Command-line tools: `perl`, `python3` (sqlite3, json, re, hashlib, zlib), `bzip2` (four copies at once) and `jq`
  (the Intel-only release build) give output identical to the native tools.
- An AppKit/Core Animation app (the x86_64 slice of a universal binary) opens its window and animates.
- A SIMD test (SSE2, SSE4.2, and with `ROSETTA_ADVERTISE_AVX=1` AVX and AVX2) gives the expected results.
- Node.js 22 (darwin-x64) starts and runs worker threads. Without the patched translator `Buffer.toString('hex')`
  throws `RangeError`, even with `--jitless` (see "PF" under Known limits); with it, not yet tested on the Pi.
- A TSO litmus suite (message passing, load buffering, store buffering with MFENCE) with 4 pairs of threads:
  0 forbidden outcomes.

## Speed

Wall time for the same job, x86_64 build under Rosetta against the native arm64 build, on the Pi 5 at 3.1 GHz and
on an M1 MacBook Air for comparison (48 MiB of mixed text, 1,000,000-row SQLite script):

| Job | Pi native | Pi x86_64 | Slowdown on the Pi | Slowdown on the M1 |
|---|---|---|---|---|
| gzip | 1.6 s | 13.0 s | 8x | 1.0x |
| sqlite3 | 3.8 s | 184 s | 48x | 1.4x |
| bzip2 | 3.7 s | 297 s | 81x | 1.4x |
| Core Animation app, 200 moving layers | 60 fps | 48 fps | | |

Native code is not affected. Main without these changes and with them, on the same Pi: the same desktop frame rates
(window drag 19.7 / 20.0 fps on screen, a 200-layer animation 58.8 / 60.0 fps in the app), the same app launch times,
JavaScriptCore kernels 4106 / 3964 ms, and `insncheck` matching an M1 on 51 instruction kinds instead of 45.

Almost all of the difference comes from FlagM: Rosetta follows nearly every flag-setting x86 instruction with
CFINV or RMIF, which the A76 traps, so tight loops take an exception every few instructions (about 2.7 million
a second). Patching those sites once instead of trapping on each execution is the planned fix (Tier 2 in
[ARM64E-PI5-TRANSLATION-ARCHITECTURE.md](ARM64E-PI5-TRANSLATION-ARCHITECTURE.md)).

Two pieces of that are in the kernel, both on by default; the boot-arg `malum_flagm_patch` (a bit mask, default
`7`; bit `4` is for JavaScript and has nothing to do with Rosetta) selects them, and `malum_flagm_patch=0` turns all off:

- `1`: the EL0 synchronous vector emulates the six FlagM instructions itself (`core/kernel/flagm_fast.S`), before
  XNU saves any state, instead of going through XNU's full exception path to the shim. It does the same for
  FJCVTZS and FRINT32Z/32X/64Z/64X, which JavaScriptCore and V8 use for JavaScript number-to-integer conversions,
  with the shim's own code (`fp_fast_regs` in `core/kernel/el0_translate.h`).
- `2`: the shim replaces a FlagM instruction by a NOP the first time it traps when the flags it writes are
  overwritten before anything reads them (`core/kernel/flagm_sites.h`). That decision assumes no flag is passed
  across a call or a return (true of compiled x86-64 and arm64 code); pages user code can write are left alone.
- `3`: both. With `malum_trapstat=1` the vector path is off, so the census still counts every trap; NOPs show up
  as `word` rewrites.

`ioreg -rn MalumPi5Status -w0 | grep -A8 TrapShim` shows what the kernel applied. On the Pi, before the FP
instructions were added to the vector, `3` took gzip to 4.1 s, bzip2 to 63 s and sqlite3 to 23 s (13.0, 297 and
175 s with `0`).

## Known limits

- **Some x86 floating-point code computes wrong values unless the translator is patched and the system
  libraries are translated again with it.** Apple's cores have a
  mode, set through AFPCR_EL0, in which scalar floating-point instructions keep the upper half of the destination
  register, as x86 SSE does. Rosetta relies on it, and the A76 doesn't have it, so translated `addsd`, `subsd`,
  `mulsd`, `divsd`, `minsd`, `maxsd` (and the `ss` forms), `cmpeqsd`/`cmplesd`/`cmpltsd` and in-place
  `roundsd`/`sqrtsd`/`cvtsd2ss` clear the upper bits of the XMM register where x86 keeps them, and `minsd`/`maxsd`
  with NaN or zero inputs and arithmetic with NaN inputs return Arm's choice instead of x86's. `cvtsi2sd` and
  `sqrtsd`/`cvtss2sd` into a different register are correct. Code that keeps a value in the upper half across such
  an instruction gets a wrong result without any error. The SIMD test above only looks at the low half, which is
  why it passes. See "Scalar SSE: patching the translator" and "The system libraries" above for the fix and what it
  leaves.
- **One CPU.** All x86 threads of all x86 processes share CPU 3 (the boot-arg `malum_rosetta_cpu=N` picks another). Multithreaded Intel apps don't scale, and a
  thread that spins waiting for another translated thread holds the CPU until it is preempted.
- **Threads are bound lazily**, at their first trap into the shim. Rosetta code traps within microseconds of
  starting, but a thread that never executes a trapping instruction stays unbound and could, in principle, observe
  another thread's reordering.
- **Real-time x86 threads** (audio I/O threads, for example) are bound to the same CPU as everything else. Audio
  apps under Rosetta may glitch.
- **PF and AF flags.** Rosetta keeps the x86 parity and adjust flags in Apple-only NZCV bits that the A76 doesn't
  have, so with Apple's translator both read as 0. Code that tests parity after a floating-point compare
  (`ucomisd` followed by `jp`, the NaN check compilers and V8 emit) takes the wrong branch: in Node.js 22,
  `Math.trunc(undefined)` gives -2147483648 instead of NaN and `Buffer.toString('hex')` throws `RangeError`. The
  patched translator fixes PF after FP compares. AF still reads 0; PF after integer instructions reads as OF instead
  of 0 (both wrong), and OF reads 1 after an unordered `ucomisd` instead of 0 (compilers don't read it there).
- **MXCSR flush-to-zero and denormals-are-zero** work only together, as FPCR.FZ. One without the other is ignored. With
  both on, some results differ from an M1's: a result that rounds up to the smallest normal number becomes 0, since Arm
  flushes before rounding and x86 after (for `cvtsd2ss`, doubles less than 2^-151 below 2^-126), and min/max can return a denormal operand unchanged.
- No Rosetta for Linux VMs.
