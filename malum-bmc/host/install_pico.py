#!/usr/bin/env python3
"""Precompile malum-bmc firmware with mpy-cross (-march=armv6m) and install A/B layout over USB."""

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_FW_DIR = Path(__file__).resolve().parents[1] / "firmware"

# boot_loader.py is installed once as /main.py and never replaced by updates.
# config.py stays plain .py so bench settings can be inspected or adjusted.
PLAIN_SLOT_FILES = ("config.py",)
COMPILED_SLOT_MODULES = (
    "textfilter.py",
    "power_state.py",
    "link_rx.py",
    "blackbox.py",
    "expansion.py",
    "trace_capture.py",
    "wifi_web.py",
    "updater.py",
    "main.py",
)

INITIAL_BOOT_STATE = {
    "active": "slot_a",
    "pending": None,
    "fallback": "slot_b",
    "boot_attempts": 0,
    "confirmed": True,
}


def find_mpy_cross():
    """Return command prefix to run mpy-cross, or raise RuntimeError if unavailable."""
    exe = shutil.which("mpy-cross")
    if exe:
        return [exe]
    try:
        import mpy_cross  # noqa: F401
        return [sys.executable, "-m", "mpy_cross"]
    except ImportError:
        pass
    raise RuntimeError("mpy-cross not found (install with: pip install mpy-cross)")


def compile_module(src_path, dst_path, arch="armv6m", mpy_cmd=None):
    """Compile one .py module into a .mpy file for RP2040 (armv6m)."""
    cmd = list(mpy_cmd or find_mpy_cross())
    if arch:
        cmd.append(f"-march={arch}")
    cmd.extend(["-o", str(dst_path), str(src_path)])
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"mpy-cross failed on {src_path.name}: {proc.stderr.strip() or proc.stdout.strip()}")
    return dst_path.stat().st_size


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def build_firmware_bundle(fw_dir=None, out_dir=None, compile_mpy=True, arch="armv6m"):
    """Build A/B slot bundle: returns manifest with file paths, sizes, and SHA-256 hashes."""
    fw_path = Path(fw_dir) if fw_dir else DEFAULT_FW_DIR
    out_path = Path(out_dir) if out_dir else Path(tempfile.mkdtemp(prefix="malum_bmc_build_"))
    slot_out = out_path / "slot"
    slot_out.mkdir(parents=True, exist_ok=True)

    loader_src = fw_path / "boot_loader.py"
    if not loader_src.is_file():
        raise FileNotFoundError(f"Missing boot_loader.py in {fw_path}")
    loader_dst = out_path / "main.py"
    shutil.copy2(loader_src, loader_dst)

    mpy_cmd = find_mpy_cross() if compile_mpy else None
    slot_files = {}
    py_total = 0
    out_total = 0

    for name in PLAIN_SLOT_FILES:
        src = fw_path / name
        if not src.is_file():
            raise FileNotFoundError(f"Missing {name} in {fw_path}")
        dst = slot_out / name
        shutil.copy2(src, dst)
        raw = dst.read_bytes()
        py_total += len(raw)
        out_total += len(raw)
        slot_files[name] = {
            "path": str(dst),
            "bytes": len(raw),
            "src_bytes": len(raw),
            "sha256": sha256_bytes(raw),
            "compiled": False,
        }

    for name in COMPILED_SLOT_MODULES:
        src = fw_path / name
        if not src.is_file():
            raise FileNotFoundError(f"Missing {name} in {fw_path}")
        src_size = src.stat().st_size
        py_total += src_size
        if compile_mpy:
            out_name = src.stem + ".mpy"
            dst = slot_out / out_name
            compile_module(src, dst, arch=arch, mpy_cmd=mpy_cmd)
        else:
            out_name = name
            dst = slot_out / out_name
            shutil.copy2(src, dst)
        raw = dst.read_bytes()
        out_total += len(raw)
        slot_files[out_name] = {
            "path": str(dst),
            "bytes": len(raw),
            "src_bytes": src_size,
            "sha256": sha256_bytes(raw),
            "compiled": bool(compile_mpy),
        }

    return {
        "ok": True,
        "fw_dir": str(fw_path),
        "out_dir": str(out_path),
        "loader_path": str(loader_dst),
        "loader_bytes": loader_dst.stat().st_size,
        "slot_files": slot_files,
        "py_total_bytes": py_total,
        "bundle_total_bytes": out_total,
        "compiled": bool(compile_mpy),
        "arch": arch if compile_mpy else None,
    }


def _mpremote(port, *args):
    cmd = [sys.executable, "-m", "mpremote", "connect", port, *args]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"mpremote {' '.join(args)} failed: {proc.stderr.strip() or proc.stdout.strip()}")
    return proc.stdout


def _mkdir(port, name):
    try:
        _mpremote(port, "fs", "mkdir", f":{name}")
    except RuntimeError as exc:
        if "exist" not in str(exc).lower():
            raise


def install_to_pico(port, bundle, slot="slot_a", install_loader=True, reset=True, fallback_dir=None):
    """Install slot bundle and permanent boot loader (/main.py) to Pico over USB via mpremote.

    The boot loader goes last: until then a pulled cable leaves the program that was there before.
    fallback_dir: a program (its .py files) for the other slot, used when the new one keeps crashing."""
    other = "slot_b" if slot == "slot_a" else "slot_a"
    _mkdir(port, slot)
    _mkdir(port, other)
    if fallback_dir:
        files = sorted(str(f) for f in Path(fallback_dir).glob("*.py"))
        _mpremote(port, "fs", "cp", *files, f":{other}/")
    _mpremote(port, "fs", "cp", *[i["path"] for i in bundle["slot_files"].values()], f":{slot}/")
    state = dict(INITIAL_BOOT_STATE)
    state["active"] = slot
    state["fallback"] = "slot_b" if slot == "slot_a" else "slot_a"
    state_tmp = Path(bundle["out_dir"]) / "boot_state.json"
    state_tmp.write_text(json.dumps(state), encoding="utf-8")
    _mpremote(port, "fs", "cp", str(state_tmp), ":boot_state.json")
    if install_loader:
        _mpremote(port, "fs", "cp", bundle["loader_path"], ":main.py")
    if reset:
        _mpremote(port, "reset")
    return {"ok": True, "port": port, "slot": slot, "files": list(bundle["slot_files"].keys())}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port", help="Pico USB serial port (e.g. COM6 or /dev/ttyACM0)")
    p.add_argument("--fw-dir", default=str(DEFAULT_FW_DIR))
    p.add_argument("--build-dir", help="Optional directory to keep compiled .mpy bundle")
    p.add_argument("--slot", choices=["slot_a", "slot_b"], default="slot_a")
    p.add_argument("--fallback-dir", help="Program for the other slot, used when the new one keeps crashing")
    p.add_argument("--no-compile", action="store_true", help="Skip mpy-cross and stage .py files")
    p.add_argument("--dry-run", action="store_true", help="Build bundle only; do not touch serial port")
    p.add_argument("--no-reset", action="store_true", help="Do not reset Pico after copying")
    args = p.parse_args()

    bundle = build_firmware_bundle(args.fw_dir, args.build_dir, compile_mpy=not args.no_compile)
    if args.dry_run:
        print(json.dumps(bundle, indent=2))
        return
    if not args.port:
        print(json.dumps({"ok": False, "error": "specify --port or --dry-run"}), file=sys.stderr)
        sys.exit(2)
    res = install_to_pico(args.port, bundle, slot=args.slot, reset=not args.no_reset,
                          fallback_dir=args.fallback_dir)
    print(json.dumps({"ok": True, "install": res, "bundle": bundle}, indent=2))


if __name__ == "__main__":
    main()
