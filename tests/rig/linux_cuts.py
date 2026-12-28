# SPDX-License-Identifier: MIT
"""Cut the power while linux_build.py writes macOS to a drive, and see whether the next run finishes it.

The macOS here is a small made-up one (test_linux_build.py). Its images are full of random bytes, so a write that got
lost is always noticed. What linux_build.py remembers lies on another drive, which loses its power as well: the
newest note can be missing after a cut, and then an older one is there.
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import random
import sys
import tempfile
from pathlib import Path
from unittest import mock

sys.path[:0] = [str(Path(__file__).resolve().parent), str(Path(__file__).resolve().parent.parent)]
import cutdrive  # noqa: E402
import test_aea  # noqa: E402
import test_linux_build as small  # noqa: E402

import apfs_write as aw  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import ipsw_stream  # noqa: E402
import linux_build as lb  # noqa: E402

START = lb.APFS_FIRST * 512


def _container(role, root) -> bytes:
    areas = ((1024, 8, 52), *aw.AREAS)
    with tempfile.TemporaryFile(buffering=0) as file, mock.patch.object(aw, "MIN_BLOCKS", 1024), \
            mock.patch.object(aw, "AREAS", areas):
        file.write(random.Random(role).randbytes(small.SOURCE_BLOCKS * small.BLOCK))
        writer = aw.ContainerWriter(file, 0, small.SOURCE_BLOCKS, xid=40)
        writer.volume("Source", role, root)
        writer.finish()
        return os.pread(file.fileno(), small.SOURCE_BLOCKS * small.BLOCK, 0)


class Bench(small.LinuxBuildTest):
    """One made-up macOS and the orders to write it. Not run as a test itself."""

    @classmethod
    def setUpClass(cls):  # clusters like Apple's: few and large next to the image
        with mock.patch.multiple(test_aea, SEGMENT=1 << 20, SEGMENTS=4), mock.patch.object(small, "container", _container):
            small.make_images(cls)

    def runTest(self):
        pass

    def new_drive(self, **options) -> cutdrive.Drive:
        return cutdrive.Drive(small.SIZE, **options)

    def build(self, drive: cutdrive.Drive, note: dict | None) -> tuple:
        """linux_build.py on that drive, with what an earlier run remembered. (receipt or None, what it printed)."""
        place = self.dir / "resume"
        place.unlink(missing_ok=True)
        if note:
            place.write_text(json.dumps(note))
        real_put, real_forget = ipsw_stream.Resume.put, ipsw_stream.Resume.forget

        def put(resume, key, value):
            real_put(resume, key, value)
            drive.note(json.loads(json.dumps(resume.data)))

        def forget(resume):
            real_forget(resume)
            drive.note(None)

        out = io.StringIO()
        events.set_reporter(events.Reporter(out=out, err=out))
        with cutdrive.as_file(drive) as path:

            @contextlib.contextmanager
            def target(_spec):
                file = open(path, "r+b")  # noqa: SIM115
                try:
                    yield file, small.SIZE
                finally:
                    with contextlib.suppress(OSError):  # without power there's nowhere to put the rest
                        file.close()

            with mock.patch.object(lb, "target", target), mock.patch.object(ipsw_stream.Resume, "put", put), \
                    mock.patch.object(ipsw_stream.Resume, "forget", forget):
                try:
                    receipt = lb.run(self.spec)
                except (OSError, ValueError, RuntimeError, media.MediaError, events.InstallError) as error:
                    out.write(f"\nended: {type(error).__name__}: {error}")
                    return None, out.getvalue()
        return receipt, out.getvalue()

    def check_drive(self, drive: cutdrive.Drive, receipt: dict) -> None:
        """Everything test_linux_build.py looks at, and the images byte by byte."""
        with cutdrive.as_file(drive) as path:
            self.out = path
            self.check(receipt)
        at = START
        for key in lb.ORDER:
            image = self.images[key]
            begin = small.BLOCK if key == "OS" else 0  # block 0 belongs to the new container
            self.assertTrue(drive.read(at + begin, len(image) - begin) == image[begin:], f"{key} is different")
            at += len(image)

    def table(self, drive: cutdrive.Drive) -> list | None:
        """The partitions a computer sees on it."""
        with cutdrive.as_file(drive) as path, open(path, "rb") as file:
            try:
                return small.gpt.partitions(file)
            except ValueError:
                return None


for _name in dir(small.LinuxBuildTest):  # its own tests run there
    if _name.startswith("test_"):
        setattr(Bench, _name, None)


def remembered(drive: cutdrive.Drive, count: int, lost: int, before: dict | None = None):
    """What the next run finds in the notes when the last `lost` ones didn't make it to the other drive."""
    notes = [before, *drive.notes(count)]
    return notes[max(0, len(notes) - 1 - lost)]
