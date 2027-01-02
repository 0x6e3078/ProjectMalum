"""malum-bmc/host: TFTP paths and the pico_pi5_bmc.py command line."""

import contextlib
import importlib.util
import io
import re
import shlex
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HOST_DIR = Path(__file__).resolve().parents[1] / "malum-bmc" / "host"


def _load(name: str):
    spec = importlib.util.spec_from_file_location(f"bmc_cli_{name}", HOST_DIR / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestTftpPaths(unittest.TestCase):
    def test_drive_paths_are_not_served(self) -> None:
        tftp = _load("pi5_tftp_server")
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "C:").mkdir()
            Path(tmp, "C:", "secret").write_bytes(b"x")
            Path(tmp, "config.txt").write_bytes(b"x")
            for name in ("C:/secret", "12345678/C:/secret"):
                self.assertIsNone(tftp.resolve_file(Path(tmp), name), name)
            self.assertIsNotNone(tftp.resolve_file(Path(tmp), "12345678/config.txt"))


class TestPicoCli(unittest.TestCase):
    def setUp(self) -> None:
        self.bmc = _load("pico_pi5_bmc")
        self.client = mock.Mock(timeout=15.0)
        self.client.rpc.return_value = {"ok": True, "matched": True, "uart_rx_total": 0}

    def run_main(self, argv: list) -> None:
        def client(**kw):
            self.client.timeout = kw["timeout"]
            return self.client

        with mock.patch.object(sys, "path", [str(HOST_DIR), *sys.path]), mock.patch.object(sys, "argv", ["x", *argv]), mock.patch.object(self.bmc, "BMCClient", client), \
                mock.patch.object(self.bmc, "cmd_boot_test", return_value={"ok": True}), \
                mock.patch.object(self.bmc.time, "sleep", side_effect=SystemExit(0)), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            try:
                self.bmc.main()
            except SystemExit as error:
                self.assertEqual(error.code, 0, argv)

    def test_the_documented_examples_parse(self) -> None:
        examples = re.findall(r"^  python pico_pi5_bmc\.py (.*)$", (HOST_DIR / "pico_pi5_bmc.py").read_text(), re.M)
        self.assertGreater(len(examples), 5)
        for line in examples:
            self.run_main(shlex.split(line))

    def test_uart_send_keeps_non_ascii_text(self) -> None:
        self.run_main(["uart", "send", "caf\u00e9 \u2713\\n"])
        self.client.rpc.assert_called_with({"cmd": "uart_write", "data": "caf\u00e9 \u2713\n"})

    def test_uart_wait_outlasts_its_own_wait(self) -> None:
        self.run_main(["uart", "wait", "root#"])
        self.assertGreater(self.client.timeout, 30.0)


if __name__ == "__main__":
    unittest.main()
