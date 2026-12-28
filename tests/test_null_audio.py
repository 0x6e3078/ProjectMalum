"""Host-side checks for the MalumNullAudio HAL plug-in (malum-audio/null).

The plug-in itself only builds on macOS. These checks catch packaging mistakes on any host: the bundle's
Info.plist must register the factory for the AudioServerPlugIn type, and the names in it must match the
source and the build script.
"""

import plistlib
import re
import unittest
from pathlib import Path

NULL_DIR = Path(__file__).resolve().parents[1] / "malum-audio" / "null"
# kAudioServerPlugInTypeUUID from CoreAudio/AudioServerPlugIn.h
AUDIO_SERVER_PLUGIN_TYPE = "443ABAB8-E7B3-491A-B985-BEB9187030DB"
UUID_RE = re.compile(r"^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$")


class NullAudioPackagingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with open(NULL_DIR / "Info.plist", "rb") as f:
            cls.info = plistlib.load(f)
        cls.source = (NULL_DIR / "MalumNullAudio.c").read_text(encoding="utf-8")
        cls.build = (NULL_DIR / "build.sh").read_text(encoding="utf-8")

    def test_factory_registered_for_audio_server_plugin_type(self):
        types = self.info["CFPlugInTypes"]
        self.assertEqual(list(types), [AUDIO_SERVER_PLUGIN_TYPE])
        factories = self.info["CFPlugInFactories"]
        self.assertEqual(types[AUDIO_SERVER_PLUGIN_TYPE], list(factories))
        for uuid in factories:
            self.assertRegex(uuid, UUID_RE)
            self.assertNotEqual(uuid, AUDIO_SERVER_PLUGIN_TYPE)

    def test_factory_function_defined_and_exported(self):
        (function,) = self.info["CFPlugInFactories"].values()
        self.assertRegex(self.source, rf"\bvoid \*{function}\(CFAllocatorRef \w+, CFUUIDRef \w+\) \{{")
        self.assertRegex(self.source, rf'visibility\("default"\)\)\) void \*{function}\(')
        self.assertIn("-exported_symbol,_${NAME}_Create", self.build)
        self.assertEqual(function, f"{self.info['CFBundleExecutable']}_Create")

    def test_bundle_metadata(self):
        self.assertEqual(self.info["CFBundlePackageType"], "BNDL")
        self.assertIn(f"NAME={self.info['CFBundleExecutable']}\n", self.build)
        self.assertIn('BUNDLE="$OUT/$NAME.driver"', self.build)
        self.assertIn("Project Malum contributors", self.info["NSHumanReadableCopyright"])

    def test_zero_timestamp_period_meets_header_minimum(self):
        # AudioServerPlugIn.h: kAudioDevicePropertyZeroTimeStampPeriod must be at least 10923 frames.
        period = int(re.search(r"kPeriodFrames = (\d+)", self.source).group(1))
        self.assertGreaterEqual(period, 10923)

    def test_withdraws_for_the_class_the_kext_registers(self):
        """The plug-in watches for the HDMI device by class name, so both sides have to spell it the same."""
        engine = (NULL_DIR.parents[1] / "drivers/bcm2712/hdmi_audio_engine.cpp").read_text(encoding="utf-8")
        name = re.search(r'#define NA_REAL_DEVICE_CLASS "(\w+)"', self.source).group(1)
        self.assertIn(f'g_dev_meta.init("{name}"', engine)

    def test_sources_carry_mit_header(self):
        for name in ("MalumNullAudio.c", "null_audio_probe.c", "null_presence_test.c", "../probe/audio_probe.c"):
            head = (NULL_DIR / name).read_text(encoding="utf-8").splitlines()[:2]
            self.assertEqual(head[0], "/* SPDX-License-Identifier: MIT", name)
            self.assertIn("Copyright (c) 2026 Project Malum contributors", head[1], name)


if __name__ == "__main__":
    unittest.main()
