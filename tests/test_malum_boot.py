#!/usr/bin/env python3
"""Host tests for tools/boot/malum-boot and tools/boot/setup.sh in an isolated sandbox.

Ported and adapted from Pectin (github.com/Cosmo/pectin, 8e19239) by Cosmo; used with permission.
Runs on Linux without macOS tools or sudo by stubbing plutil, diskutil, ioreg, visudo, stat, and ls.
"""
from __future__ import annotations

import plistlib
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1] / "tools/boot"
PART = "11111111-1111-1111-1111-111111111111"
FAT = "22222222-2222-2222-2222-222222222222"
ROOT_UUID = "33333333-3333-3333-3333-333333333333"

PLUTIL_SHIM = f"""#!{sys.executable}
import plistlib, sys

args = sys.argv[1:]
if len(args) < 6 or args[0] != "-extract" or args[2] != "raw" or args[3] != "-expect" or args[5] != "-":
    sys.exit(2)
keypath, expect = args[1], args[4]
data = plistlib.loads(sys.stdin.buffer.read())
cur = data
for part in keypath.split("."):
    if isinstance(cur, list):
        cur = cur[int(part)]
    elif isinstance(cur, dict) and part in cur:
        cur = cur[part]
    else:
        sys.exit(1)
if expect == "array":
    if not isinstance(cur, list):
        sys.exit(1)
    print(len(cur))
elif expect == "bool":
    if not isinstance(cur, bool):
        sys.exit(1)
    print("true" if cur else "false")
elif expect == "integer":
    if isinstance(cur, bool) or not isinstance(cur, int):
        sys.exit(1)
    print(cur)
elif expect == "string":
    if not isinstance(cur, str):
        sys.exit(1)
    print(cur)
else:
    sys.exit(2)
"""


class TestMalumBoot(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.cli = self.base / "usr/local/bin/malum-boot"
        self.helper = self.base / "usr/local/libexec/malum-boot"
        self.rule = self.base / "private/etc/sudoers.d/malum-boot"
        for path in (self.cli, self.helper, self.rule):
            path.parent.mkdir(parents=True, exist_ok=True)
        for d in (
            self.base / "private",
            self.base / "private/etc",
            self.base / "private/etc/sudoers.d",
            self.base / "usr",
            self.base / "usr/local",
            self.base / "usr/local/bin",
            self.base / "usr/local/libexec",
        ):
            d.chmod(0o755)

        commands = ("plutil", "diskutil", "ioreg", "sudo", "sync", "visudo", "id", "stat", "install", "ls")
        for name in ("malum-boot", "setup.sh"):
            src = (SOURCE / name).read_text()
            src = re.sub(r"/usr/local\b|/private\b", lambda m: str(self.base) + m[0], src)
            src = src.replace(" /usr ", f" {self.base}/usr ")
            for cmd in commands:
                src = re.sub(r"/(?:usr/)?s?bin/" + cmd + r"\b", str(self.base / cmd), src)
            src = src.replace("EUID", "TEST_UID")
            self.executable(name, src)

        self.executable("plutil", PLUTIL_SHIM)
        self.executable("ioreg", 'cat "$LAB/registry"')
        self.executable("sync", 'echo sync >> "$LAB/log"')
        self.executable("id", 'case "$1" in -un) echo tester ;; -u) echo 501 ;; esac')
        self.executable(
            "stat",
            r"""
case "$2" in
    %u) echo 0 ;;
    %Lp) stat -c %a "$3" 2>/dev/null || stat -f %Lp "$3" ;;  # GNU, or a Mac
    *) exit 2 ;;
esac""",
        )
        self.executable("ls", 'echo "drwxr-xr-x 1 root wheel 0 $2"')
        self.executable("install", 'shift 4; exec /usr/bin/install "$@"')
        self.executable(
            "sudo",
            r"""
echo "$*" >> "$LAB/log"
test "$1" = -n
test "$2" = "$LAB/usr/local/libexec/malum-boot"
export TEST_UID=0
shift
exec "$@" """,
        )
        self.executable(
            "visudo",
            r"""
if [[ $1 == -cqf ]]; then
    grep -qE 'ALL=\(root\) NOPASSWD: .*malum-boot \^\(mount\|unmount\)' "$2"
    exit 0
fi
if [[ $1 == -c ]]; then
    echo "$LAB/private/etc/sudoers.d/malum-boot: parsed OK"
fi
exit 0""",
        )
        self.executable(
            "diskutil",
            r"""
case "$*" in
    'info -plist /') cat "$LAB/root" ;;
    'info -plist disk7s4') cat "$LAB/store" ;;
    'list -plist physical') cat "$LAB/map" ;;
    'info -plist disk'*) cat "$LAB/$3" ;;
    'mount nobrowse disk'*|'unmount disk'*)
        echo "$*" >> "$LAB/log"
        case "$BEHAVIOR" in
            busy) exit 1 ;;
            stale) exit 0 ;;
            swap) cp "$LAB/changed" "$LAB/${!#}"; cp "$LAB/changed-map" "$LAB/map" ;;
            *) cp "$LAB/$1-${!#}" "$LAB/${!#}" ;;
        esac ;;
    *) exit 30 ;;
esac""",
        )
        self.log = self.base / "log"
        self.log.touch()
        self.plist("registry", [{"BoardRevision": 0xD04170}])
        self.plist("root", {"APFSPhysicalStores": [{"APFSPhysicalStore": "disk7s4"}], "VolumeUUID": ROOT_UUID})
        self.plist("store", {"ParentWholeDisk": "disk7", "Content": "Apple_APFS"})
        self.primary = self.drive("disk7")
        self.entry = self.primary["Partitions"][1]
        self.map([self.entry])
        self.volume = self.read("disk7s3")
        self.mounted = self.read("mount-disk7s3")
        self.plist("changed", dict(self.mounted, VolumeUUID=ROOT_UUID))
        replacement = dict(self.primary, Partitions=[dict(self.entry, VolumeUUID=ROOT_UUID)])
        self.plist("changed-map", {"AllDisksAndPartitions": [replacement]})

    def drive(self, name: str, bus: str = "USB", mount_path: str = "/Volumes/BOOT") -> dict:
        device = name + "s3"
        entry = {
            "Content": "EFI",
            "DeviceIdentifier": device,
            "DiskUUID": PART,
            "VolumeUUID": FAT,
            "VolumeName": "BOOT",
        }
        volume = dict(
            entry,
            ParentWholeDisk=name,
            FilesystemType="msdos",
            FilesystemName="MS-DOS FAT32",
            MountPoint="",
            WritableVolume=False,
        )
        self.plist(device, volume)
        self.plist("unmount-" + device, volume)
        self.plist("mount-" + device, dict(volume, MountPoint=mount_path, WritableVolume=True))
        self.plist(
            name,
            {
                "VirtualOrPhysical": "Physical",
                "Content": "GUID_partition_scheme",
                "DeviceIdentifier": name,
                "MediaName": "Drive " + name,
                "BusProtocol": bus,
                "TotalSize": 500107862016,
            },
        )
        return {"DeviceIdentifier": name, "Content": "GUID_partition_scheme", "Partitions": [{"Content": "EFI"}, entry]}

    def executable(self, name: str, text: str) -> None:
        path = self.base / name
        path.write_text(text if text.startswith("#!") else "#!/bin/bash\nset -eu\n" + text)
        path.chmod(0o755)

    def plist(self, name: str, data: object) -> None:
        (self.base / name).write_bytes(plistlib.dumps(data))

    def read(self, name: str) -> dict:
        return plistlib.loads((self.base / name).read_bytes())

    def map(self, entries: list[dict]) -> None:
        self.plist("map", {"AllDisksAndPartitions": [dict(self.primary, Partitions=entries)]})

    def call(
        self,
        cmd: str | Path,
        *args: str,
        ok: bool = True,
        behavior: str = "normal",
        admin: bool = False,
    ) -> subprocess.CompletedProcess[str]:
        env = {
            "PATH": "/usr/bin:/bin",
            "LAB": str(self.base),
            "BEHAVIOR": behavior,
            "TEST_UID": "0" if admin else "501",
        }
        path = cmd if isinstance(cmd, Path) else self.base / cmd
        res = subprocess.run([str(path), *args], env=env, text=True, capture_output=True, check=False)
        if ok:
            self.assertEqual(res.returncode, 0, res.stderr or res.stdout)
        else:
            self.assertNotEqual(res.returncode, 0, res.stdout)
        return res

    def test_bash_syntax(self) -> None:
        for script in ("malum-boot", "setup.sh"):
            res = subprocess.run(["bash", "-n", str(SOURCE / script)], capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, res.stderr)

    def test_list_and_status(self) -> None:
        out = self.call("malum-boot", "list").stdout
        self.assertIn("disk7", out)
        self.assertIn("disk7s3", out)
        self.assertIn("[unmounted]", out)

        status = self.call("malum-boot", "status").stdout
        self.assertIn("BOOT (disk7s3 on disk7)", status)
        self.assertIn(PART, status)
        self.assertIn(FAT, status)
        self.assertIn("Unmounted", status)

    def test_rejects_bad_arguments_and_non_malum_platform(self) -> None:
        self.call("malum-boot", "mount", "/dev/disk7", ok=False)
        self.call("malum-boot", "bogus", ok=False)
        self.plist("registry", [])
        res = self.call("malum-boot", "list", ok=False)
        self.assertIn("Project Malum", res.stderr)

    def test_setup_mount_unmount_and_uninstall(self) -> None:
        self.call("setup.sh", "install", "tester", ok=False, admin=False)
        self.call("setup.sh", "install", "root", ok=False, admin=True)
        self.call("setup.sh", "install", "tester", admin=True)
        self.assertTrue(self.helper.is_file())
        self.assertTrue(self.cli.is_symlink())
        self.assertTrue(self.rule.is_file())

        mounted = self.call(self.cli, "mount").stdout
        self.assertIn("Mounted at /Volumes/BOOT (writable: true)", mounted)
        unmounted = self.call(self.cli, "unmount").stdout
        self.assertIn("Unmounted", unmounted)
        log = self.log.read_text()
        self.assertIn("mount nobrowse disk7s3", log)
        self.assertIn("sync", log)
        self.assertIn("unmount disk7s3", log)

        self.call("setup.sh", "uninstall", admin=True)
        self.assertFalse(self.helper.exists())
        self.assertFalse(self.cli.exists())
        self.assertFalse(self.rule.exists())

    def test_detects_identity_swap(self) -> None:
        self.call("setup.sh", "install", "tester", admin=True)
        res = self.call(self.cli, "mount", ok=False, behavior="swap")
        self.assertIn("identity changed", res.stderr)

    def test_detects_stale_mount(self) -> None:
        self.call("setup.sh", "install", "tester", admin=True)
        res = self.call(self.cli, "mount", ok=False, behavior="stale")
        self.assertIn("not mounted writable", res.stderr)


if __name__ == "__main__":
    unittest.main()
