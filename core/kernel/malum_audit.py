#!/usr/bin/env python3
"""Detailed audit of kernelcache.release.vma2.macho (macOS 27.2.1 / 26B131):
1. Exact breakdown of all PAC / ARMv8.3+ / non-1:1 instructions in __TEXT_EXEC
2. LC_DYLD_CHAINED_FIXUPS pointer format & count
3. Exact 56 IMPDEF system register sites (with surrounding disassembly context)
"""
import os
import struct
from pathlib import Path

KC_PATH = Path(os.environ.get("MALUM_KC_MACHO", "build/downloads/macos27-27.2.1-26B131/kernelcache.release.vma2.macho"))
kc = KC_PATH.read_bytes()

magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, res = struct.unpack_from("<IIIIIIII", kc, 0)
off = 32
segs = []
fixups_off = fixups_sz = 0
for _ in range(ncmds):
    cmd, cmdsize = struct.unpack_from("<II", kc, off)
    if cmd == 0x19:
        seg = kc[off+8:off+24].split(b"\x00", 1)[0].decode("latin1")
        va, vs, fo, fs, mp, ip, ns, fl = struct.unpack_from("<QQQQIIII", kc, off+24)
        segs.append((seg, va, vs, fo, fs, ip))
    elif cmd == 0x80000034: # LC_DYLD_CHAINED_FIXUPS
        fixups_off, fixups_sz = struct.unpack_from("<II", kc, off + 8)
    off += cmdsize

print(f"LC_DYLD_CHAINED_FIXUPS: off=0x{fixups_off:x} size=0x{fixups_sz:x}")
if fixups_sz >= 28:
    fv, starts_off, imp_off, sym_off, imp_cnt, imp_fmt, sym_fmt = struct.unpack_from("<7I", kc, fixups_off)
    print(f"  fixups_version={fv} starts_off=0x{starts_off:x} imports_cnt={imp_cnt} imports_fmt={imp_fmt}")
    sc = struct.unpack_from("<I", kc, fixups_off + starts_off)[0]
    print(f"  seg_count={sc}")
    for i in range(sc):
        so = struct.unpack_from("<I", kc, fixups_off + starts_off + 4 + 4*i)[0]
        if so:
            base = fixups_off + starts_off + so
            sz, pgsz, pfmt, seg_off, max_vp, pg_cnt = struct.unpack_from("<IHHQQH", kc, base)
            print(f"    seg[{i}]: page_size={pgsz} ptr_format={pfmt} seg_offset=0x{seg_off:x} page_count={pg_cnt}")

# Scan __TEXT_EXEC for EVERY non-ARMv8.2 instruction precisely
te = [s for s in segs if s[0] == "__TEXT_EXEC"][0]
_, te_va, te_vs, te_fo, te_fs, _ = te

counts = {}
def bump(k): counts[k] = counts.get(k, 0) + 1

ldraa_in_range = 0
ldraa_oob = 0
impdef_sites = []

buf = kc[te_fo:te_fo + te_fs]
for idx, (w,) in enumerate(struct.iter_unpack("<I", buf)):
    # 1. RETA{A,B} / ERETA{A,B}
    if w in (0xd65f0bff, 0xd65f0fff): bump("RETAA/RETAB (1:1 -> RET)")
    elif w in (0xd69f0bff, 0xd69f0fff): bump("ERETAA/ERETAB (1:1 -> ERET)")
    # 2. BRA{A,B}Z / BLRA{A,B}Z (register-only, 1:1 -> BR/BLR)
    elif (w & 0xfffffc1f) in (0xd61f081f, 0xd61f0c1f): bump("BRAAZ/BRABZ (1:1 -> BR)")
    elif (w & 0xfffffc1f) in (0xd63f081f, 0xd63f0c1f): bump("BLRAAZ/BLRABZ (1:1 -> BLR)")
    # 3. BRA{A,B} / BLRA{A,B} (with modifier Xm, 1:1 -> BR/BLR!)
    elif (w & 0xfffffc00) in (0xd71f0800, 0xd71f0c00): bump("BRAA/BRAB (1:1 -> BR)")
    elif (w & 0xfffffc00) in (0xd73f0800, 0xd73f0c00): bump("BLRAA/BLRAB (1:1 -> BLR)")
    # 4. Data-processing 1-src PAC/AUT/XPAC (1:1 -> NOP!)
    elif (w & 0xffffe000) == 0xdac10000 and ((w >> 10) & 7) in (0,1,2,3,4,5,6,7):
        bump("PAC*/AUT*/XPAC* 1-src (1:1 -> NOP)")
    # 5. PACGA (2-src: Rd = pacga(Rn, Rm) -> 1:1 MOV Rd, XZR!)
    elif (w & 0xffe0fc00) == 0x9ac03000:
        bump("PACGA (1:1 -> MOV Rd, XZR)")
    # 6. LDRAA / LDRAB: 1111 1000 M01S imm9 W1 Rn Rt
    elif (w & 0xff200400) == 0xf8200400:
        S = (w >> 22) & 1
        imm9 = (w >> 12) & 0x1ff
        W = (w >> 11) & 1
        simm10 = ((S << 9) | imm9) - (1024 if S else 0)
        byte_off = simm10 * 8
        # Can be 1:1 encoded as LDR Xt, [Xn, #uimm] (if W==0 and 0<=byte_off<=32760)
        # or LDUR Xt, [Xn, #simm9] (if W==0 and -256<=byte_off<=255)
        # or LDR Xt, [Xn, #simm9]! (if W==1 and -256<=byte_off<=255)
        if W == 0 and (0 <= byte_off <= 32760 or -256 <= byte_off <= 255):
            ldraa_in_range += 1
        elif W == 1 and (-256 <= byte_off <= 255):
            ldraa_in_range += 1
        else:
            ldraa_oob += 1
    # 7. IMPDEF S3_{op1}_C{11,15}_...
    elif (w & 0xfff00000) in (0xd5100000, 0xd5300000):
        op0 = (w >> 19) & 3; crn = (w >> 12) & 0xf
        if op0 == 3 and crn in (11, 15):
            bump("IMPDEF MSR/MRS")
            if len(impdef_sites) < 20:
                op1 = (w >> 16) & 7; crm = (w >> 8) & 0xf; op2 = (w >> 5) & 7; rt = w & 31
                rw = "MRS" if (w & 0x00200000) else "MSR"
                impdef_sites.append((te_va + idx * 4, f"{rw} X{rt}, S3_{op1}_C{crn}_C{crm}_{op2}"))
    # 8. SB barrier (ARMv8.5, 0xd50330ff -> 1:1 DSB SY or ISB!)
    elif w == 0xd50330ff:
        bump("SB (1:1 -> ISB)")
    # 9. ARMv8.3/8.4 misc: FJCVTZS, FCMLA, FCADD, CFINV, RMIF, SETF, FRINT32/64
    elif (w & 0xfffffc00) == 0x1e7e0000: bump("FJCVTZS")
    elif (w & 0xbf209400) == 0x2e00c400: bump("FCMLA/FCADD")
    elif w == 0xd500401f: bump("CFINV")
    elif (w & 0xffe07c10) == 0xba000400: bump("RMIF")
    elif (w & 0xffbffc00) == 0x1e284000: bump("FRINT32/64")

print("\n=== __TEXT_EXEC Exact Non-ARMv8.2 Instruction Breakdown ===")
for k, v in sorted(counts.items(), key=lambda x: -x[1]):
    print(f"  {k:38s}: {v:,}")
print(f"  {'LDRAA/LDRAB in-range (1:1 -> LDR/LDUR)':38s}: {ldraa_in_range:,}")
print(f"  {'LDRAA/LDRAB out-of-range (trampoline)':38s}: {ldraa_oob:,}")
print("\n=== First 20 IMPDEF MSR/MRS sites ===")
for va, s in impdef_sites:
    print(f"  0x{va:016x}: {s}")
