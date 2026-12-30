#!/usr/bin/env bash
# Unified local & CI verification entrypoint for Project Malum.
# Runs entirely on a Linux host without proprietary Apple binaries.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

# Explicit dependency preflight contract
REQUIRED_TOOLS=(
    python3
    clang++
    ld.lld
    llvm-objcopy
    llvm-nm
    aarch64-linux-gnu-gcc
    aarch64-linux-gnu-objcopy
    aarch64-linux-gnu-readelf
)
MISSING_TOOLS=()
for tool in "${REQUIRED_TOOLS[@]}"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        MISSING_TOOLS+=("$tool")
    fi
done
if [ "${#MISSING_TOOLS[@]}" -gt 0 ]; then
    echo "ERROR: missing required toolchain binaries: ${MISSING_TOOLS[*]}" >&2
    exit 1
fi

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/malum-check.XXXXXX")"
trap 'rm -rf "$TMP_WORK"' EXIT

echo "=== [1/8] Repository hygiene, secret, binary & portability audit ==="
python3 scripts/audit_repo.py

echo "=== [2/8] Git whitespace & conflict marker check (working tree + commit range) ==="
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git diff --check
    DIFF_BASE="${MALUM_DIFF_BASE:-}"
    if [ -n "$DIFF_BASE" ] && ! git cat-file -e "${DIFF_BASE}^{commit}" 2>/dev/null; then
        DIFF_BASE=""
    fi
    if [ -z "$DIFF_BASE" ] && git rev-parse --verify origin/main >/dev/null 2>&1; then
        DIFF_BASE="$(git merge-base origin/main HEAD || true)"
    fi
    if [ -n "$DIFF_BASE" ] && [ "$DIFF_BASE" != "$(git rev-parse HEAD)" ]; then
        echo "[DIFF] Checking committed range ${DIFF_BASE:0:10}..HEAD"
        git diff --check "${DIFF_BASE}..HEAD"
    fi
else
    echo "[SKIP] Not inside a git worktree"
fi

echo "=== [3/8] Python static lint (ruff) ==="
if command -v ruff >/dev/null 2>&1; then
    ruff check core drivers boards malum-bmc scripts tests
elif [ -n "${CI:-}" ]; then
    echo "ERROR: ruff is required in CI" >&2
    exit 1
else
    echo "[SKIP] ruff not installed locally"
fi

echo "=== [4/8] C/C++/ObjC formatting check on changed lines (clang-format) ==="
if command -v clang-format >/dev/null 2>&1 && git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    DIFF_BASE="${MALUM_DIFF_BASE:-}"
    if [ -n "$DIFF_BASE" ] && ! git cat-file -e "${DIFF_BASE}^{commit}" 2>/dev/null; then
        DIFF_BASE=""
    fi
    if [ -z "$DIFF_BASE" ] && git rev-parse --verify origin/main >/dev/null 2>&1; then
        DIFF_BASE="$(git merge-base origin/main HEAD || true)"
    fi
    if [ -n "$DIFF_BASE" ]; then
        python3 scripts/check_format.py "$DIFF_BASE"
    fi
elif [ -n "${CI:-}" ]; then
    echo "ERROR: clang-format is required in CI" >&2
    exit 1
else
    echo "[SKIP] clang-format or git unavailable"
fi

echo "=== [5/8] Deterministic Python unit & mutation tests ==="
python3 -m py_compile malum-bmc/firmware/*.py malum-bmc/host/*.py
python3 -m unittest discover -s tests -v

echo "=== [6/8] Freestanding AArch64 EL2 micro-hypervisor build (-Werror, zero RWX) ==="
EL2_MAX_BYTES=11264
for target in pi5 qemu; do
    extra_defs=()
    if [ "$target" = "pi5" ]; then
        extra_defs=(-DTARGET_PI5 -DMALUM_ROSETTA_AIDR)
    fi
    aarch64-linux-gnu-gcc -ffreestanding -nostdlib -Os -Wall -Wextra -Werror \
        -mcpu=cortex-a76 -mgeneral-regs-only -mstrict-align -fno-pic -fno-pie -no-pie -fno-stack-protector \
        ${extra_defs[@]+"${extra_defs[@]}"} \
        -Wl,--build-id=none -Wl,--fatal-warnings -Wl,-T,boards/raspberry-pi-5/boot/malum_el2.ld \
        boards/raspberry-pi-5/boot/malum_el2.S boards/raspberry-pi-5/boot/malum_el2.c \
        -o "$TMP_WORK/malum_el2_${target}.elf"
    if aarch64-linux-gnu-readelf -lW "$TMP_WORK/malum_el2_${target}.elf" | grep -E 'LOAD.*RWE'; then
        echo "ERROR: EL2 ${target} ELF contains an RWX LOAD segment!" >&2
        exit 1
    fi
    aarch64-linux-gnu-objcopy -O binary \
        "$TMP_WORK/malum_el2_${target}.elf" "$TMP_WORK/malum_el2_${target}.bin"
    sz="$(wc -c < "$TMP_WORK/malum_el2_${target}.bin")"
    echo "[EL2-${target}] built ${sz} bytes (slot limit ${EL2_MAX_BYTES} bytes, zero RWX segments)"
    if [ "$sz" -gt "$EL2_MAX_BYTES" ]; then
        echo "ERROR: EL2 ${target} binary (${sz} B) exceeds slot limit (${EL2_MAX_BYTES} B)" >&2
        exit 1
    fi
done

echo "=== [7/8] The rules for boards, and a freestanding C++20 malum-kext cross-compile (-Werror, synthetic KPI) ==="
python3 scripts/check_boards.py ${DIFF_BASE:+--since "$DIFF_BASE"}
python3 core/kext/build_malum_kext.py \
    --compile-only \
    --synthetic-kpi \
    --build-dir "$TMP_WORK/kext"
# The Mac build links with core/kernel/elflink.py, which folds nothing: the slots must be big enough there too.
MALUM_TOOLS=clang python3 core/kext/build_malum_kext.py \
    --compile-only \
    --synthetic-kpi \
    --build-dir "$TMP_WORK/kext-clang"
if [ -e "$TMP_WORK/kext/pi5_kext_ro.bin" ] || [ -e "$TMP_WORK/kext/pi5_kext_rx.bin" ] || [ -e "$TMP_WORK/kext/pi5_kext_rx2.bin" ] || [ -e "$TMP_WORK/kext/pi5_kext_rw.bin" ] || [ -e "$TMP_WORK/kext/pi5_kext.elf" ]; then
    echo "ERROR: synthetic KPI build emitted deployable binary artifact!" >&2
    exit 1
fi
for board in boards/experimental/*/board.toml; do
    [ -e "$board" ] || continue
    board="$(basename "$(dirname "$board")")"
    python3 core/kext/build_malum_kext.py --board "$board" --experimental \
        --compile-only \
        --synthetic-kpi \
        --build-dir "$TMP_WORK/kext-$board"
done

echo "=== [8/8] Optional malum-air2v3d CMake + CTest (requires MESA_BUILD_DIR) ==="
if [ -n "${MESA_BUILD_DIR:-}" ] && [ -d "${MESA_BUILD_DIR}" ]; then
    BUILD_DIR="$TMP_WORK/air2v3d" bash drivers/v3d71/air2v3d/build_air2v3d.sh
else
    echo "[SKIP] MESA_BUILD_DIR not set; skipping malum-air2v3d LLVM/Mesa CTest"
fi

echo "=== Project Malum verification PASSED ==="
