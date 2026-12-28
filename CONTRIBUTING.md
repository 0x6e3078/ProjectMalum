# Contributing

Everyone, people and automated agents alike, follows [`AGENTS.md`](AGENTS.md).

## What's active

| Path | What it is | How it's checked |
|---|---|---|
| `core/kext/`, `drivers/`, `boards/raspberry-pi-5/kext/` | `malum-kext`: the kernel drivers, C++20 | Freestanding AArch64 C++20 `-Werror` compile, then a boot test on a physical Pi 5 |
| `core/kernel/`, `boards/raspberry-pi-5/boot/` | `malum-xlate`: EL2 stub, EL1 translation, image packing | AArch64 `-Werror` EL2 build and the opcode translation unit tests |
| `drivers/v3d71/metal/` | VideoCore VII `MTLDevice` / Vulkan backend | Host/board build, GPU telemetry, and looking at what's on screen |
| `drivers/v3d71/air2v3d/` | LLVM AIR -> Mesa NIR -> V3D 7.1.7 compiler | CMake Debug/Release build and the always-on test suite (`ctest`) |
| `malum-bmc/` | RP2040 BMC harness and netboot tools | Python syntax/unit checks, plus explicit target safety checks |
| `arm64/`, `tools/`, `patches/`, `docs/archive/` | Old research and archived bring-up logs | Kept for reference, not built |

[docs/BOARDS.md](docs/BOARDS.md) says which code belongs where, how a new board starts, and where the files of an older
branch went.

## Checks

Run this from a clean checkout before you open a PR:

```bash
./scripts/check.sh
```

It needs `python3`, `clang++`, `ld.lld`, `llvm-objcopy`, `llvm-nm`, `aarch64-linux-gnu-gcc`,
`aarch64-linux-gnu-objcopy` and `aarch64-linux-gnu-readelf`, and stops if any are missing. `ruff` and
`clang-format` are skipped locally when they aren't installed, but CI requires them.

What it runs, in order:

1. `scripts/audit_repo.py`, which rejects Apple binaries, secrets and private workstation/scratch paths.
2. `git diff --check` on the working tree and on the committed range since `MALUM_DIFF_BASE` (or the merge base
   with `origin/main`), for whitespace errors and conflict markers.
3. `ruff check` over the Python.
4. `clang-format` on changed C/C++/ObjC lines.
5. Python syntax and host unit tests (`python3 -m unittest discover -s tests -v`). These cover `malum-xlate`
   opcode translation, `malum-kext` KPI generation and build portability.
6. The EL2 stub cross-compile (`aarch64-linux-gnu-gcc -Os -Wall -Wextra -Werror`), checking that the binary
   fits the stage-0 slot and has no RWX segments.
7. `scripts/check_boards.py`, the rules for boards: core names no board or chip, each board uses only its own drivers,
   and a change for another board leaves the Pi's drivers as they are.
   Then a freestanding C++20 cross-compile of `malum-kext` against synthetic KPI stubs, so every driver has to build
   without Apple inputs: `clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror`.
8. `malum-air2v3d` CTest, only when `MESA_BUILD_DIR` points at a built Mesa tree.

## Environment variables

Build scripts default to paths inside the repo. Nothing should hardcode a workstation directory. Override with:

- `MALUM_WORK_DIR`: working directory for intermediate boot/kernel images (default `./build/work`)
- `MALUM_KC_REF`: your reference kernelcache, used when injecting `malum-kext`
- `MALUM_TFTP_DIR`: optional netboot TFTP output directory
- `MESA_SRC_DIR` / `MESA_BUILD_DIR`: Mesa source and build paths for `malum-air2v3d`
- `MALUM_DIFF_BASE`: base commit for the diff checks in `scripts/check.sh`

## Legal

- Never commit Apple binaries, kernelcaches, IPSWs, `.metallib` archives, private SDKs, keys or personal paths.
- Keep upstream attribution and licenses in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## Pull requests

Use [`.github/PULL_REQUEST_TEMPLATE.md`](.github/PULL_REQUEST_TEMPLATE.md), and say honestly what you actually
tested on (host, emulator, CI or a real Pi).
