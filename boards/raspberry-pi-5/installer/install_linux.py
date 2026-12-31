"""malum-install on a Linux computer without a base image: what is different from the build on a Mac.

A Mac unpacks the whole IPSW, builds an image and writes it. Here only the needed parts are downloaded, and
linux_build.py writes them straight to the drive or image file. That needs no Mac, half the download and hardly any
free space. It works on every Linux computer, the Pi itself included; only the drive Linux runs from can't be used.
"""
from __future__ import annotations

import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401 - install.sh runs this file by itself

import aea
import build_armstub
import build_kernel
import clang_tools
import inject_el1_shim
import install_drive
import install_events as events
import install_media as media
import ipsw_stream
import lzfse_decoder
import metal_plugin
from install_events import InstallError

SPACE_CACHE = 1.5e9  # the start files, the kernel's work files and the plug-in
SPACE_IMAGE = 20e9  # what an image file takes up; the rest of it is holes
CODE_FILES = ("linux_build.py", "ipsw_stream.py", "aea.py", "apfs_files.py", "apfs_read.py", "apfs_space.py",
              "apfs_tree.py", "apfs_write.py")
PACKAGES = {"clang": "clang", "lzfse": "liblzfse1", "openssl": "openssl", "lsblk": "util-linux"}  # Debian's names
PARTS = "macos-parts.ipsw"


def missing_tools(drive: bool = True) -> list:
    """What this computer still needs, as keys of PACKAGES."""
    found = [t for t in ("clang", "clang++") if not shutil.which(t)][:1]
    try:
        lzfse_decoder.LzfseDecoder()
    except (OSError, RuntimeError):
        found.append("lzfse")
    if not shutil.which("openssl") or not aea.available():
        found.append("openssl")
    if drive and not shutil.which("lsblk"):
        found.append("lsblk")
    return ["clang" if t == "clang++" else t for t in found]


def install_hint(missing: list) -> str:
    names = " ".join(PACKAGES[t] for t in missing)
    if shutil.which("apt-get"):
        return f"sudo apt install {names}"
    return f"install these with your package manager (Debian's names: {names})"


def probe_clang(compiler: str = "clang") -> str | None:
    """Assemble core/kernel/fcma_fp.S with the shim flags; return a plain error message on failure, or None."""
    src = malum_paths.find("fcma_fp.S")
    flags = [flag for flag in inject_el1_shim.SHIM_CFLAGS if flag != "-mgeneral-regs-only"]
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / "fcma_fp.S.o"
        try:
            made = subprocess.run([compiler, clang_tools.TARGET, *flags, "-c", str(src), "-o", str(obj)],
                                  capture_output=True, text=True, errors="replace", timeout=30)
        except (OSError, subprocess.SubprocessError) as error:
            return f"{compiler} could not be run to assemble {src.name}: {error}"
    if made.returncode == 0:
        return None
    ver = ""
    try:
        out = subprocess.run([compiler, "--version"], capture_output=True, text=True, errors="replace", timeout=10)
        ver = (out.stdout.splitlines() or [""])[0].strip()
    except (OSError, subprocess.SubprocessError):
        pass
    detail = next((line.strip() for line in (made.stderr or made.stdout).splitlines() if line.strip()),
                  f"exit {made.returncode}")
    who = f"{compiler} ({ver})" if ver else compiler
    return (f"{who} cannot assemble {src.name} for {clang_tools.TARGET} ({detail}). "
            "A newer clang is needed (see docs/INSTALL.md: Debian 13 / Raspberry Pi OS based on Debian 13, "
            "Ubuntu 24.04+, Fedora 43+, or Arch; Debian 12's default clang is older)")


def check_host() -> None:
    if platform.system() != "Linux":
        raise InstallError(f"{platform.system()} isn't supported; use Linux or macOS", events.PREFLIGHT)
    if os.geteuid() == 0:
        raise InstallError("run as your own user; the installer asks for sudo when it needs it", events.PREFLIGHT)
    missing = missing_tools()
    if missing:
        raise InstallError(f"missing: {', '.join(missing)}", events.PREFLIGHT, install_hint(missing))
    bad = probe_clang()
    if bad:
        raise InstallError(bad, events.PREFLIGHT, "install a newer clang")


def describe(args, p) -> list:
    """(step, text) pairs for the plan, up to the finished drive or file."""
    where = p.drive.label if p.drive else p.image
    source = f"from {args.ipsw}" if args.ipsw else f"with range requests from {media.IPSW_URL}"
    return [
        ("parts", f"Parts: read the kernelcache, DeviceTree and trust caches {source} and check them against the "
                  "IPSW's BuildManifest, whose own SHA-256 is pinned"),
        *([("kernel", f"Kernel: translate the kernelcache, build the shim and drivers from this checkout with clang, "
                      f"pack {build_kernel.KERNEL} (console {args.console}, boot-args \"{args.boot_args}\")")]
          if args.build_kernel else []),
        *([("metal", f"Metal: fetch {metal_plugin.URL} into {args.cache / 'metal'} and check its SHA-256")]
          if p.fetch_plugin else []),
        ("boot", f"BOOT: stage the kernel, {build_armstub.STUB}, notices, config.txt from {args.config}, "
                 f"{len(media.DTBS)} pinned device trees and the radio firmware"),
        ("account", "Account: " + (f"{args.account}{' with automatic login' if args.auto_login else ''}"
                                   if args.account else "none") + "; SSH: " +
         (" and ".join(x for x in (f"key for {args.account}" if args.ssh_key else "",
                                   "key for root" if args.root_ssh_key else "") if x) or "off")),
        ("macos", f"macOS: {'erase ' if p.drive else 'make '}{where}; take {', '.join(n for n, _ in media.IMAGES.values())} "
                  f"{source}, decrypt them on the way to it, read them back and check their pinned digests "
                  f"({'nothing' if args.ipsw else f'{ipsw_stream.TOTAL / 1e9:.1f} GB'} to download)"),
        ("volumes", "Volumes: make System, Data, Preboot and VM around the images, the iSC container, BOOT with "
                    "cmdline.txt root=PARTUUID=<APFS partition>; write the partition table last and read it back"),
    ]


def fetch_parts(args, rep) -> Path:
    """The small IPSW build_kernel.py reads."""
    out = args.cache / "ipsw" / PARTS
    if out.is_file() and ipsw_stream.has_boot_parts(out):
        rep.skipped("parts", f"The start parts of macOS are already in {out}")
        return out
    rep.start("parts", "Getting the start parts of macOS")
    with ipsw_stream.Ipsw(Path(args.ipsw).expanduser() if args.ipsw else None) as ipsw:
        ipsw_stream.boot_parts(ipsw, out)
    rep.done("parts", f"Kernelcache, DeviceTree and trust caches verified: {out}")
    return out


def write_spec(args, p, work: Path, private: Path | None, receipt: dict, image: Path, protect: list,
               public_key) -> Path:
    """The orders for linux_build.py, as a file. The private folder's files are gone after the run."""
    target = {"drive": {"name": p.drive.name, "size": p.drive.size, "fingerprint": p.drive.fingerprint}} if p.drive \
        else {"out": str(image)}
    options = {"account": str(private / "account.plist") if private else None,
               "kcpassword": str(private / "kcpassword") if private and args.auto_login else None,
               "user_ssh_key": public_key(args.ssh_key) if args.ssh_key else None,
               "root_ssh_key": public_key(args.root_ssh_key) if args.root_ssh_key else None,
               "metal_bundle": str(args.metal_bundle) if args.metal_bundle else None,
               "hostname": args.hostname, "timezone": args.timezone, "ip": args.ip,
               "ntp_server": args.ntp_server, "no_ntp": args.no_ntp}
    spec = {**target, "size": p.size, "resume": str(resume_file(args, p)), "boot_dir": str(work / "boot"),
            "ipsw": str(Path(args.ipsw).expanduser().resolve()) if args.ipsw else None, "receipt": receipt,
            "protect": [str(x) for x in protect], "options": options}
    path = work / "linux-build.json"
    path.write_text(json.dumps(spec))
    return path


def resume_file(args, p) -> Path:
    return args.cache / "work" / f"{p.drive.name if p.drive else p.image.name}.resume"


def tools_check() -> tuple:
    """(status, message) for doctor."""
    missing = missing_tools(install_drive.host() == "linux")
    if missing:
        return "fail", f"missing {', '.join(missing)}: {install_hint(missing)}"
    bad = probe_clang()
    if bad:
        return "fail", bad
    return "ok", "clang, openssl, liblzfse and lsblk present"


if __name__ == "__main__":  # for install.sh: the packages to install
    print(" ".join(PACKAGES[tool] for tool in missing_tools()))
