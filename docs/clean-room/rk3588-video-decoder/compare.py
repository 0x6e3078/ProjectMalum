#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compares the two headers with the drivers that their writer must not have used: compare.py [DIRECTORY FOR DOWNLOADS]

For each pair the longest run of the same symbols, the longest run when all names and all numbers count as equal
("shape", which renaming does not hide), the longest run of the same words in comments, and the names in both.
Runs of fewer than 6 symbols, 12 of shape and 5 words count as 0. The files are fetched at fixed commits, and none is kept in this repository.
"""

import re
import sys
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
NEW = ["drivers/experimental/rk3588/rk3588_iommu.hpp", "drivers/experimental/rk3588/rk3588_vdec_power.hpp"]
LINUX = ("torvalds/linux", "38fec10eb60d687e30c8c6b5420d86e8149f7557")  # v6.14
ROCKCHIP = ("rockchip-linux/kernel", "77168c8d5ab82399f65a80e9f807b50ba37cf483")  # develop-6.1
BEFORE = ("MordorMinion/ProjectMalum", "da64f894a015439a6253c4cc7df64f1c6310aaaa")  # the version that was replaced
OLD = [
    (*LINUX, "drivers/iommu/rockchip-iommu.c"),
    (*LINUX, "drivers/pmdomain/rockchip/pm-domains.c"),
    (*LINUX, "drivers/clk/rockchip/clk-rk3588.c"),
    (*LINUX, "drivers/clk/rockchip/rst-rk3588.c"),
    (*ROCKCHIP, "drivers/iommu/rockchip-iommu.c"),
    (*ROCKCHIP, "drivers/video/rockchip/mpp/mpp_rkvdec2.c"),
    (*ROCKCHIP, "drivers/video/rockchip/mpp/mpp_iommu.c"),
    (*BEFORE, "malum-kext/rockchip_iommu.hpp"),
    (*BEFORE, "malum-kext/vdec_mmu.hpp"),
    (*BEFORE, "malum-kext/vdec_rk3588.cpp"),
]
WORDS = set("""if else for while return const constexpr inline static bool void uint32_t uint64_t int unsigned struct template class typename auto true
false nullptr noexcept namespace char include pragma once ifndef endif u32 u64 dma_addr_t""".split())
COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.DOTALL)


def fetch(repo: str, commit: str, path: str, directory: Path) -> str:
    file = directory / f"{repo.replace('/', '-')}-{commit[:12]}-{Path(path).name}"
    if not file.exists():
        with urllib.request.urlopen(f"https://raw.githubusercontent.com/{repo}/{commit}/{path}", timeout=60) as answer:
            file.write_bytes(answer.read())
    return file.read_text(errors="replace")


def symbols(source: str) -> list[str]:
    return re.findall(r"[A-Za-z_]\w*|0[xX][0-9a-fA-F]+|\d+|\S", COMMENT.sub("", source))


def shape(source: str) -> list[str]:
    return ["I" if re.match(r"[A-Za-z_]", s) and s not in WORDS else "N" if s[0].isdigit() else s for s in symbols(source)]


def comments(source: str) -> list[str]:
    return re.findall(r"[a-z']+", " ".join(COMMENT.findall(source)).lower())


def names(source: str) -> set[str]:
    return {s.lower() for s in symbols(source) if re.fullmatch(r"[A-Za-z_]\w{4,}", s)} - WORDS


def longest(a: list[str], b: list[str], least: int) -> int:
    places: dict[tuple[str, ...], list[int]] = {}
    for i in range(len(b) - least + 1):
        places.setdefault(tuple(b[i:i + least]), []).append(i)
    best = 0
    for i in range(len(a) - least + 1):
        for j in places.get(tuple(a[i:i + least]), ()):
            n = least
            while i + n < len(a) and j + n < len(b) and a[i + n] == b[j + n]:
                n += 1
            best = max(best, n)
    return best


def line(a: str, b: str) -> str:
    return (f"symbols {longest(symbols(a), symbols(b), 6):3}  shape {longest(shape(a), shape(b), 12):3}  "
            f"comments {longest(comments(a), comments(b), 5):2}")


def main(directory: Path) -> None:
    old = {f"{repo.split('/')[0]} {Path(path).name}": fetch(repo, commit, path, directory) for repo, commit, path in OLD}
    for path in NEW:
        new = (ROOT / path).read_text()
        print(Path(path).name)
        for name, source in old.items():
            print(f"  {name:32} {line(new, source)}  names {', '.join(sorted(names(new) & names(source)))}")
    linux, vendor = old["torvalds rockchip-iommu.c"], old["rockchip-linux rockchip-iommu.c"]
    renamed = re.sub(r"[A-Za-z_]\w*", lambda m: m[0] if m[0] in WORDS else m[0] + "_x", linux[20000:26000])
    print("controls: what the script says of code that is copied")
    print(f"  {'two versions of one driver':33} {line(linux, vendor)}")
    print(f"  {'a piece of it, every name changed':33} {line(renamed, linux)}")


if __name__ == "__main__":
    if len(sys.argv) > 1:
        main(Path(sys.argv[1]))
    else:
        with tempfile.TemporaryDirectory() as temporary:
            main(Path(temporary))
