#!/usr/bin/env python3
"""Relocate every hard-coded 26B131 kernelcache site into another vma2 kernelcache and report what matches.

usage: kc_port_census.py REF_KC TARGET_KC [--json OUT]

REF_KC must be the untranslated 26B131 kernelcache (the site table below holds its addresses); TARGET_KC is
the untranslated kernelcache of the build being ported to (extract_ipsw.py's vma2_raw.img). Read-only.

For each site from the 26B131 tables (malum_xlate.py, inject_el1_shim.py, malum_el1_shim.c, el0_translate.h,
malum_el2.c, build_malum_kext.py) it tries, in order:
  sym      the nearest preceding symbol (unique within its fileset entry) exists in TARGET's same entry:
           same offset from it, and the masked window around the site must match
  sig      a relocation-masked instruction window around the site is unique in TARGET __TEXT_EXEC
  sig2     the same with load/store, add, ldp/stp and mov immediates also masked (an offset changed)
  callers  the containing function is found through its B/BL callers, the data pointers to it or the
           ADRP+ADD that materialize it, each relocated the same way
  neighbour  relative to an already resolved site within 4 KiB
and then checks the site's expected original words at the new address. Data globals are resolved through the
ADRP+ADD/LDR/STR references to them in REF code, relocated the same way and decoded in TARGET. Every
immediate that differs inside a matched window is listed, for review.
"""
from __future__ import annotations

import argparse
import bisect
import json
import struct
import subprocess

import numpy as np

VB = 0xFFFFFE0007004000

# ---------------------------------------------------------------- the 26B131 site tables
# (name, ref VA, kind, expected words or None, source)
# kind: code = patched/hooked instruction(s); func = a function or branch target we call/jump to;
#       data = a global we read/write
SITES = [
    # malum_xlate.py
    ("xlate.fips_hmac_1", 0xFFFFFE0009D25118, "code", [0x35002040], "malum_xlate.py:22 (silent skip on mismatch)"),
    ("xlate.fips_hmac_2", 0xFFFFFE0009D254C8, "code", [0x35000280], "malum_xlate.py:22 (silent skip on mismatch)"),
    ("xlate.fips_hmac_3", 0xFFFFFE0009D254DC, "code", [0x35000200], "malum_xlate.py:22 (silent skip on mismatch)"),
    ("xlate.fairplayiokit_start", 0xFFFFFE0008C62A60, "code", [0xA9BE4FF4], "malum_xlate.py:27 (silent skip)"),
    # inject_el1_shim.py: shim hooks
    ("shim.sleh_sync_ec0_block", 0xFFFFFE000A0A450C, "code", None, "inject_el1_shim.py:30 (10 slots, unchecked)"),
    ("shim.sleh_sync_ret_ok", 0xFFFFFE000A0A4C7C, "func", None, "inject_el1_shim.py:32 (unchecked)"),
    ("shim.sleh_sync_fall", 0xFFFFFE000A0A4534, "func", None, "inject_el1_shim.py:33 (unchecked)"),
    ("shim.pe_fiq_init_mpidr", 0xFFFFFE000A7F7B24, "code", [0xD53800A8], "inject_el1_shim.py:44"),
    ("shim.pe_fiq_init_epilogue", 0xFFFFFE000A7F7C88, "func", None, "inject_el1_shim.py:227 (unchecked)"),
    ("shim.sleh_fiq_iar0", 0xFFFFFE000A0A81B0, "code", [0xD538C814], "inject_el1_shim.py:45"),
    ("shim.sleh_fiq_eoir0", 0xFFFFFE000A0A81D0, "code", [0xD518C834], "inject_el1_shim.py:46"),
    ("shim.sleh_irq", 0xFFFFFE000A0A7E38, "code", [0xD0005EA8], "inject_el1_shim.py:47 (ADRP word)"),
    ("shim.sleh_irq_handleInterrupt", 0xFFFFFE000A0A7E40, "func", None, "inject_el1_shim.py:248 (unchecked)"),
    ("shim.sleh_irq_handled", 0xFFFFFE000A0A7E64, "func", None, "inject_el1_shim.py:249 (unchecked)"),
    ("shim.gicv2_initShared+4", 0xFFFFFE0007FB06CC, "code", None, "inject_el1_shim.py:48 (unchecked)"),
    ("shim.gicv2_initBanked+4", 0xFFFFFE0007FB0730, "code", None, "inject_el1_shim.py:49 (unchecked)"),
    ("shim.csr_bootstrap_zero", 0xFFFFFE000A84A814, "code", [0xB903FA9F], "inject_el1_shim.py:53"),
    ("shim.csr_active_config", 0xFFFFFE000794A3F8, "data", None, "inject_el1_shim.py:52 (unchecked write)"),
    ("shim.text_crypter_start", 0xFFFFFE000966EEA0, "code", [0xD503245F, 0xD503237F, 0xD100C3FF], "inject_el1_shim.py:388"),
    ("shim.text_crypter_timeout", 0xFFFFFE000966EEDC, "code", [0x528003C8], "inject_el1_shim.py:390"),
    ("shim.hw_crypt", 0xFFFFFE00089A88E0, "code", [0xD503245F], "inject_el1_shim.py:416 (checks bti c only)"),
    ("shim.cc_aes_enc_key", 0xFFFFFE000A6B6C30, "func", None, "inject_el1_shim.py:419 (unchecked BL target)"),
    ("shim.cc_aes_enc_cbc", 0xFFFFFE000A6B6850, "func", None, "inject_el1_shim.py:420 (unchecked BL target)"),
    ("shim.cc_aes_dec_key", 0xFFFFFE000A6B6CC4, "func", None, "inject_el1_shim.py:421 (unchecked BL target)"),
    ("shim.cc_aes_dec_cbc", 0xFFFFFE000A6B69F0, "func", None, "inject_el1_shim.py:422 (unchecked BL target)"),
    # a76 cache maintenance
    ("cache.clean_poc_region", 0xFFFFFE0009ECD56C, "code",
     [0xD5033F9F, 0xD2800FE9, 0x8A090002, 0x8A290000, 0x8B020021, 0xD1000421, 0xD347FC21, 0xD50B7E20, 0x91020000],
     "inject_el1_shim.py:449"),
    ("cache.clean_poc_region_nobarrier", 0xFFFFFE0009ECD5B8, "code",
     [0xD2800FE9, 0x8A090002, 0x8A290000, 0x8B020021, 0xD1000421, 0xD347FC21, 0xD50B7E20, 0x91020000],
     "inject_el1_shim.py:452"),
    ("cache.wimg_to_pte", 0xFFFFFE000A082488, "code", [0xAA0003E8, 0xD2800380, 0xF2E00C00, 0x12001D08], "inject_el1_shim.py:455"),
    ("cache.bzero_post_a", 0xFFFFFE000A0A3600, "code", [0x34FFE4B9, 0xAA1503E0], "inject_el1_shim.py:458"),
    ("cache.bzero_post_b", 0xFFFFFE000A0A3640, "code", [0x34FFE2B9, 0x17FFFFF0], "inject_el1_shim.py:459"),
    ("cache.bzero_next", 0xFFFFFE000A0A3294, "func", None, "inject_el1_shim.py:446 (unchecked)"),
    ("cache.pmap_set_cache_attr", 0xFFFFFE000A0924DC, "code", [0x71005B3F, 0x54FFF661, 0x71005ADF, 0x54FFF620], "inject_el1_shim.py:466"),
    ("cache.pmap_batch_cache_attr", 0xFFFFFE000A0925A8, "code", [0x71005AFF, 0x7A560B24, 0x1A9F07E8], "inject_el1_shim.py:470"),
    ("cache.vm_first_phys", 0xFFFFFE0007930150, "data", None, "inject_el1_shim.py:476 (unchecked)"),
    ("cache.vm_last_phys", 0xFFFFFE0007930158, "data", None, "inject_el1_shim.py:477 (unchecked)"),
    ("cache.ptov_table", 0xFFFFFE00078A5110, "data", None, "inject_el1_shim.py:478 (unchecked, + layout)"),
    ("cache.real_phys_size", 0xFFFFFE00078A51D0, "data", None, "inject_el1_shim.py:479 (unchecked)"),
    ("cache.gPhysBase", 0xFFFFFE000796D210, "data", None, "inject_el1_shim.py:480 (unchecked)"),
    ("cache.gVirtBase", 0xFFFFFE0007969508, "data", None, "inject_el1_shim.py:481 (unchecked)"),
    # one_time_patches
    ("otp.gicv2_deferred_ipi_panic", 0xFFFFFE0007FB0574, "code", [0x35000242], "inject_el1_shim.py:655"),
    ("otp.gicv2_cancelDeferredIPI", 0xFFFFFE0007FB1408, "code", None, "inject_el1_shim.py:656 (UNCHECKED write)"),
    ("otp.gicv2m_msi_typer", 0xFFFFFE0008AACA64, "code", [0x36F80468], "inject_el1_shim.py:658"),
    ("otp.pci_ext_find_cap", 0xFFFFFE000952D1B8, "code", [0xB40002C9], "inject_el1_shim.py:660"),
    ("otp.root_hash_auth", 0xFFFFFE0009BCC3EC, "code", [0xD503237F], "inject_el1_shim.py:666 (pacibsp-only check)"),
    ("otp.sealed_snapshot", 0xFFFFFE0009BD431C, "code", [0x360016C0], "inject_el1_shim.py:667"),
    ("otp.trap_ignition_blob", 0xFFFFFE000844C74C, "code", [0xD503237F], "inject_el1_shim.py:669 (pacibsp-only check)"),
    ("otp.cs_validate_page", 0xFFFFFE000A52FE20, "code", [0x340003C0], "inject_el1_shim.py:672"),
    ("otp.waitquiet_ramfile", 0xFFFFFE000A7BD7C0, "code", [0x92800001], "inject_el1_shim.py:674"),
    ("otp.waitquiet_mountroot", 0xFFFFFE000A7E811C, "code", [0xD2958001], "inject_el1_shim.py:675"),
    ("otp.secure_root_name", 0xFFFFFE000A474EDC, "code", [0x940D1D9F], "inject_el1_shim.py:677 (BL word)"),
    ("otp.arv_rootvp", 0xFFFFFE000A475128, "code", [0x35004168], "inject_el1_shim.py:678"),
    ("otp.keystore_secureRoot", 0xFFFFFE00089AE00C, "code", [0xD503237F], "inject_el1_shim.py:680 (pacibsp-only check)"),
    ("otp.avp_late_init", 0xFFFFFE00089A86A8, "code", [0xF0FF52A0], "inject_el1_shim.py:682 (ADRP word)"),
    ("otp.avp_late_init_epilogue", 0xFFFFFE00089A878C, "func", None, "inject_el1_shim.py:682 (unchecked target)"),
    ("otp.xart_seed_call", 0xFFFFFE00089A8B48, "code", [0x52800022], "inject_el1_shim.py:684"),
    ("otp.xart_seed_storage_call", 0xFFFFFE00089A8BDC, "code", [0x52800022], "inject_el1_shim.py:684"),
    ("otp.xart_seed_status_call", 0xFFFFFE00089A8C70, "code", [0x52800022], "inject_el1_shim.py:684"),
    ("otp.xart_locker_call", 0xFFFFFE00089A8D04, "code", [0x52800022], "inject_el1_shim.py:684"),
    ("otp.vp_xart_init_key", 0xFFFFFE0008AAE410, "code", [0x97FFFC78], "inject_el1_shim.py:689 (BL word)"),
    ("otp.vp_xart_load", 0xFFFFFE0008AAE428, "code", [0x97FFFCD0], "inject_el1_shim.py:689 (BL word)"),
    ("otp.vp_xart_save", 0xFFFFFE0008AAE4C8, "code", [0x97FFFD7D], "inject_el1_shim.py:690 (BL word)"),
    ("otp.workloop_owner_guess", 0xFFFFFE000A49EFB0, "code",
     [0x3942CE88, 0x7100151F, 0x54000721, 0xF8498288, 0xF100011F], "inject_el1_shim.py one_time_patches"),
    ("image4.finalize_call", 0xFFFFFE000844379C, "code", [0x94003509], "inject_el1_shim.py IMAGE4_FINALIZE_CALL_VA (BL word)"),
    ("image4.finalize", 0xFFFFFE0008450BC0, "func", None, "inject_el1_shim.py IMAGE4_GATE_CALLEES"),
    ("image4.parse_boot_argn", 0xFFFFFE000A7F6874, "func", None, "inject_el1_shim.py IMAGE4_GATE_CALLEES"),
    ("image4.entangle_nonce", 0xFFFFFE0008451E54, "func", None, "inject_el1_shim.py IMAGE4_ENTANGLE_FN"),
    ("image4.no_aes", 0xFFFFFE0008451F94, "code", [0x52800473, 0xF90003F3], "inject_el1_shim.py IMAGE4_NO_AES_VA"),
    # malum_el1_shim.c compile-time addresses
    ("shimc.phystokv", 0xFFFFFE000A09E740, "func", None, "malum_el1_shim.c:17 (called blind)"),
    ("shimc.g_gicd_va_ptr", 0xFFFFFE000AC7D8F8, "data", None, "malum_el1_shim.c:446 (read blind)"),
    ("shimc.g_gicc_va_ptr", 0xFFFFFE000AC7D900, "data", None, "malum_el1_shim.c:447 (read blind)"),
    ("shimc.rtclock_intr", 0xFFFFFE000A0B17E4, "func", None, "malum_el1_shim.c:559 (called blind)"),
    ("shimc.gInterruptController", 0xFFFFFE000AC7D8D0, "data", None, "malum_el1_shim.c:560 (read blind)"),
    # el0_translate.h arm_context layout witnesses
    ("el0.neon_spill_stp_q0q1_0x140", 0xFFFFFE0009ECE420, "code", None, "el0_translate.h:64 (layout witness)"),
    ("el0.neon_reload_ldp_q0q1_0x140", 0xFFFFFE0009ECEB24, "code", None, "el0_translate.h:65 (layout witness)"),
    # malum_el2.c SMP hand-off flush (physical = 0x43004000 + VA - VB)
    ("el2.ResetHandlerData", 0xFFFFFE0007890000, "data", None, "malum_el2.c:262 (PA, flushed blind)"),
    ("el2.const_boot_args", 0xFFFFFE00078A4C40, "data", None, "malum_el2.c:263 (PA, flushed blind)"),
    ("el2.bootstrap_pagetables", 0xFFFFFE00078A8000, "data", None, "malum_el2.c:264 (PA, flushed blind)"),
    ("el2.cpu_ttep", 0xFFFFFE0007930000, "data", None, "malum_el2.c:265 (PA, flushed blind)"),
    # build_malum_kext.py
    ("kext.bl_IOFindBSDRoot", 0xFFFFFE000A474E8C, "code", [0x940D1847], "build_malum_kext.py:35 (BL word)"),
]

# ---------------------------------------------------------------- Mach-O helpers


def segments(kc: bytes) -> dict[str, tuple[int, int]]:
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", kc, 0)
    p, segs = 32, {}
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", kc, p)
        if cmd == 0x19:
            name, vmaddr, vmsize, _fo, _fs = struct.unpack_from("<16s4Q", kc, p + 8)
            segs[name.rstrip(b"\0").decode()] = (vmaddr, vmsize)
        p += size
    return segs


def fileset_entries(kc: bytes) -> list[tuple[int, int, str]]:
    """(lo, hi, bundle id) for every segment of every fileset entry."""
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", kc, 0)
    p, out = 32, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", kc, p)
        if cmd == 0x80000035:
            _vm, fo, stroff = struct.unpack_from("<QQI", kc, p + 8)
            name = kc[p + stroff:p + size].split(b"\0")[0].decode()
            _, _, _, _, n2, _, _, _ = struct.unpack_from("<8I", kc, fo)
            q = fo + 32
            for _ in range(n2):
                c2, s2 = struct.unpack_from("<2I", kc, q)
                if c2 == 0x19:
                    sn, va, vs, _f, _s = struct.unpack_from("<16s4Q", kc, q + 8)
                    if vs and not sn.startswith(b"__LINKEDIT") and not sn.startswith(b"__LINKINFO"):
                        out.append((va, va + vs, name))
                q += s2
        p += size
    out.sort()
    return out


def load_syms(path: str, entries: list[tuple[int, int, str]]):
    """Text symbols (sorted), and {(bundle, name): addr} for names unique within their bundle."""
    out = subprocess.check_output(["llvm-nm", "-n", "--defined-only", path], text=True)
    los = [e[0] for e in entries]

    def bundle(a: int) -> str:
        i = bisect.bisect_right(los, a) - 1
        return entries[i][2] if i >= 0 and a < entries[i][1] else "?"

    addrs, names, keyed, dup = [], [], {}, set()
    daddrs, dnames = [], []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) != 3 or len(parts[1]) != 1:
            continue
        try:
            a = int(parts[0], 16)
        except ValueError:
            continue
        if parts[1] in "tT":
            addrs.append(a)
            names.append(parts[2])
        elif parts[1] in "sSdDbB":
            daddrs.append(a)
            dnames.append(parts[2])
            continue
        else:
            continue
        key = (bundle(a), parts[2])
        if key in keyed:
            dup.add(key)
        keyed[key] = a
    for d in dup:
        keyed.pop(d, None)
    dorder = sorted(range(len(daddrs)), key=daddrs.__getitem__)
    return addrs, names, keyed, [daddrs[i] for i in dorder], [dnames[i] for i in dorder], bundle


# ---------------------------------------------------------------- instruction masking


def mask_l1(w: np.ndarray) -> np.ndarray:
    """Mask PC-relative immediates (B/BL, ADRP/ADR, B.cond, CBZ/CBNZ, TBZ/TBNZ, LDR literal)."""
    w = w.astype(np.uint32)
    m = w.copy()
    sel = (w & 0x7C000000) == 0x14000000
    m[sel] = w[sel] & 0xFC000000
    sel = (w & 0x1F000000) == 0x10000000
    m[sel] = w[sel] & 0x9F00001F
    sel = (w & 0xFF000010) == 0x54000000
    m[sel] = w[sel] & 0xFF00001F
    sel = (w & 0x7E000000) == 0x34000000
    m[sel] = w[sel] & 0xFF00001F
    sel = (w & 0x7E000000) == 0x36000000
    m[sel] = w[sel] & 0xFFF8001F
    sel = (w & 0x3B000000) == 0x18000000
    m[sel] = w[sel] & 0xFF00001F
    return m


def mask_l2(w: np.ndarray) -> np.ndarray:
    """L1 plus ADD/SUB immediates and load/store unsigned-offset and pre/post/unscaled immediates."""
    m = mask_l1(w)
    sel = (w & 0x1F000000) == 0x11000000  # ADD/SUB (immediate)
    m[sel] = w[sel] & 0xFFC003FF
    sel = (w & 0x3B000000) == 0x39000000  # LDR/STR (unsigned immediate)
    m[sel] = w[sel] & 0xFFC003FF
    sel = (w & 0x3B200000) == 0x38000000  # LDUR/STUR/pre/post
    m[sel] = w[sel] & 0xFFE00FFF
    sel = (w & 0x3A000000) == 0x28000000  # LDP/STP
    m[sel] = w[sel] & 0xFFC07FFF
    sel = (w & 0x1F800000) == 0x12800000  # MOVN/MOVZ/MOVK (constants such as timeouts)
    m[sel] = w[sel] & 0xFFE0001F
    return m


class KC:
    def __init__(self, path: str):
        self.path = path
        self.raw = open(path, "rb").read()
        self.segs = segments(self.raw)
        self.tx_va, self.tx_sz = self.segs["__TEXT_EXEC"]
        self.words = np.frombuffer(self.raw, dtype="<u4", count=len(self.raw) // 4)
        lo = (self.tx_va - VB) // 4
        self.text = self.words[lo: lo + self.tx_sz // 4]
        self.m1 = mask_l1(self.text)
        self.m2 = mask_l2(self.text)
        self.entries = fileset_entries(self.raw)
        (self.sym_addrs, self.sym_names, self.sym_keyed, self.dsym_addrs, self.dsym_names,
         self.bundle) = load_syms(path, self.entries)
        self.dsym_by_name = {}
        for a_, n_ in zip(self.dsym_addrs, self.dsym_names):
            self.dsym_by_name.setdefault(n_, []).append(a_)
        self.fmt = chained_format(self.raw)
        self._ptrs = None

    def w(self, va: int, n: int = 1) -> list[int]:
        return [int(x) for x in self.words[(va - VB) // 4: (va - VB) // 4 + n]]

    def nearest_sym(self, va: int) -> tuple[str, int] | None:
        i = bisect.bisect_right(self.sym_addrs, va) - 1
        if i < 0:
            return None
        return self.sym_names[i], self.sym_addrs[i]

    def ptr_table(self):
        """(file offsets, decoded VA offsets from VB) of every 8-byte chained rebase in __DATA_CONST/__DATA."""
        if self._ptrs is None:
            offs, tgts = [], []
            for seg in ("__DATA_CONST", "__DATA"):
                va, sz = self.segs[seg]
                lo = va - VB
                q = np.frombuffer(self.raw, dtype="<u8", count=sz // 8, offset=lo)
                hi40 = q >> np.uint64(40)
                ok = (q != 0) & (hi40 != np.uint64(0xFFFFFE))
                if self.fmt == 8:
                    t = q & np.uint64(0x3FFFFFFF)
                else:
                    auth = (q >> np.uint64(63)) == 1
                    t = np.where(auth, q & np.uint64(0xFFFFFFFF), q & np.uint64((1 << 43) - 1))
                idx = np.nonzero(ok)[0]
                offs.append(lo + idx.astype(np.int64) * 8)
                tgts.append(t[idx].astype(np.int64))
            self._ptrs = (np.concatenate(offs), np.concatenate(tgts))
        return self._ptrs

    def read_ptr(self, va: int) -> int | None:
        v = struct.unpack_from("<Q", self.raw, va - VB)[0]
        if v == 0:
            return None
        if (v >> 40) == 0xFFFFFE:
            return v
        if self.fmt == 8:
            return VB + (v & 0x3FFFFFFF)
        return VB + (v & (0xFFFFFFFF if v >> 63 else (1 << 43) - 1))


def chained_format(raw: bytes) -> int | None:
    ncmds = struct.unpack_from("<I", raw, 16)[0]
    p = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", raw, p)
        if cmd == 0x80000034:
            fo = struct.unpack_from("<I", raw, p + 8)[0]
            starts = fo + struct.unpack_from("<I", raw, fo + 4)[0]
            n = struct.unpack_from("<I", raw, starts)[0]
            fmts = {struct.unpack_from("<H", raw, starts + so + 6)[0]
                    for so in struct.unpack_from(f"<{n}I", raw, starts + 4) if so}
            return fmts.pop()
        p += size
    return None


def branch_targets(k: KC) -> tuple[np.ndarray, np.ndarray]:
    """(pc offsets from VB, target offsets from VB) of every B/BL in __TEXT_EXEC."""
    w = k.text
    idx = np.nonzero((w & 0x7C000000) == 0x14000000)[0]
    imm = (w[idx] & 0x3FFFFFF).astype(np.int64)
    imm = np.where(imm & (1 << 25), imm - (1 << 26), imm)
    pcs = (k.tx_va - VB) + idx.astype(np.int64) * 4
    return pcs, pcs + imm * 4


def func_start(k: KC, va: int) -> int:
    """Scan back to the nearest PACIBSP (or the BTI C right before it)."""
    i = (va - VB) // 4
    for j in range(i, max(i - 0x800, 0), -1):
        if int(k.words[j]) == 0xD503237F:
            return VB + (j - 1) * 4 if int(k.words[j - 1]) == 0xD503245F else VB + j * 4
    return va


def find_window(k: KC, pat: np.ndarray, level: int) -> list[int]:
    """VAs in k's __TEXT_EXEC where the masked window pat occurs."""
    hay = k.m1 if level == 1 else k.m2
    n = len(pat)
    best_i, best_c = 0, None
    for i in range(0, n, max(1, n // 16)):  # anchor on the rarest of up to 16 sampled words
        c = int(np.count_nonzero(hay == pat[i]))
        if best_c is None or c < best_c:
            best_i, best_c = i, c
        if c == 0:
            return []
    cands = np.nonzero(hay == pat[best_i])[0] - best_i
    cands = cands[(cands >= 0) & (cands + n <= len(hay))]
    return [k.tx_va + int(c) * 4 for c in cands[:20000] if np.array_equal(hay[c: c + n], pat)]


def window_ok(ref: KC, tgt: KC, va: int, cand: int) -> int:
    """1 or 2 if the masked window around va in REF equals the one around cand in TGT (at that level), else 0."""
    idx, cidx = (va - ref.tx_va) // 4, (cand - tgt.tx_va) // 4
    lo, hi = max(idx - 4, 0), idx + 8
    clo = cidx - (idx - lo)
    if clo < 0 or clo + (hi - lo) > len(tgt.m1):
        return 0
    for lvl, rm, tm in ((1, ref.m1, tgt.m1), (2, ref.m2, tgt.m2)):
        if np.array_equal(rm[lo:hi], tm[clo: clo + (hi - lo)]):
            return lvl
    return 0


def func_by_refs(ref: KC, tgt: KC, fva: int, depth: int) -> tuple[int | None, str]:
    """Find function fva in TGT through its callers (B/BL) or the data pointers to it, relocated recursively."""
    pcs, tg = branch_targets(ref)
    news: dict[int, int] = {}
    for pc in pcs[tg == fva - VB][:6]:
        npc, _how, _ = relocate(ref, tgt, VB + int(pc), depth + 1)
        if npc is None:
            continue
        t = branch_target_of(tgt.w(npc)[0], npc)
        if t is not None:
            news[t] = news.get(t, 0) + 1
    if len(news) == 1:
        return next(iter(news)), f"callers {sum(news.values())}"
    offs, tgts = ref.ptr_table()
    for loc in offs[tgts == fva - VB][:6]:
        loc_va = VB + int(loc)
        i = bisect.bisect_right(ref.dsym_addrs, loc_va) - 1
        if i < 0:
            continue
        sname, sva = ref.dsym_names[i], ref.dsym_addrs[i]
        cands = tgt.dsym_by_name.get(sname, [])
        if len(cands) != 1 or len(ref.dsym_by_name.get(sname, [])) != 1 or loc_va - sva > 0x1000:
            continue
        t = tgt.read_ptr(cands[0] + (loc_va - sva))
        if t is not None:
            news[t] = news.get(t, 0) + 1
    if len(news) == 1:
        return next(iter(news)), f"data-ptrs {sum(news.values())}"
    for pc, j in adrp_refs(ref, fva):  # address materialized in code (adrp+add)
        npc, _how, _ = relocate(ref, tgt, pc, depth + 1)
        if npc is not None:
            t = resolve_adrp_at(tgt, npc, j)
            if t is not None:
                news[t] = news.get(t, 0) + 1
    if len(news) == 1:
        return next(iter(news)), f"adrp-refs {sum(news.values())}"
    return None, f"refs-conflict {len(news)}" if news else "no-refs"


def branch_target_of(insn: int, pc: int) -> int | None:
    if (insn & 0x7C000000) != 0x14000000:
        return None
    imm = insn & 0x3FFFFFF
    if imm & (1 << 25):
        imm -= 1 << 26
    return pc + imm * 4


def relocate(ref: KC, tgt: KC, va: int, depth: int = 0) -> tuple[int | None, str, int]:
    """Return (target VA, method, number of candidates)."""
    if not (ref.tx_va <= va < ref.tx_va + ref.tx_sz):
        return None, "not-in-text", 0
    idx = (va - ref.tx_va) // 4
    # 1. symbol anchor (name unique within its bundle, same bundle in TGT)
    ns = ref.nearest_sym(va)
    if ns and va - ns[1] < 0x4000:
        key = (ref.bundle(ns[1]), ns[0])
        if key in ref.sym_keyed and key in tgt.sym_keyed:
            cand = tgt.sym_keyed[key] + (va - ns[1])
            lvl = window_ok(ref, tgt, va, cand)
            if lvl:
                return cand, f"sym{'' if lvl == 1 else '2'}:{ns[0][:60]}+{va - ns[1]:#x}", 1
    # 2. masked signature windows
    for lvl in (1, 2):
        rm = ref.m1 if lvl == 1 else ref.m2
        for before, after in ((12, 20), (6, 10), (24, 40), (48, 80), (2, 6)):
            lo, hi = max(idx - before, 0), min(idx + after, len(rm))
            hits = find_window(tgt, rm[lo:hi], lvl)
            if len(hits) == 1:
                return hits[0] + (idx - lo) * 4, f"sig{'' if lvl == 1 else '2'}[-{before},+{after}]", 1
            if len(hits) > 1 and (before, after) == (48, 80) and lvl == 2:
                break
    # 3. the containing function, found through its callers or the data pointers to it
    if depth < 2:
        fva = func_start(ref, va)
        nf, how = func_by_refs(ref, tgt, fva, depth)
        if nf is not None:
            cand = nf + (va - fva)
            lvl = window_ok(ref, tgt, va, cand)
            if lvl:
                return cand, f"{how}{'' if lvl == 1 else '/L2'} -> func+{va - fva:#x}", 1
            return None, f"{how} -> func {nf:#x} but window differs", 0
    return None, "not-found", 0


def adrp_refs(k: KC, data_va: int, limit: int = 6) -> list[tuple[int, int]]:
    """(pc of the ADRP, index of the consumer insn after it) pairs that resolve to data_va."""
    w = k.text
    is_adrp = (w & 0x9F000000) == 0x90000000
    idxs = np.nonzero(is_adrp)[0]
    pcs = (k.tx_va - VB) + idxs.astype(np.int64) * 4  # offsets from VB (4 KiB aligned)
    immlo = (w[idxs] >> 29) & 3
    immhi = (w[idxs] >> 5) & 0x7FFFF
    imm = ((immhi.astype(np.int64) << 2) | immlo.astype(np.int64))
    imm = np.where(imm & (1 << 20), imm - (1 << 21), imm)
    pages = (pcs & ~0xFFF) + (imm << 12)
    sel = np.nonzero(pages == ((data_va - VB) & ~0xFFF))[0]
    out = []
    for s in sel:
        i = int(idxs[s])
        rd = int(w[i]) & 31
        for j in range(1, 5):
            if i + j >= len(w):
                break
            x = int(w[i + j])
            if decode_pageoff(x, rd) == (data_va & 0xFFF):
                out.append((k.tx_va + i * 4, j))
                break
        if len(out) >= limit:
            break
    return out


def decode_pageoff(x: int, rd: int) -> int | None:
    if (x & 0xFFC00000) == 0x91000000 and ((x >> 5) & 31) == rd:  # add xd, xn, #imm
        return (x >> 10) & 0xFFF
    if (x & 0x3B000000) == 0x39000000 and ((x >> 5) & 31) == rd:  # ldr/str unsigned imm
        size = x >> 30
        if (x >> 26) & 1:  # SIMD&FP
            opc = (x >> 22) & 3
            size = size | ((opc & 2) << 1)
        return ((x >> 10) & 0xFFF) << size
    return None


def resolve_adrp_at(k: KC, pc: int, j: int) -> int | None:
    w = k.w(pc, j + 1)
    a = w[0]
    if (a & 0x9F000000) != 0x90000000:
        return None
    imm = (((a >> 5) & 0x7FFFF) << 2) | ((a >> 29) & 3)
    if imm & (1 << 20):
        imm -= 1 << 21
    page = (pc & ~0xFFF) + (imm << 12)
    off = decode_pageoff(w[j], a & 31)
    return None if off is None else page + off


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("ref")
    ap.add_argument("tgt")
    ap.add_argument("--json")
    a = ap.parse_args()
    ref, tgt = KC(a.ref), KC(a.tgt)
    print(f"REF {a.ref}: __TEXT_EXEC {ref.tx_va:#x}+{ref.tx_sz:#x}, {len(ref.sym_addrs)} text syms, ptr fmt {ref.fmt}")
    print(f"TGT {a.tgt}: __TEXT_EXEC {tgt.tx_va:#x}+{tgt.tx_sz:#x}, {len(tgt.sym_addrs)} text syms")
    rows = []
    for name, va, kind, expect, src in SITES:
        row = {"name": name, "ref": hex(va), "kind": kind, "src": src}
        if kind == "data":
            refs, delta = adrp_refs(ref, va), 0
            while not refs and delta < 0x40:  # a member reached through its struct's base
                delta += 8
                refs = adrp_refs(ref, va - delta)
            news = {}
            for pc, j in refs:
                npc, how, _ = relocate(ref, tgt, pc)
                if npc is None:
                    continue
                d = resolve_adrp_at(tgt, npc, j)
                if d is not None:
                    news[d + delta] = news.get(d + delta, 0) + 1
            if not refs:
                row.update(status="NO-REFS", new=None, method="adrp")
            elif not news:
                row.update(status="NOT-FOUND", new=None, method=f"adrp x{len(refs)}")
            elif len(news) == 1:
                d = next(iter(news))
                row.update(status="FOUND", new=hex(d), method=f"adrp {news[d]}/{len(refs)} refs")
            else:
                row.update(status="CONFLICT", new=str({hex(k): v for k, v in news.items()}), method="adrp")
        else:
            new, how, n = relocate(ref, tgt, va)
            row.update(method=how, new=hex(new) if new else None)
            if new is None:
                row["status"] = "AMBIGUOUS" if n > 1 else "NOT-FOUND"
            else:
                exp = expect if expect is not None else ref.w(va, 1)
                got = tgt.w(new, len(exp))
                if got == list(exp):
                    row["status"] = "MATCH"
                elif np.array_equal(mask_l1(np.array(got, dtype=np.uint32)), mask_l1(np.array(exp, dtype=np.uint32))):
                    row["status"] = "MATCH-RELOC"  # same instruction, PC-relative immediate differs
                else:
                    row["status"] = "DIFFERS"
                    row["got"] = [hex(x) for x in got]
        rows.append(row)

    # second pass: unresolved code/func sites relative to a resolved neighbour (same function cluster)
    resolved = [(int(r["ref"], 16), int(r["new"], 16)) for r in rows
                if r["kind"] != "data" and r.get("new") and r["status"].startswith("MATCH")]
    for r in rows:
        if r["kind"] == "data" or r.get("new"):
            continue
        va = int(r["ref"], 16)
        for rv, nv in sorted(resolved, key=lambda t: abs(t[0] - va)):
            if abs(rv - va) > 0x1000:
                break
            cand = nv + (va - rv)
            lvl = window_ok(ref, tgt, va, cand)
            if lvl:
                r.update(new=hex(cand), status="MATCH", method=f"neighbour {rv:#x}{'' if lvl == 1 else '/L2'}")
                break

    # derived expectations: csr_bootstrap stores to csr_active_config's page offset
    by = {r["name"]: r for r in rows}
    cb, ca = by.get("shim.csr_bootstrap_zero"), by.get("shim.csr_active_config")
    if cb and ca and cb["status"] == "DIFFERS" and ca.get("new"):
        got = tgt.w(int(cb["new"], 16))[0]
        want = (0xB903FA9F & ~(0xFFF << 10)) | (((int(ca["new"], 16) & 0xFFF) // 4) << 10)
        if (got & ~(31 << 5)) == (want & ~(31 << 5)):
            cb.update(status="MATCH-DERIVED", method=cb["method"] + f" (str wzr,[x,#{int(ca['new'], 16) & 0xFFF:#x}])")

    # what changed inside the matched windows (immediates under the L1 mask = struct/stack offsets)
    for r in rows:
        if r["kind"] == "data" or not r.get("new"):
            continue
        va, nv = int(r["ref"], 16), int(r["new"], 16)
        rw, tw = ref.w(va - 16, 12), tgt.w(nv - 16, 12)
        rm, tm = mask_l1(np.array(rw, dtype=np.uint32)), mask_l1(np.array(tw, dtype=np.uint32))
        d = [f"{(i - 4) * 4:+#x}:{rw[i]:08x}->{tw[i]:08x}" for i in range(12) if rm[i] != tm[i]]
        if d:
            r["imm_changes"] = d

    for r in rows:
        extra = f"  imm: {' '.join(r['imm_changes'])}" if r.get("imm_changes") else ""
        print(f"  {r['status']:13s} {r['name']:36s} {r['ref']} -> {r['new'] or '-':20s} {r['method']}{extra}")
    # Malum's own regions live in FairPlayIOKit's dead body: shift them with the kext
    regions = {"SHIM_VA": (0xFFFFFE0008D80000, 0x8000), "KEXT_RO": (0xFFFFFE0008D00000, 0x40000),
               "KEXT_RX2": (0xFFFFFE0008D40000, 0x2F000), "ADDON_SLOT": (0xFFFFFE0008D6F000, 0x10000),
               "KEXT_RX": (0xFFFFFE0008D88000, 0x6F000), "KEXT_RW": (0xFFFFFE000AD1E000, 0x6000)}
    rsegs = {(lo, hi): None for lo, hi, n in ref.entries if n == "com.apple.driver.FairPlayIOKit"}
    tsegs = [(lo, hi) for lo, hi, n in tgt.entries if n == "com.apple.driver.FairPlayIOKit"]
    plan = {}
    for name, (rva, size) in regions.items():
        rs = [s for s in rsegs if s[0] <= rva and rva + size <= s[1]]
        if not rs:
            plan[name] = "ref region not inside a FairPlayIOKit segment"
            continue
        rlo, rhi = rs[0]
        ts = [s for s in tsegs if s[1] - s[0] == rhi - rlo]
        if len(ts) != 1:
            plan[name] = "no same-size FairPlayIOKit segment in target"
            continue
        tlo, thi = ts[0]
        align = 0x4000 if name != "KEXT_RW" else 0x2000
        delta = (tlo - rlo) & ~(align - 1)
        nva = rva + delta
        ok = tlo <= nva and nva + size <= thi
        plan[name] = f"{nva:#x} (+{delta:#x}) {'fits' if ok else 'DOES NOT FIT'} in {tlo:#x}..{thi:#x}"
    # not in FairPlayIOKit: the padding after the last kext's __DATA, checked by build_malum_kext.py
    plan["KEXT_RW2"] = "padding at the end of __DATA: build_malum_kext.py check_kernelcache_room() checks it"
    rtx = [s for s in rsegs if ref.tx_va <= s[0] < ref.tx_va + ref.tx_sz]
    ttx = [s for s in tsegs if tgt.tx_va <= s[0] < tgt.tx_va + tgt.tx_sz]
    if rtx and ttx and rtx[0][1] - rtx[0][0] == ttx[0][1] - ttx[0][0]:
        a0, b0 = (rtx[0][0] - ref.tx_va) // 4, (ttx[0][0] - tgt.tx_va) // 4
        n = (rtx[0][1] - rtx[0][0]) // 4
        same = int(np.count_nonzero(ref.m1[a0:a0 + n] == tgt.m1[b0:b0 + n]))
        plan["FairPlayIOKit __TEXT_EXEC identical (L1-masked words)"] = f"{same}/{n}"
    def entry_pc(k: KC) -> int | None:
        _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", k.raw, 0)
        p = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<2I", k.raw, p)
            if cmd == 0x5:  # LC_UNIXTHREAD: flavor, count, then arm_thread_state64 (x0..x28, fp, lr, sp, pc)
                return struct.unpack_from("<Q", k.raw, p + 16 + 32 * 8)[0]
            p += size
        return None
    re_, te_ = entry_pc(ref), entry_pc(tgt)
    if re_ is not None and te_ is not None:
        nre, how, _ = relocate(ref, tgt, re_)
        plan["KERNEL_ENTRY (malum_el2.c:25)"] = (f"ref {re_:#x}, LC_UNIXTHREAD {te_:#x}, relocated {nre and hex(nre)} "
                                                 f"({'agree' if nre == te_ else 'DISAGREE'})")
    img = max(va + sz for va, sz in tgt.segs.values()) - VB
    room = 0x48200000 - 0x43004000  # malum_pack.py KC_PA .. DT_PA
    plan["IMAGE SIZE (malum_pack KC_PA..DT_PA)"] = f"{img:#x} of {room:#x} ({room - img:#x} spare)"
    print("REGIONS")
    for k_, v_ in plan.items():
        print(f"  {k_:10s} {v_}")

    counts = {}
    for r in rows:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print("SUMMARY", json.dumps(counts, sort_keys=True))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"ref": a.ref, "tgt": a.tgt, "rows": rows, "counts": counts, "regions": plan}, f, indent=1)


if __name__ == "__main__":
    main()
