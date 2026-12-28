#!/usr/bin/env python3
"""Build kernel_2712.img from this checkout and Apple's 26B131 IPSW, in one go.

Runs extract_ipsw.py, malum_xlate.py, inject_el1_shim.py, build_malum_kext.py and malum_pack.py one after the other
in OUT/work and puts the kernel, the armstub and its notices into OUT. malum-install does this on a Mac, where the
Xcode command line tools are enough; on Linux it uses the toolchain core/kernel/README.md lists.

    python3 boards/raspberry-pi-5/boot/build_kernel.py UniversalMac_27.2.1_26B131_Restore.ipsw --out-dir OUT
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE))

import build_armstub  # noqa: E402

KERNEL = "kernel_2712.img"
RESULT = "kernel.json"
# malum_sdhci_rw: without it a microSD card is read-only. fips_mode=4: the installer replaces cc_fips_test, so skip
# corecrypto's self-test and let the shim rewrite its pages.
DEFAULT_BOOT_ARGS = "malum_pi5=1 malum_sdhci_rw=1 fips_mode=4"


def merged_boot_args(extra: str | None) -> str:
    """The defaults plus the words of extra; a word replaces the default with the same name."""
    words = (extra or "").split()
    names = {w.split("=")[0] for w in words}
    return " ".join([w for w in DEFAULT_BOOT_ARGS.split() if w.split("=")[0] not in names] + words)
SOURCES = ("core", "drivers", "boards/raspberry-pi-5")
NOT_KERNEL = ("boards/raspberry-pi-5/config", "boards/raspberry-pi-5/types", "drivers/v3d71/metal", "drivers/v3d71/air2v3d")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def identity(console: str, boot_args: str, cdhashes: list, mem_gb: int | None = None) -> str:
    """One SHA-256 over everything of ours that goes into the kernel: sources, compiler and options."""
    h = hashlib.sha256()
    for top in SOURCES:
        for path in sorted(p for p in (ROOT / top).rglob("*") if p.is_file() and "__pycache__" not in p.parts):
            name = path.relative_to(ROOT).as_posix()
            if not name.startswith(NOT_KERNEL):
                h.update(f"{name}\0{sha256_file(path)}\n".encode())
    try:
        compiler = subprocess.run(["clang", "--version"], capture_output=True, text=True).stdout
    except OSError:
        compiler = ""
    h.update(json.dumps([compiler, os.environ.get("MALUM_TOOLS"), console, boot_args, sorted(cdhashes), mem_gb]).encode())
    return h.hexdigest()


def finished(out: Path, ident: str) -> dict | None:
    """The result of an earlier build in out, if it was made from the same things and is still intact."""
    try:
        result = json.loads((out / RESULT).read_text())
        if result["identity"] == ident and all(sha256_file(out / n) == d for n, d in result["files"].items()):
            return result
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        pass
    return None


def say(text: str) -> None:
    print(f"[KERNEL] {text}", flush=True)


def build(ipsw: Path, out: Path, console: str, boot_args: str, cdhashes: list, mem_gb: int | None = None) -> dict:
    ident, started = identity(console, boot_args, cdhashes, mem_gb), time.monotonic()
    if out.exists():
        shutil.rmtree(out)
    work = out / "work"
    apple = work / "apple"
    apple.mkdir(parents=True)
    env = {**os.environ, "MALUM_WORK_DIR": str(work), "MALUM_DOWNLOADS_DIR": str(apple), "MALUM_ROOTFS_DIR": str(apple),
           "MALUM_BUILD_DIR": str(work / "kext"), "MALUM_KC_REF": str(work / "vma2_arm64.img"),
           "MALUM_KC_IN": str(work / "vma2_arm64_e.img"), "PYTHONDONTWRITEBYTECODE": "1"}

    def step(text: str, script: Path, *options: str) -> None:
        say(text)
        if subprocess.run([sys.executable, str(script), *options], env=env).returncode:
            raise SystemExit(f"{script.name} failed")

    step("Reading the kernelcache, DeviceTree and trust caches from the IPSW", ROOT / "core/kernel/extract_ipsw.py", str(ipsw))
    step("Translating the kernelcache", ROOT / "core/kernel/malum_xlate.py")
    step("Adding the EL1 shim", ROOT / "core/kernel/inject_el1_shim.py")
    step("Building the drivers", ROOT / "core/kext/build_malum_kext.py")
    trust = ",".join(str(p) for p in sorted(apple.glob("*.trustcache")))
    step("Packing the image", HERE / "malum_pack.py", "--trustcaches", trust, "--console", console,
         *(["--mem-gb", str(mem_gb)] if mem_gb else []), "--extra-args", boot_args,
         "--extra-cdhashes", ",".join(cdhashes), "--out", str(out / KERNEL))
    build_armstub.write_prebuilt(out)
    shutil.rmtree(work)
    result = {"identity": ident, "files": {n: sha256_file(out / n)
                                           for n in (KERNEL, build_armstub.STUB, build_armstub.NOTICES)}}
    (out / RESULT).write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")
    say(f"Built {out / KERNEL} in {time.monotonic() - started:.0f} s")
    return result


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("ipsw", type=Path)
    ap.add_argument("--out-dir", type=Path, default=Path("build/kernel"))
    ap.add_argument("--console", choices=("rp1", "debug"), default="rp1")
    ap.add_argument("--boot-args", default=DEFAULT_BOOT_ARGS)
    ap.add_argument("--mem-gb", type=int, choices=(3, 7, 15), help="a fixed size instead of the one found at boot")
    ap.add_argument("--cdhashes", default="", help="comma-separated CDHashes to trust, e.g. the Metal plug-in's")
    args = ap.parse_args()
    if not args.ipsw.is_file():
        raise SystemExit(f"no IPSW at {args.ipsw}")
    build(args.ipsw.resolve(), args.out_dir.resolve(), args.console, args.boot_args,
          [h for h in args.cdhashes.split(",") if h], args.mem_gb)


if __name__ == "__main__":
    main()
