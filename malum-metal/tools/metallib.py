#!/usr/bin/env python3 -I
"""metallib.py - read Apple .metallib archives (MTLB) offline.

Format notes (cross-checked against YuAo/MetalLibraryArchive, MIT, and the
macOS 27.2.1 system libraries):

  header (88 bytes, little endian)
    0x00 'MTLB'
    0x04 u16 target/platform flags, u16 file version major, u16 minor, ...
    0x10 u64 file size
    0x18 u64 function list offset, u64 function list size
    0x28 u64 public metadata offset, u64 size
    0x38 u64 private metadata offset, u64 size
    0x48 u64 bitcode offset, u64 size
  function list: u32 count, then per function: u32 entry size, tags.
    tag = 4-char name, u16 length, payload. ENDT ends the entry.
    NAME cstring; TYPE u8 (0 vertex, 1 fragment, 2 kernel, ...);
    HASH sha256 of the bitcode; OFFT 3 x u64 (public md, private md, bitcode)
    relative to the section starts; VERS u16 x4 (AIR major, minor, MSL major,
    minor); MDSZ u64 bitcode size; RFLT reflection blob ref.

System metallibs are sometimes fat Mach-O files (magic 0xcafebabe) whose
slices are per-GPU-family libraries. The AIR slice is the generic one.

Usage:
  metallib.py list FILE
  metallib.py extract FILE NAME OUT.bc
  metallib.py slices FILE
"""
import hashlib
import struct
import sys

FUNC_TYPES = {0: "vertex", 1: "fragment", 2: "kernel", 3: "unqualified",
              4: "visible", 5: "extern", 6: "intersection", 7: "mesh", 8: "object"}


def fat_slices(data):
    """Yield (cputype, cpusubtype, offset, size) for a fat Mach-O, else nothing."""
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic not in (0xCAFEBABE, 0xCAFEBABF):
        return []
    n = struct.unpack_from(">I", data, 4)[0]
    out = []
    is64 = magic == 0xCAFEBABF
    for i in range(n):
        if is64:
            ct, cst, off, size, _al, _r = struct.unpack_from(">IIQQII", data, 8 + i * 32)
        else:
            ct, cst, off, size, _al = struct.unpack_from(">IIIII", data, 8 + i * 20)
        out.append((ct, cst, off, size))
    return out


def find_mtlb(data):
    """Return the MTLB blob: the file itself or the first slice that is MTLB."""
    if data[:4] == b"MTLB":
        return data
    for ct, cst, off, size in fat_slices(data):
        blob = data[off:off + size]
        if blob[:4] == b"MTLB":
            return blob
    raise ValueError("no MTLB archive found (Mach-O GPU binaries are not handled here)")


def parse(blob):
    if blob[:4] != b"MTLB":
        raise ValueError("not an MTLB archive")
    (fsize, fl_off, fl_size, pub_off, pub_size, prv_off, prv_size,
     bc_off, bc_size) = struct.unpack_from("<QQQQQQQQQ", blob, 0x10)
    count = struct.unpack_from("<I", blob, fl_off)[0]
    pos = fl_off + 4
    funcs = []
    for _ in range(count):
        entry_size = struct.unpack_from("<I", blob, pos)[0]
        p = pos + 4
        end = pos + entry_size
        f = {}
        while p < end:
            tag = blob[p:p + 4].decode("latin1")
            if tag == "ENDT":
                break
            ln = struct.unpack_from("<H", blob, p + 4)[0]
            payload = blob[p + 6:p + 6 + ln]
            if tag == "NAME":
                f["name"] = payload.rstrip(b"\0").decode()
            elif tag == "TYPE":
                f["type"] = payload[0]
            elif tag == "HASH":
                f["hash"] = payload.hex()
            elif tag == "MDSZ":
                f["bc_size"] = struct.unpack_from("<Q", payload)[0]
            elif tag == "OFFT":
                f["pub_off"], f["prv_off"], f["bc_off"] = struct.unpack_from("<QQQ", payload)
            elif tag == "VERS":
                f["air"] = struct.unpack_from("<HHHH", payload)
            else:
                f.setdefault("other", []).append(tag)
            p += 6 + ln
        pos = end
        funcs.append(f)
    hdr = dict(file_size=fsize, bitcode_off=bc_off, bitcode_size=bc_size,
               version=struct.unpack_from("<HH", blob, 6))
    return hdr, funcs


def function_bitcode(blob, hdr, f):
    start = hdr["bitcode_off"] + f["bc_off"]
    bc = blob[start:start + f["bc_size"]]
    if hashlib.sha256(bc).hexdigest() != f.get("hash", hashlib.sha256(bc).hexdigest()):
        raise ValueError("bitcode hash mismatch for %s" % f.get("name"))
    return bc


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    cmd, path = argv[1], argv[2]
    data = open(path, "rb").read()
    if cmd == "slices":
        for ct, cst, off, size in fat_slices(data):
            magic = data[off:off + 4]
            print("cputype=0x%08x subtype=0x%08x off=0x%x size=%d magic=%r" % (ct, cst, off, size, magic))
        return 0
    blob = find_mtlb(data)
    hdr, funcs = parse(blob)
    if cmd == "list":
        print("# MTLB version %d.%d, %d functions, bitcode %d bytes" %
              (hdr["version"][0], hdr["version"][1], len(funcs), hdr["bitcode_size"]))
        for f in funcs:
            air = f.get("air", (0, 0, 0, 0))
            print("%-9s %8d  AIR %d.%d MSL %d.%d  %s" % (
                FUNC_TYPES.get(f.get("type"), str(f.get("type"))), f.get("bc_size", 0),
                air[0], air[1], air[2], air[3], f.get("name")))
        return 0
    if cmd == "extract":
        name, out = argv[3], argv[4]
        for f in funcs:
            if f.get("name") == name:
                open(out, "wb").write(function_bitcode(blob, hdr, f))
                print("wrote %s (%d bytes)" % (out, f["bc_size"]))
                return 0
        print("function not found: %s" % name, file=sys.stderr)
        return 1
    if cmd == "extract-all":
        import os
        outdir = argv[3]
        os.makedirs(outdir, exist_ok=True)
        for f in funcs:
            name = f.get("name")
            with open(os.path.join(outdir, name + ".bc"), "wb") as fh:
                fh.write(function_bitcode(blob, hdr, f))
            with open(os.path.join(outdir, name + ".type"), "w") as fh:
                fh.write(FUNC_TYPES.get(f.get("type"), str(f.get("type"))) + "\n")
        print("wrote %d functions to %s" % (len(funcs), outdir))
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
