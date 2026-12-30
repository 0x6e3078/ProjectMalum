import re
import subprocess
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "drivers/v3d71/metal"))
from notices import PROJECT, RESOURCE, runtime_notices, verify_notices  # noqa: E402

import source_tree

try:
    import tomllib
except ModuleNotFoundError:  # Python 3.10
    tomllib = None

NOTICES = PROJECT / "THIRD_PARTY_NOTICES.md"
REUSE = PROJECT / "REUSE.toml"
KNOWN_LICENSES = {
    "MIT", "APSL-1.1", "APSL-2.0", "GPL-2.0-only", "GPL-2.0-or-later", "BSD-2-Clause-Patent", "BSD-3-Clause",
    "ISC",
}
# Trees whose text quotes other projects' paths (exported upstream patches, archived logs).
QUOTING_TREES = ("patches/", "arm64/docs/", "docs/archive/", "licenses/")


def tracked_files():
    try:
        out = subprocess.run(["git", "ls-files", "-z"], cwd=PROJECT, capture_output=True, check=True).stdout
        files = [p for p in out.decode("utf-8", "surrogateescape").split("\0") if p]
        if files:
            return files
    except (OSError, subprocess.CalledProcessError):
        pass
    return sorted(p.relative_to(PROJECT).as_posix() for p in PROJECT.rglob("*")
                  if p.is_file() and ".git" not in p.parts)


def reuse_pattern(pattern):
    """REUSE.toml glob: '*' stays within a directory, '**' crosses directories."""
    out, i = [], 0
    while i < len(pattern):
        if pattern.startswith("**/", i):
            out.append("(?:.*/)?")
            i += 3
        elif pattern.startswith("**", i):
            out.append(".*")
            i += 2
        elif pattern[i] == "*":
            out.append("[^/]*")
            i += 1
        else:
            out.append(re.escape(pattern[i]))
            i += 1
    return re.compile("".join(out) + r"\Z")


def reuse_annotations():
    data = tomllib.loads(REUSE.read_text(encoding="utf-8"))
    annotations = []
    for table in data["annotations"]:
        paths = table["path"] if isinstance(table["path"], list) else [table["path"]]
        annotations.append((paths, table))
    return data, annotations


def reuse_license(rel, annotations):
    """The license REUSE.toml gives a file: the last matching table wins."""
    found = None
    for paths, table in annotations:
        if any(reuse_pattern(p).match(rel) for p in paths):
            found = table["SPDX-License-Identifier"]
    return found


class NoticeTests(unittest.TestCase):
    def test_includes_every_notice(self):
        data = runtime_notices()
        for path in [PROJECT / "LICENSE", *(PROJECT / "licenses").glob("*.txt")]:
            with self.subTest(path=path):
                self.assertIn(path.read_bytes(), data)
        self.assertIn(b"LLVM and compiler-rt", data)
        self.assertIn(b"Mesa build dependencies", data)

    def test_rejects_missing_or_stale_resource(self):
        with TemporaryDirectory() as directory:
            bundle = Path(directory)
            path = bundle / RESOURCE
            with self.assertRaises(ValueError):
                verify_notices(bundle)
            path.parent.mkdir(parents=True)
            path.write_bytes((PROJECT / "LICENSE").read_bytes())
            with self.assertRaises(ValueError):
                verify_notices(bundle)
            path.write_bytes(runtime_notices())
            verify_notices(bundle)


class ProvenanceNoticeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.notices = NOTICES.read_text(encoding="utf-8")
        cls.tracked = tracked_files()

    def requireToml(self):
        if tomllib is None:
            self.skipTest("tomllib needs Python 3.11+")

    def test_reuse_toml_is_valid_and_names_existing_files(self):
        self.requireToml()
        data, annotations = reuse_annotations()
        self.assertEqual(data["version"], 1)
        for paths, table in annotations:
            with self.subTest(paths=paths):
                self.assertEqual(table.get("precedence"), "override")
                self.assertTrue(table.get("SPDX-FileCopyrightText"))
                ids = re.split(r"\s+(?:AND|OR|WITH)\s+", table["SPDX-License-Identifier"].strip("() "))
                for spdx in ids:
                    self.assertTrue(spdx in KNOWN_LICENSES or spdx.startswith("LicenseRef-"), spdx)
                for pattern in paths:
                    rx = reuse_pattern(pattern)
                    self.assertTrue(any(rx.match(rel) for rel in self.tracked), f"{pattern} matches no file")

    def test_every_tracked_patch_has_a_license(self):
        self.requireToml()
        _, annotations = reuse_annotations()
        for rel in self.tracked:
            if rel.endswith((".patch", ".diff")):
                with self.subTest(rel=rel):
                    self.assertIsNotNone(reuse_license(rel, annotations), f"{rel} missing from REUSE.toml")

    def test_reuse_keeps_upstream_licenses(self):
        self.requireToml()
        _, annotations = reuse_annotations()
        expected = {
            "arm64/docs/qemu-pi5-core.patch": "GPL-2.0-or-later",
            "arm64/docs/qemu-pi5-ramfb.patch": "GPL-2.0-only",
            "arm64/docs/hfsprogs-host-source.patch": "APSL-2.0",
            "patches/ravynos-macos-bringup-xnu.patch": "APSL-1.1",
            "patches/monterey-mac-v80-initial.patch": "APSL-2.0",
            "patches/efiloader-vmware.patch": "BSD-2-Clause-Patent",
            "boards/raspberry-pi-5/boot/rpi5/syscnt.patch": "BSD-3-Clause",
            "tools/prepare-mac-v80-backport.py": "APSL-2.0",
            "drivers/bcm2712/pcie_bringup_bcm2712.cpp": "ISC",
        }
        for rel, spdx in expected.items():
            with self.subTest(rel=rel):
                self.assertIn(rel, self.tracked)
                self.assertIn(spdx, reuse_license(rel, annotations) or "")

    def test_notices_list_every_reuse_license(self):
        self.requireToml()
        _, annotations = reuse_annotations()
        for _, table in annotations:
            with self.subTest(spdx=table["SPDX-License-Identifier"]):
                self.assertIn(f"`{table['SPDX-License-Identifier']}`", self.notices)

    def test_notice_links_resolve(self):
        for target in re.findall(r"\]\(([^)#\s]+)\)", self.notices):
            if not re.match(r"[a-z]+://", target):
                with self.subTest(target=target):
                    self.assertTrue((PROJECT / target).exists(), target)

    def test_no_source_cites_a_missing_license_file(self):
        cite = re.compile(r"(?<![\w./-])licenses/([\w.-]+\.txt)")
        for rel in self.tracked:
            if rel.startswith(QUOTING_TREES):
                continue
            path = PROJECT / rel
            if not path.is_file() or path.stat().st_size > 4 << 20:
                continue
            raw = path.read_bytes()
            if b"\0" in raw[:4096]:
                continue
            for name in cite.findall(raw.decode("utf-8", "replace")):
                with self.subTest(rel=rel, name=name):
                    self.assertTrue((PROJECT / "licenses" / name).is_file(), f"{rel} cites licenses/{name}")

    def test_legacy_apsl_generator_is_marked(self):
        path = PROJECT / "tools/prepare-mac-v80-backport.py"
        self.assertEqual(path.read_text(encoding="utf-8").splitlines()[0], "# SPDX-License-Identifier: APSL-2.0")
        self.assertIn("`tools/prepare-mac-v80-backport.py`", self.notices)

    def test_generated_air_headers_are_documented(self):
        headers = sorted((PROJECT / "drivers/v3d71/air2v3d/runtime").glob("mfcs_*_air.h"))
        self.assertEqual(len(headers), 10)
        for header in headers:
            with self.subTest(header=header.name):
                head = "\n".join(header.read_text(encoding="utf-8").splitlines()[:2])
                m = re.search(r"generated by tests/graphics/mfcs/mip_air_gen\.m from (\S+\.metal);", head)
                self.assertIsNotNone(m, head)
                self.assertTrue((header.parent / m.group(1)).is_file())
                self.assertIn(f"`{header.name}`", self.notices)
                self.assertRegex(self.notices, rf"build/mip_air_gen drivers/v3d71/air2v3d/runtime/{re.escape(m.group(1))} "
                                               rf"drivers/v3d71/air2v3d/runtime/{re.escape(header.name)}")

    def test_darwintv_pin_matches_fetch_script(self):
        script = (PROJECT / "drivers/v3d71/metal/air/build_air_host.sh").read_text(encoding="utf-8")
        pin = re.search(r"^DTV_COMMIT=([0-9a-f]{40})$", script, re.M)
        self.assertIsNotNone(pin)
        self.assertIn(pin.group(1), self.notices)
        self.assertIn("HakiOS contributors", self.notices)

    def test_radio_firmware_is_documented_and_not_tracked(self):
        pack = "".join((source_tree.XLATE / n).read_text(encoding="utf-8")
                       for n in ("malum_pack.py", "radio_firmware.py"))
        for needle in ("--wifi-firmware-dir", "--bt-hcd", "brcmfmac43455-sdio", "BCM4345C0.hcd"):
            with self.subTest(needle=needle):
                self.assertIn(needle, pack)
                self.assertIn(needle, self.notices)
        for rel in self.tracked:
            name = rel.rsplit("/", 1)[-1].lower()
            if name.endswith(".md"):
                continue
            with self.subTest(rel=rel):
                self.assertFalse(name.endswith((".hcd", ".clm_blob")) or name.startswith(("brcmfmac", "cyfmac")),
                                 f"{rel} looks like redistributed radio firmware")

    def test_raspberry_pi_icon_is_documented(self):
        self.requireToml()
        _, annotations = reuse_annotations()
        rel = "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi5.icns"
        self.assertEqual(reuse_license(rel, annotations), "MIT")
        self.assertIn(rel, self.notices)
        self.assertIn("licenses/raspberry-pi.txt", self.notices)
        self.assertIn("Raspberry Pi is a trademark of Raspberry Pi Ltd.", self.notices)

    def test_pcie_edk2_offsets_are_named(self):
        for needle in ("drivers/rp1/rp1_msi.hpp", "drivers/bcm2712/malum_platform.hpp"):
            with self.subTest(needle=needle):
                self.assertIn(needle, self.notices)
