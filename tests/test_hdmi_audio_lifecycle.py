"""Host check of the HDMI audio driver's IOKit object lifecycle (drivers/bcm2712/hdmi_audio_engine.cpp).

The first Pi 5 boot of the clean-room driver panicked with a NULL + 8 load in
IORegistryEntry::attachToParent, called from IOService::attach under
IOAudioDevice::activateAudioEngine: the IOAudioEngine had been constructed (base constructor,
vtable pointer, instanceConstructed) but never passed through IOAudioEngine::init(OSDictionary*).
IORegistryEntry::init is what allocates the registry table at IORegistryEntry + 0x10 that attach
dereferences, and the C2 constructors leave it NULL.

The driver builds its objects by hand (no OSDefineMetaClassAndStructors), so nothing but the
call order in the source enforces this. This test reads that order:
  * every kpi_IOAudio{Device,Engine}_ctor(obj, ...) is followed by the matching
    kpi_IOAudio{Device,Engine}_init(obj, ...) before obj reaches any other IOKit call
    (attach, start, activateAudioEngine, registry setters, registerService), and the init
    result is checked;
  * outside the D0 destructor slots, a constructed object is never freed with kpi_IOFreeData
    (it has to go through kpi_OSObject_release so free() undoes what init/start created).
"""

import re
import unittest
from pathlib import Path

ENGINE = Path(__file__).resolve().parent.parent / "drivers/bcm2712/hdmi_audio_engine.cpp"

CAST = r"(?:reinterpret_cast<[^>]*>\(\s*|static_cast<[^>]*>\(\s*)?"


def _code() -> str:
    """Source with comments and string literals blanked (positions kept)."""
    src = ENGINE.read_text(encoding="utf-8")
    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', re.S)
    return pattern.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), src)


def _function_spans(code: str) -> list[tuple[str, int, int]]:
    """(name, start, end) of each top-level-style function body (clang-format puts the closing brace
    of a function in column 0)."""
    spans = []
    for m in re.finditer(r"^[A-Za-z_][^\n;{}]*?\b(\w+)\s*\([^;{}]*\)\s*(?:const\s*)?noexcept\s*\{", code, re.M):
        end = code.find("\n}\n", m.end())
        spans.append((m.group(1), m.end(), len(code) if end < 0 else end))
    return spans


class TestHdmiAudioLifecycle(unittest.TestCase):
    def setUp(self) -> None:
        if not ENGINE.exists():
            self.skipTest("hdmi_audio_engine.cpp not present")
        self.code = _code()
        self.spans = _function_spans(self.code)

    def _span_of(self, pos: int) -> tuple[str, int, int]:
        for span in self.spans:
            if span[1] <= pos < span[2]:
                return span
        self.fail(f"no enclosing function for offset {pos}")

    def _constructions(self) -> list[tuple[str, str, int]]:
        found = [(m.group(1), m.group(2), m.start())
                 for m in re.finditer(r"kpi_IOAudio(Device|Engine)_ctor\(\s*" + CAST + r"(\w+)", self.code)]
        self.assertEqual({cls for cls, _, _ in found}, {"Device", "Engine"},
                         "expected the driver to construct both an IOAudioDevice and an IOAudioEngine")
        return found

    def test_init_runs_before_first_iokit_use(self) -> None:
        for cls, obj, pos in self._constructions():
            name, _, end = self._span_of(pos)
            body = self.code[pos:end]
            init = re.search(rf"kpi_IOAudio{cls}_init\(\s*{CAST}{obj}\b", body)
            self.assertIsNotNone(init, f"{name}: IOAudio{cls} '{obj}' is constructed but never init()ed")
            uses = [
                rf"kpi_IOService_attach\(\s*{CAST}{obj}\b",
                rf"kpi_IOService_registerService\(\s*{CAST}{obj}\b",
                rf"kpi_IORegistryEntry_\w+\(\s*{CAST}{obj}\b",
                rf"kpi_IOAudio{cls}_start\(\s*{CAST}{obj}\b",
                rf"activateAudioEngine\([^;]*\b{obj}\b",
            ]
            first_use = min((m.start() for u in uses for m in [re.search(u, body)] if m), default=None)
            self.assertIsNotNone(first_use, f"{name}: no IOKit use of '{obj}' found; update this test")
            self.assertLess(init.start(), first_use,
                            f"{name}: IOAudio{cls} '{obj}' reaches IOKit before its init()")
            stmt_start = max(body.rfind(";", 0, init.start()), body.rfind("{", 0, init.start()),
                             body.rfind("}", 0, init.start()))
            prefix = body[stmt_start + 1:init.start()]
            self.assertRegex(prefix, r"(\bif\s*\(|=|\breturn\b|&&|\|\|)",
                             f"{name}: the result of IOAudio{cls} init() is not checked")

    def test_constructed_objects_are_released_not_freed(self) -> None:
        for _cls, obj, pos in self._constructions():
            name, _, end = self._span_of(pos)
            if "dtor" in name:
                continue
            body = self.code[pos:end]
            self.assertIsNone(re.search(rf"kpi_IOFreeData\(\s*{CAST}{obj}\b", body),
                              f"{name}: '{obj}' is freed with kpi_IOFreeData after construction; "
                              "dispose of it with kpi_OSObject_release")

    def test_link_faults_do_not_stop_the_engine(self) -> None:
        """A lost link or a transport fault falls back to the software clock. Only a dead watchdog timer
        may stop the engine: stopping it is what makes a playing app fail."""
        callers = [self._span_of(m.start())[0] for m in re.finditer(r"\bfault_stop\(es,", self.code)]
        self.assertEqual(callers, ["watchdog_tick"])
        stops = [self._span_of(m.start())[0]
                 for m in re.finditer(r"kpi_IOAudioEngine_stopAudioEngine\(", self.code)]
        self.assertEqual(stops, ["fault_stop"])

    def test_timer_is_not_released_from_its_own_action(self) -> None:
        releases = {self._span_of(m.start())[0]
                    for m in re.finditer(r"\bdrop_tick_timer\(es\)", self.code)}
        self.assertEqual(releases, {"eng_stop", "eng_free"})

    def test_overrides_are_listed_by_slot(self) -> None:
        """Slot numbers of the macOS 27.2 IOAudioFamily classes; the build resolves the names."""
        slots = {"DtorD0": 1, "GetMetaClass": 7, "Free": 22, "Stop": 191, "AudioFormatExtended": 272,
                 "AudioErase": 277, "AudioDeviceInitHardware": 304, "AudioEngineInitHardware": 322,
                 "AudioCurrentFrame": 333, "AudioStartEngine": 338, "AudioStopEngine": 339, "AudioClip": 351,
                 "AudioFormat": 357, "AudioStartClient": 384, "AudioIncrementClients": 386, "AudioHiRes": 389}
        for table, count in (("g_dev_vtable", 3), ("g_eng_vtable", 15)):
            used = [slots[n] for n in re.findall(rf"set_vslot\({table}, kpi::kSlot(\w+),", self.code)]
            self.assertEqual(len(used), count)
            self.assertEqual(used, sorted(set(used)))

    def test_formats_follow_the_video_mode(self) -> None:
        """Checked before the stream joins the new link, also without a stream, and changed only while paused."""
        def body(name: str) -> str:
            return next(self.code[a:b] for n, a, b in self.spans if n == name)

        def in_order(text: str, *steps: str) -> None:
            at = [text.index(s) for s in steps]
            self.assertEqual(at, sorted(at), steps)

        in_order(body("watchdog_tick"), "refresh_formats(es)", "arm_idle_tick(es)", "track_position(es)")
        in_order(body("eng_init_hardware"), "addAudioStream", "arm_idle_tick(es)")
        in_order(body("eng_stop_engine"), "running = false", "arm_idle_tick(es)")
        in_order(body("refresh_formats"), "hw_link_ready()", "offered_rates(", "hw_sink_key() != key",
                 "pauseAudioEngine(", "if (es->running)", "retry_delay_ms(es->formats_tries++)",
                 "formats_at = now + mach_ms(delay)", "beginConfigurationChange(", "clearAvailableFormats(",
                 "add_formats(", "hardwareFormatChanged(", "hardwareSampleRateChanged(",
                 "completeConfigurationChange(", "resumeAudioEngine(")

    def test_loop_zero_is_anchored_at_the_dma_start(self) -> None:
        """An anchor taken after the start's log lines is 10 ms late on a serial console."""
        start = next(s for s in self.spans if s[0] == "eng_start_engine")
        self.assertRegex(self.code[start[1]:start[2]], r"t_start = up \? hw_get_stream_info\(\)\.kick_time :")
        hw = ENGINE.with_name("hdmi_audio_hw.cpp").read_text(encoding="utf-8")
        self.assertRegex(hw, r"dma_wr\(kDmaCs, kDmaCsActive [^;]*;\s*const uint64_t kick_time = kpi_mach_absolute_time")

    def test_timer_arm_failure_returns_the_timers_error(self) -> None:
        start = next(s for s in self.spans if s[0] == "eng_start_engine")
        body = self.code[start[1]:start[2]]
        m = re.search(r"const int32_t (\w+) = kpi_IOTimerEventSource_setTimeoutMS\(.*?\n    \}", body, re.S)
        self.assertIsNotNone(m)
        self.assertIn("hw_stop_stream()", m.group(0))
        self.assertRegex(m.group(0), rf"return {m.group(1)};")


class TestHdmiAudioHardwareRules(unittest.TestCase):
    """Rules of the hardware side that only show on a Pi when broken."""

    def setUp(self) -> None:
        path = ENGINE.with_name("hdmi_audio_hw.cpp")
        if not path.exists():
            self.skipTest("hdmi_audio_hw.cpp not present")
        src = path.read_text(encoding="utf-8")
        self.code = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', lambda m: re.sub(r"[^\n]", " ", m.group(0)),
                           src, flags=re.S)

    def _body(self, name: str) -> str:
        m = re.search(rf"^[\w:]+[ *]+{name}\([^;{{}}]*\)\s*noexcept\s*\{{", self.code, re.M)
        self.assertIsNotNone(m, name)
        return self.code[m.end():self.code.index("\n}\n", m.end())]

    def test_every_dma_cs_write_sets_prot(self) -> None:
        """CS reads back PROT as 0, so read-modify-write would drop it."""
        writes = re.findall(r"dma_wr\(kDmaCs,([^;]*)\);", self.code)
        self.assertEqual(len(writes), 2)
        for value in writes:
            self.assertIn("kDmaCsProt", value)
            self.assertNotIn("dma_rd", value)

    def _in_order(self, body: str, *steps: str) -> None:
        at = [body.index(s) for s in steps]
        self.assertEqual(at, sorted(at), steps)

    def test_every_failed_start_undoes_what_it_did(self) -> None:
        body = self._body("start_transport")
        touched = body.index("mmio.dvp.wr32(")
        returns = re.findall(r"return ([^;]+);", body[touched:])
        self.assertGreater(len(returns), 5)
        self.assertEqual(set(returns[:-1]), {"undo_start()"})
        self.assertEqual(returns[-1], "kIOReturnSuccess")
        self.assertNotIn("wr32(", body[:touched])
        self.assertIn("release_port();", self._body("undo_start"))

    def test_sink_is_checked_before_any_port_register(self) -> None:
        body = self._body("start_transport")
        self._in_order(body, "choose_port(", "rd32(", "link_and_clock_unchanged()", "recover_tmds_hz(")
        self._in_order(self._body("choose_port"), "return calc::pick_port(")
        self._in_order(self._body("hw_format_fits"), "choose_port(", "kNoPort) return true", "rd32(",
                       "sink_word(p) != word[p]")

    def test_teardown_order(self) -> None:
        """Specification 6.5: no sample or ACR packet goes out while the slot describes the old stream."""
        body = self._body("release_port")
        self._in_order(body, "slot_transmit(false)", "mai_reset_and_flush()", "kHdmiCrpDisable",
                       "saved_infoframe_words", "slot_transmit(true)", "restore_dvp_gate()",
                       "mai_abandoned[g_hw->port] = true")
        self.assertGreaterEqual(body.count("link_and_clock_unchanged()"), 3)

    def test_waits_end_at_a_deadline(self) -> None:
        """The start runs on the work loop: nothing may sleep except the handshake, and that has a deadline
        and stops looking at the port when its link goes."""
        for name in ("start_transport", "release_port", "hw_start_stream", "hw_stop_stream"):
            self.assertNotIn("IOSleep", self._body(name))
        wait = self._body("wait_slot")
        self._in_order(wait, "sink_word(", "rd32(", ">= deadline", "IOSleep")
        self.assertEqual(self._body("start_transport").count("forward_by"), 2)
        self.assertIn("wait_slot(false, g_hw->undo_by)", self._body("release_port"))
        for name in ("hw_start_stream", "hw_stop_stream"):
            self.assertIn("undo_by = ", self._body(name))

    def test_abandoned_mai_is_seen_to_stop(self) -> None:
        body = self._body("start_transport")
        self._in_order(body, "if (!g_hw->mai_abandoned[", "mai_reset_and_flush();", "after = mai_rd(kMaiCtl)",
                       "(after & kMaiCtlEnable) != 0u", "mai_abandoned[g_hw->port] = false")
        self.assertEqual(self.code.count("] = false;"), 1 + self.code.count("route_ok[p] = false;"))

    def test_wire_state_is_read_only_with_a_link(self) -> None:
        self._in_order(self._body("hw_read_wire_state"), "link_and_clock_unchanged()", "return false", "mai_rd(")

    def test_halt_path_does_not_sleep(self) -> None:
        for name in ("quiesce", "dma_halt"):
            self.assertNotIn("IOSleep", self._body(name))
        self.assertNotIn("infoframe_restore", self._body("quiesce"))


class TestProbeChecksum(unittest.TestCase):
    def test_probe_and_driver_use_the_same_checksum(self) -> None:
        """`malum-audio-probe exact` compares its own checksum with the driver's."""
        root = Path(__file__).resolve().parents[1]
        driver = (root / "drivers/bcm2712/hdmi_audio_calc.hpp").read_text(encoding="utf-8").upper()
        probe = (root / "malum-audio" / "probe" / "audio_probe.c").read_text(encoding="utf-8").upper()
        self.assertIn("KSENTHASHSTART = 0XCBF29CE484222325ULL;", driver)
        self.assertIn("KHASHSTART = 0XCBF29CE484222325ULL", probe)
        self.assertIn("(H ^ W) * 0X100000001B3ULL", driver)
        self.assertIn("KHASHPRIME = 0X100000001B3ULL", probe)


if __name__ == "__main__":
    unittest.main()
