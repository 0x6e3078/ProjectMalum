"""Notices travel with the signed Metal plug-in in manual and installer builds."""
from pathlib import Path

PROJECT = Path(__file__).resolve().parents[3]
RESOURCE = Path("Contents/Resources/THIRD_PARTY_NOTICES.txt")
# The Raspberry Pi 5's bundle: the Mesa notices name the files of its V3D build.
SECTIONS = (
    ("pectin", "licenses/pectin.txt"),
    ("Project Malum", "LICENSE"),
    ("LLVM and compiler-rt", "licenses/llvm.txt"),
    ("Mesa", "licenses/mesa.txt"),
    ("Mesa build dependencies", "licenses/mesa-runtime.txt"),
    ("Broadcom brcmfmac (Wi-Fi driver)", "licenses/broadcom-isc.txt"),
    ("OpenBSD bcm2711_pcie (PCIe start-up)", "licenses/openbsd-pcie.txt"),
    ("edk2-platforms (PCIe start-up)", "licenses/edk2-pcie.txt"),
    ("Raspberry Pi 5 3D model", "licenses/raspberry-pi.txt"),
)


def runtime_notices(project=PROJECT, sections=SECTIONS):
    blocks = []
    for title, name in sections:
        path = project / name
        notice = path.read_bytes()
        if not notice.strip():
            raise ValueError(f"Empty license notice at {path}")
        blocks.append(title.encode() + b"\n\n" + notice)
    return b"\n\n".join(blocks)


def verify_notices(bundle):
    path = bundle / RESOURCE
    if not path.is_file() or path.read_bytes() != runtime_notices():
        raise ValueError(f"Missing or outdated notices in {bundle.name}. Rebuild the runtime.")
