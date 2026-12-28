#!/usr/bin/env python3
"""Make the Metal plug-in's release file: build it twice, compare, scan, pack, and pin it for malum-install.

    release_plugin.py OUT_DIR           on a Mac, needs what build_malum_metal.py needs
    release_plugin.py --scan BUNDLE     only look for private data in a bundle

The scan stops the release if the plug-in links a static library from Apple's SDK or tools (other than LLVM's
compiler-rt, which Apple builds from the open source) or if it holds this Mac's account, host name, serial number or
hardware UUID, a home directory, an e-mail address outside the notices, or text that Apple's own binaries carry.
"""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[2]
sys.path.insert(0, str(PROJECT / "boards/raspberry-pi-5/installer"))
import metal_plugin  # noqa: E402

BUNDLE = PROJECT / "build/malum-metal" / metal_plugin.NAME
LINK_MAP = PROJECT / "build/graphics/MalumV3DMetal/link.map"
PINS = PROJECT / "boards/raspberry-pi-5/installer/metal_plugin.py"
COMPILER_RT = re.compile(r"/lib/clang/[\w.]+/lib/darwin/libclang_rt\.osx\.a$")
PRIVATE = {
    "a home directory": rb"/Users/(?!Shared/)[^\0\n ]{1,120}|/home/[a-z][^\0\n ]{1,120}",
    "a temporary build directory": rb"/var/folders/[^\0\n ]{1,80}",
    "Apple's build paths or notes": rb"/AppleInternal[^\0\n]{0,80}|(?i:copyright[^\0\n]{0,30}apple)[^\0\n]{0,40}|"
                                    rb"@\(#\)(?:PROGRAM|PROJECT|VERSION)[^\0\n]{0,60}",
}
EMAIL = rb"[\w.+-]{2,}@[a-z0-9-]{2,}(?:\.[a-z0-9-]{2,})*\.(?:com|org|net|edu|de|io|uk|fr|me|dev)\b"


def this_mac() -> dict:
    """Words that name this Mac or its owner. Never printed."""
    words = {"the account name": os.environ.get("USER", "")}
    for label, cmd in (("the full name", ["/usr/bin/id", "-F"]), ("the host name", ["/bin/hostname", "-s"]),
                       ("the computer name", ["/usr/sbin/scutil", "--get", "ComputerName"])):
        words[label] = subprocess.run(cmd, capture_output=True, text=True).stdout.strip()
    ioreg = subprocess.run(["/usr/sbin/ioreg", "-rd1", "-c", "IOPlatformExpertDevice"], capture_output=True, text=True).stdout
    for key in ("IOPlatformSerialNumber", "IOPlatformUUID"):
        found = re.search(rf'"{key}" = "([^"]+)"', ioreg)
        words[key] = found.group(1) if found else ""
    return {k: v for k, v in words.items() if len(v) >= 4}


def scan(bundle: Path) -> list:
    problems = []
    for name in metal_plugin.FILES:
        data = (bundle / name).read_bytes()
        for what, pattern in PRIVATE.items():
            hits = set(re.findall(pattern, data))
            if hits:
                problems.append(f"{name}: {what}, {len(hits)} different, e.g. {min(hits)[:100]!r}")
        if not name.endswith("NOTICES.txt") and (hits := set(re.findall(EMAIL, data))):
            problems.append(f"{name}: e-mail addresses {sorted(hits)[:3]}")
        for what, word in this_mac().items() if sys.platform == "darwin" else ():
            if word.lower().encode() in data.lower():
                problems.append(f"{name}: {what} of this Mac")
    return problems


def linked(link_map: Path) -> tuple:
    """(problems, one line per static library or folder of objects) from the linker's map."""
    text = link_map.read_text(errors="replace")
    files = re.findall(r"^\[\s*\d+\] (.+)$", text[text.index("# Object files:"):text.index("# Sections:")], re.M)
    groups = {}
    for file in files:
        library = file[:file.rindex("(")] if file.endswith(")") and "(" in file else file
        groups[library] = groups.get(library, 0) + 1
    problems = []
    for library in groups:
        apple = re.search(r"/Library/Developer/|/Applications/Xcode|\.sdk/|^/usr/lib/|^/System/", library)
        if apple and not library.endswith((".tbd", ".dylib")) and not COMPILER_RT.search(library):
            problems.append(f"linked from Apple's SDK or tools: {library}")
    return problems, [f"{n:5}  {library}" for library, n in sorted(groups.items())]


def build() -> bytes:
    for old in (PROJECT / "build/graphics", BUNDLE.parent):
        shutil.rmtree(old, ignore_errors=True)
    log = PROJECT / "build/release-plugin.log"
    log.parent.mkdir(exist_ok=True)
    with log.open("wb") as out:
        if subprocess.run([sys.executable, HERE / "build_malum_metal.py"], stdout=out, stderr=subprocess.STDOUT).returncode:
            sys.exit(f"the build failed, see {log}")
    return metal_plugin.pack(BUNDLE)


def cdhashes() -> tuple:
    found = dict(line.split() for line in (BUNDLE.parent / "CDHASHES.txt").read_text().splitlines())
    return found["arm64"], found["arm64e"]


def pin(data: bytes, hashes: tuple) -> None:
    text = PINS.read_text()
    for pattern, value in ((r"^BYTES = .*$", f"BYTES = {len(data)}"),
                           (r"^SHA256 = .*$", f'SHA256 = "{hashlib.sha256(data).hexdigest()}"'),
                           (r"^CDHASHES = .*$", f'CDHASHES = ("{hashes[0]}", "{hashes[1]}")  # arm64, arm64e')):
        text, count = re.subn(pattern, value, text, flags=re.M)
        assert count == 1, pattern
    PINS.write_text(text)


def main() -> None:
    if len(sys.argv) == 3 and sys.argv[1] == "--scan":
        problems = scan(Path(sys.argv[2]))
        print("\n".join(problems) or "nothing found")
        sys.exit(bool(problems))
    if len(sys.argv) != 2 or sys.argv[1].startswith("-"):
        sys.exit(__doc__)
    if os.environ.get("MALUM_GRAPHICS_DIAGNOSTICS", "0") != "0":
        sys.exit("a release has no diagnostics; unset MALUM_GRAPHICS_DIAGNOSTICS")
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    print("building twice", flush=True)
    data = build()
    if build() != data:
        sys.exit("two builds gave different bytes")
    problems, libraries = linked(LINK_MAP)
    problems += scan(BUNDLE)
    print("linked objects:\n" + "\n".join(libraries))
    if problems:
        sys.exit("NOT RELEASED:\n" + "\n".join(problems))
    target = out / metal_plugin.URL.rsplit("/", 1)[1]
    target.write_bytes(data)
    pin(data, cdhashes())
    print(f"{target}: {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}\npinned in {PINS}; commit that file")


if __name__ == "__main__":
    main()
