#!/usr/bin/env python3
"""Compare the Apple ABI facts Malum's kext depends on across vma2 kernelcaches. Read-only.

usage:
  kc_abi_probe.py sizes  KC [KC...]       instance sizes from OSMetaClass constructor calls (x1 name, w3 size)
  kc_abi_probe.py iomfb  KC [KC...]       IOMobileFramebufferUserClient dispatch table (selector, sizes)
  kc_abi_probe.py remap  REF TGT REGEX..  load/store/add immediates that changed inside functions whose symbol
                                          matches REGEX (difflib-aligned), as a ref -> new offset histogram

A '*' marks a row that differs between the kernelcaches. Uses kc_port_census.py from the same directory.
"""
from __future__ import annotations

import collections
import difflib
import re
import struct
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import kc_port_census as c  # noqa: E402

# Apple base classes Malum subclasses or whose instances it reads (display, Wi-Fi, storage, USB, HID, SMC, ...)
CLASSES = ("IOMobileFramebufferLegacy", "IOMobileFramebuffer", "IOMobileFramebufferUserClient", "IOUserClient",
           "AppleSDXC", "AppleSDXCSlot", "IOEthernetInterface", "IOEthernetController", "IOBlockStorageDevice",
           "IOHIDDevice", "IOHIDEventService", "IO80211Controller", "IO80211InfraProtocol", "IO80211InfraInterface",
           "IOAccelerator", "IOGPU", "AppleSMC", "IORTC", "IOAudioDevice", "IOAudioEngine", "AppleUSBHostController",
           "IOPCIDevice", "AppleARMIODevice", "IORS232SerialStreamSync", "IOSurfaceRoot")
IOMFB_ANCHOR = "__ZN29IOMobileFramebufferUserClient13s_swap_submitEPS_PvP25IOExternalMethodArguments"
DISPATCH_STRIDE = 40  # IOExternalMethodDispatch2022


def class_sizes(k: c.KC) -> dict[str, list[int]]:
    out = {}
    for name in CLASSES:
        needle, found = b"\0" + name.encode() + b"\0", set()
        pos = k.raw.find(needle)
        while pos >= 0:
            for pc, _j in c.adrp_refs(k, c.VB + pos + 1, limit=8):
                base = (pc - c.VB) // 4
                for d in range(-6, 12):
                    w = int(k.words[base + d])
                    if (w & 0x7FE0001F) == 0x52800003:  # movz w3/x3, #imm16
                        found.add((w >> 5) & 0xFFFF)
            pos = k.raw.find(needle, pos + 1)
        out[name] = sorted(found)
    return out


def iomfb_table(k: c.KC) -> list[tuple]:
    names: dict[int, str] = {}
    for a, n in zip(k.sym_addrs, k.sym_names):
        names.setdefault(a, n)

    def entry(q: int):
        raw = struct.unpack_from("<Q", k.raw, q)[0]
        sizes = struct.unpack_from("<4I", k.raw, q + 8)
        if not all(x < 0x100000 or x == 0xFFFFFFFF for x in sizes):
            return None
        if raw == 0:
            return ("(null)", *sizes)
        nm = names.get(k.read_ptr(c.VB + q) or 0, "")
        if "IOMobileFramebuffer" not in nm:
            return None
        return (nm.split("UserClient")[-1].split("EPS_")[0].lstrip("0123456789"), *sizes)

    fva = next(a for a, n in zip(k.sym_addrs, k.sym_names) if n == IOMFB_ANCHOR)
    offs, tgts = k.ptr_table()
    q = int(offs[tgts == fva - c.VB][0])
    while entry(q - DISPATCH_STRIDE) is not None:
        q -= DISPATCH_STRIDE
    rows = []
    while (e := entry(q)) is not None:
        rows.append(e)
        q += DISPATCH_STRIDE
    return rows


def imm_of(w: int):
    if (w & 0x3B000000) == 0x39000000:  # ldr/str unsigned imm
        size = w >> 30
        if (w >> 26) & 1:
            size |= ((w >> 22) & 2) << 1
        return ("ldst", ((w >> 10) & 0xFFF) << size)
    if (w & 0xFF800000) == 0x91000000:  # add x, x, #imm{, lsl 12}
        return ("add", ((w >> 10) & 0xFFF) << (12 if (w >> 22) & 1 else 0))
    if (w & 0x3A000000) == 0x28000000:  # ldp/stp
        imm = (w >> 15) & 0x7F
        return ("pair", (imm - 128 if imm & 64 else imm) << (2 + (w >> 31)))
    return None


def remap(ref: c.KC, tgt: c.KC, pats: list[re.Pattern]) -> None:
    def funcs(k: c.KC):
        out = {}
        for i, (a, n) in enumerate(zip(k.sym_addrs, k.sym_names)):
            if any(p.search(n) for p in pats):
                end = k.sym_addrs[i + 1] if i + 1 < len(k.sym_addrs) else a + 0x400
                out[n] = (a, min(end, a + 0x4000))
        return out

    rf, tf = funcs(ref), funcs(tgt)
    total = collections.Counter()
    for name in sorted(set(rf) & set(tf)):
        (ra, rend), (ta, tend) = rf[name], tf[name]
        rw = [int(x) for x in ref.words[(ra - c.VB) // 4:(rend - c.VB) // 4]]
        tw = [int(x) for x in tgt.words[(ta - c.VB) // 4:(tend - c.VB) // 4]]
        sm = difflib.SequenceMatcher(a=[int(x) for x in c.mask_l2(np.array(rw, dtype=np.uint32))],
                                     b=[int(x) for x in c.mask_l2(np.array(tw, dtype=np.uint32))], autojunk=False)
        ch = collections.Counter()
        for blk in sm.get_matching_blocks():
            for j in range(blk.size):
                i = blk.a + j
                if i and (rw[i - 1] & 0x9F000000) == 0x90000000:  # page offset after an ADRP, not a field
                    continue
                ia, ib = imm_of(rw[i]), imm_of(tw[blk.b + j])
                if ia and ib and ia[0] == ib[0] and ia[1] != ib[1]:
                    ch[(ia[0], ia[1], ib[1])] += 1
        total.update(ch)
        print(f"  {name[:90]:90s} {len(rw):5d}->{len(tw):5d} sim {sm.ratio():.3f} changed {sum(ch.values())}")
    print("offset remaps (kind ref -> new: count)")
    for (kind, a, b), n in total.most_common(80):
        print(f"  {kind:4s} {a:#7x} -> {b:#7x}  x{n}")


def label(p: str) -> str:
    return Path(p).parent.name or p


def main() -> None:
    if len(sys.argv) < 3 or sys.argv[1] not in ("sizes", "iomfb", "remap"):
        raise SystemExit(__doc__)
    cmd, args = sys.argv[1], sys.argv[2:]
    if cmd == "remap":
        remap(c.KC(args[0]), c.KC(args[1]), [re.compile(p) for p in args[2:]])
        return
    kcs = [c.KC(p) for p in args]
    if cmd == "sizes":
        tabs = [class_sizes(k) for k in kcs]
        print(f"{'class':32s}  " + " ".join(f"{label(p):>14s}" for p in args))
        for name in CLASSES:
            vals = [",".join(hex(v) for v in t[name]) or "?" for t in tabs]
            print(f"{name:32s}{' ' if len(set(vals)) == 1 else '*'} " + " ".join(f"{v:>14s}" for v in vals))
        return
    tabs = [iomfb_table(k) for k in kcs]
    for i in range(max(len(t) for t in tabs)):
        cells = [" ".join(str(x) if j == 0 else hex(x) for j, x in enumerate(t[i])) if i < len(t) else "-" for t in tabs]
        print(f"{i:3d}{' ' if len(set(cells)) == 1 else '*'} " + (cells[0] if len(set(cells)) == 1 else "  |  ".join(cells)))


if __name__ == "__main__":
    main()
