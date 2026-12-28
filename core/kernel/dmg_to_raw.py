#!/usr/bin/env python3
"""
dmg_to_raw.py — Clean, fast Apple UDIF (.dmg) -> raw GPT/APFS disk image converter.

Supports raw (0x1), zero/sparse (0x0, 0x2), ADC/zlib (0x80000005), bzip2 (0x80000006),
LZFSE (0x80000007 via native liblzfse.so), and LZMA (0x80000008) blkx runs.
Preserves sparse holes via os.ftruncate() so 15+ GiB macOS 27 images unpack in seconds.
"""
from __future__ import annotations

import argparse
import bz2
import lzma
import os
import plistlib
import struct
import time
import zlib
from pathlib import Path

from lzfse_decoder import LzfseDecoder


def convert_dmg(src_path: Path, dst_path: Path) -> None:
    t0 = time.monotonic()
    lzfse: LzfseDecoder | None = None

    with src_path.open("rb") as f:
        f.seek(-512, os.SEEK_END)
        koly = f.read(512)
        if koly[:4] != b"koly":
            raise ValueError(f"{src_path}: not a UDIF image (missing 'koly' trailer)")

        data_fork_off = struct.unpack_from(">Q", koly, 24)[0]
        xml_off, xml_len = struct.unpack_from(">QQ", koly, 216)
        total_sectors = struct.unpack_from(">Q", koly, 492)[0]
        total_bytes = total_sectors * 512

        f.seek(xml_off)
        plist = plistlib.loads(f.read(xml_len))
        blkx_list = plist["resource-fork"]["blkx"]

        print(
            f"[DMG->RAW] {src_path.name} -> {dst_path.name} | "
            f"virtual={total_bytes/(1024*1024):.1f} MiB ({len(blkx_list)} blkx partitions)",
            flush=True,
        )

        tmp = dst_path.with_suffix(dst_path.suffix + ".part")
        with tmp.open("wb") as out:
            out.truncate(total_bytes)
            written_bytes = 0

            for blk in blkx_list:
                mish = blk["Data"]
                if mish[:4] != b"mish":
                    continue
                part_start_sector = struct.unpack_from(">Q", mish, 8)[0]
                num_runs = struct.unpack_from(">I", mish, 200)[0]

                for i in range(num_runs):
                    r_off = 204 + i * 40
                    run_type, _, sec_off, sec_cnt, comp_off, comp_len = struct.unpack_from(
                        ">IIQQQQ", mish, r_off
                    )
                    if run_type in (0xFFFFFFFF, 0x7FFFFFFE, 0x00000000, 0x00000002):
                        continue
                    out_pos = (part_start_sector + sec_off) * 512
                    out_len = sec_cnt * 512
                    f.seek(data_fork_off + comp_off)
                    raw = f.read(comp_len)

                    if run_type == 0x00000001:
                        plain = raw
                    elif run_type == 0x80000005:
                        plain = zlib.decompress(raw)
                    elif run_type == 0x80000006:
                        plain = bz2.decompress(raw)
                    elif run_type == 0x80000007:
                        if lzfse is None:
                            lzfse = LzfseDecoder()
                        plain = lzfse.decode(raw, out_len)
                    elif run_type == 0x80000008:
                        plain = lzma.decompress(raw)
                    else:
                        raise RuntimeError(f"Unsupported UDIF blkx run type {run_type:#x}")

                    if len(plain) != out_len:
                        raise ValueError(f"{src_path}: a blkx run holds {len(plain)} bytes, expected {out_len}; "
                                         "the image is damaged or cut short")

                    out.seek(out_pos)
                    out.write(plain)
                    written_bytes += len(plain)

        tmp.replace(dst_path)
        dt = time.monotonic() - t0
        print(
            f"[DMG->RAW DONE] {dst_path.name}: {total_bytes/(1024*1024):.1f} MiB virtual "
            f"({written_bytes/(1024*1024):.1f} MiB data) in {dt:.1f}s",
            flush=True,
        )


def main() -> None:
    ap = argparse.ArgumentParser(description="Convert Apple UDIF (.dmg) to raw GPT/APFS disk image")
    ap.add_argument("src", type=Path)
    ap.add_argument("dst", type=Path)
    args = ap.parse_args()
    convert_dmg(args.src, args.dst)


if __name__ == "__main__":
    main()
