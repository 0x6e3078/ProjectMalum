"""fetch_macos27_rootfs.py's ranged download against a server that misbehaves."""

import contextlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import fetch_macos27_rootfs as wkms  # noqa: E402


def response(status: int, body: bytes):
    r = mock.MagicMock()
    r.__enter__.return_value = r
    r.status = status
    r.read.return_value = body
    return r


class TestRanges(unittest.TestCase):
    def download(self, answer) -> None:
        def urlopen(req, timeout):
            start, end = map(int, req.get_header("Range")[6:].split("-"))
            return answer(start, end)

        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()), \
                mock.patch.object(wkms.urllib.request, "urlopen", urlopen), \
                mock.patch.object(wkms.time, "sleep"):
            wkms.download_member("https://x/y",{"a.dmg": (0, 100, 100, 0)}, "a.dmg", Path(tmp))

    def test_a_whole_file_answer_to_a_range_is_refused(self) -> None:
        with self.assertRaisesRegex(OSError, "ignored the byte range"):
            self.download(lambda start, end: response(200, bytes(400)))

    def test_empty_answers_end_the_download(self) -> None:
        calls = []

        def answer(start, end):
            calls.append(start)
            if len(calls) > 20:
                raise SystemExit("still looping")
            return response(206, bytes(30) if start == 0 else b"")

        with self.assertRaisesRegex(OSError, "sent nothing"):
            self.download(answer)


if __name__ == "__main__":
    unittest.main()
