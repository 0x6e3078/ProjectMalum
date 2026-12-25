"""WPA3-Personal against an access point written here from the standard, sharing no code with the driver.

Fixed values: IEEE 802.11 annex J.4 (WPA2 key from a password) and J.10 (SAE, group 19), RFC 4493 (AES-CMAC),
RFC 3394 (key wrap).
"""

from __future__ import annotations

import hashlib
import hmac
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from test_wifi_native import KEXT, TESTS, _compiler

P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
B = 0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B
Point = tuple[int, int] | None

PASSWORD = b"mekmitasdigoat"
SSID = b"byteme"
STA = bytes.fromhex("4d3f2fffe387")
AP = bytes.fromhex("a5d8aa958e3c")
RSN_AP = bytes.fromhex("301a0100000fac040100000fac040100000fac08c0000000000fac06")
RSN_MIXED = bytes.fromhex("30180100000fac040100000fac040200000fac02000fac088000")
RSN_STA = bytes.fromhex("30140100000fac040100000fac040100000fac08c000")
RSNXE = bytes.fromhex("f40120")


def mac(key: bytes, *parts: bytes) -> bytes:
    return hmac.new(key, b"".join(parts), hashlib.sha256).digest()


def kdf(key: bytes, label: str, context: bytes, bits: int) -> bytes:
    out, i = b"", 1
    while len(out) * 8 < bits:
        out += mac(key, i.to_bytes(2, "little"), label.encode(), context, bits.to_bytes(2, "little"))
        i += 1
    return out[: bits // 8]


def add(a: Point, b: Point) -> Point:
    if a is None or b is None:
        return b if a is None else a
    if a[0] == b[0]:
        if (a[1] + b[1]) % P == 0:
            return None
        slope = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P)
    else:
        slope = (b[1] - a[1]) * pow(b[0] - a[0], -1, P)
    x = (slope * slope - a[0] - b[0]) % P
    return x, (slope * (a[0] - x) - a[1]) % P


def times(k: int, a: Point) -> Point:
    out: Point = None
    while k:
        if k & 1:
            out = add(out, a)
        a, k = add(a, a), k >> 1
    return out


def rhs(x: int) -> int:
    return (x * x * x - 3 * x + B) % P


def root(v: int) -> int | None:
    r = pow(v, (P + 1) // 4, P)
    return r if r * r % P == v else None


def enc(a: Point) -> bytes:
    assert a is not None
    return a[0].to_bytes(32, "big") + a[1].to_bytes(32, "big")


def macs(a: bytes, b: bytes) -> bytes:
    return max(a, b) + min(a, b)


def pwe_loop(password: bytes) -> Point:
    for counter in range(1, 256):
        seed = mac(macs(STA, AP), password, bytes([counter]))
        x = int.from_bytes(kdf(seed, "SAE Hunting and Pecking", P.to_bytes(32, "big"), 256), "big")
        if x < P and (y := root(rhs(x))) is not None:
            return x, y if y & 1 == seed[-1] & 1 else P - y
    raise AssertionError


def sswu(u: int) -> Point:
    z = P - 10
    t = (z * z * pow(u, 4, P) + z * u * u) % P
    x = (B * pow(z * (P - 3), -1, P) if t == 0 else B * pow(3, -1, P) * (1 + pow(t, -1, P))) % P
    if root(rhs(x)) is None:
        x = z * u * u * x % P
    y = root(rhs(x))
    assert y is not None
    return x, y if y & 1 == u & 1 else P - y


def pt(password: bytes, ssid: bytes) -> Point:
    seed, out = mac(ssid, password), None
    for part in (b"1", b"2"):
        info = b"SAE Hash to Element u" + part + b" P" + part
        t1 = mac(seed, info, b"\1")
        wide = t1 + mac(seed, t1, info, b"\2")
        out = add(out, sswu(int.from_bytes(wide[:48], "big") % P))
    return out


def pwe_hash(password: bytes, ssid: bytes) -> Point:
    val = int.from_bytes(mac(bytes(32), macs(STA, AP)), "big") % (N - 1) + 1
    return times(val, pt(password, ssid))


SBOX = [0x63] * 256
_p = _q = 1
while True:
    _p ^= (_p << 1) ^ (0x11B if _p & 0x80 else 0)
    for _s in (1, 2, 4):
        _q ^= _q << _s & 0xFF
    _q ^= 0x09 if _q & 0x80 else 0
    SBOX[_p] = _q ^ 0x63
    for _s in (1, 2, 3, 4):
        SBOX[_p] ^= (_q << _s | _q >> 8 - _s) & 0xFF
    if _p == 1:
        break


def aes(key: bytes, block: bytes) -> bytes:
    def dbl(v: int) -> int:
        return v << 1 ^ (0x11B if v & 0x80 else 0)

    w, rcon = [list(key[i : i + 4]) for i in range(0, 16, 4)], 1
    for i in range(4, 44):
        t = w[-1]
        if i % 4 == 0:
            t = [SBOX[t[1]] ^ rcon, SBOX[t[2]], SBOX[t[3]], SBOX[t[0]]]
            rcon = dbl(rcon)
        w.append([a ^ b for a, b in zip(w[i - 4], t, strict=True)])
    s = [a ^ b for a, b in zip(block, sum(w[:4], []), strict=True)]
    for r in range(1, 11):
        s = [SBOX[s[(i + 4 * (i % 4)) % 16]] for i in range(16)]
        if r < 10:
            mixed = []
            for c in range(0, 16, 4):
                q = s[c : c + 4]
                mixed += [dbl(q[i]) ^ dbl(q[i - 3]) ^ q[i - 3] ^ q[i - 2] ^ q[i - 1] for i in range(4)]
            s = mixed
        s = [a ^ b for a, b in zip(s, sum(w[4 * r : 4 * r + 4], []), strict=True)]
    return bytes(s)


def cmac(key: bytes, data: bytes) -> bytes:
    def dbl(v: int) -> int:
        return (v << 1 ^ (0x87 if v >> 127 else 0)) & (1 << 128) - 1

    k = dbl(int.from_bytes(aes(key, bytes(16)), "big"))
    blocks = [data[i : i + 16] for i in range(0, len(data), 16)] or [b""]
    if len(blocks[-1]) < 16:
        k, blocks[-1] = dbl(k), (blocks[-1] + b"\x80").ljust(16, b"\0")
    x = 0
    for i, b in enumerate(blocks):
        x ^= int.from_bytes(b, "big") ^ (k if i == len(blocks) - 1 else 0)
        x = int.from_bytes(aes(key, x.to_bytes(16, "big")), "big")
    return x.to_bytes(16, "big")


def wrap(kek: bytes, data: bytes) -> bytes:
    r, a = [data[i : i + 8] for i in range(0, len(data), 8)], b"\xa6" * 8
    for t in range(6 * len(r)):
        b = aes(kek, a + r[t % len(r)])
        a, r[t % len(r)] = (int.from_bytes(b[:8], "big") ^ t + 1).to_bytes(8, "big"), b[8:]
    return a + b"".join(r)


class AccessPoint:
    def __init__(self, password: bytes, hashed: bool, ask_token: bytes = b"") -> None:
        self.hashed, self.token = hashed, ask_token
        self.pwe = pwe_hash(password, SSID) if hashed else pwe_loop(password)
        self.rand, mask = (int.from_bytes(os.urandom(32), "big") % (N - 2) + 2 for _ in range(2))
        element = times(N - mask, self.pwe)
        self.own = ((self.rand + mask) % N).to_bytes(32, "big") + enc(element)

    def commit(self, frame: bytes) -> bytes:
        status = 126 if self.hashed else 0
        assert frame[:8] == b"\3\0\1\0" + status.to_bytes(2, "little") + b"\x13\0", frame[:8].hex()
        body = frame[8:]
        if self.token:
            container = bytes([255, len(self.token) + 1, 93]) + self.token
            if len(body) == 96:
                return b"\3\0\1\0\x4c\0\x13\0" + (container if self.hashed else self.token)
            if self.hashed:
                assert body[96:] == container
                body = body[:96]
            else:
                assert body[: len(self.token)] == self.token
                body = body[len(self.token) :]
        assert len(body) == 96
        self.peer = body
        element = int.from_bytes(body[32:64], "big"), int.from_bytes(body[64:], "big")
        assert rhs(element[0]) == element[1] ** 2 % P
        scalar = int.from_bytes(body[:32], "big")
        shared = times(self.rand, add(times(scalar, self.pwe), element))
        total = ((scalar + int.from_bytes(self.own[:32], "big")) % N).to_bytes(32, "big")
        keys = kdf(mac(bytes(32), enc(shared)[:32]), "SAE KCK and PMK", total, 512)
        self.kck, self.pmk, self.pmkid = keys[:32], keys[32:], total[:16]
        return frame[:8] + self.own

    def confirm(self, frame: bytes) -> bytes | None:
        assert frame[:6] == b"\3\0\2\0\0\0" and len(frame) == 40
        if frame[8:] != mac(self.kck, frame[6:8], self.peer, self.own):
            return None
        return b"\3\0\2\0\0\0\1\0" + mac(self.kck, b"\1\0", self.own, self.peer)

    # The 4-way handshake, AKM 8.
    def key_frame(self, info: int, replay: int, data: bytes, kck: bytes = b"") -> bytes:
        body = b"\2" + info.to_bytes(2, "big") + b"\0\x10" + replay.to_bytes(8, "big") + self.anonce
        body += bytes(16 + 8 + 8 + 16) + len(data).to_bytes(2, "big") + data
        frame = b"\2\3" + len(body).to_bytes(2, "big") + body
        if kck:
            frame = frame[:81] + cmac(kck, frame) + frame[97:]
        return STA + AP + b"\x88\x8e" + frame

    def message1(self) -> bytes:
        self.anonce = os.urandom(32)
        return self.key_frame(0x0088, 1, b"\xdd\x14\0\x0f\xac\4" + self.pmkid)

    def message3(self, message2: bytes, ies: bytes, own_ies: bytes, igtk: bytes) -> bytes:
        assert message2[:14] == AP + STA + b"\x88\x8e" and message2[19:21] == b"\1\x08"
        snonce, eapol = message2[31:63], message2[14:]
        context = min(STA, AP) + max(STA, AP) + min(snonce, self.anonce) + max(snonce, self.anonce)
        ptk = kdf(self.pmk, "Pairwise key expansion", context, 384)
        self.ptk_kck, self.kek, self.tk = ptk[:16], ptk[16:32], ptk[32:]
        self.check(message2)
        assert eapol[99:] == ies, eapol[99:].hex()
        self.gtk = os.urandom(16)
        return self.key_frame(0x13C8, 2, self.wrapped(own_ies, igtk), self.ptk_kck)

    def wrapped(self, ies: bytes, igtk: bytes) -> bytes:
        data = ies + b"\xdd\x16\0\x0f\xac\1\1\0" + self.gtk
        if igtk:
            data += b"\xdd\x1c\0\x0f\xac\x09\4\0" + bytes(range(1, 7)) + igtk
        if len(data) % 8:
            data = (data + b"\xdd").ljust(len(data) + 8 - len(data) % 8, b"\0")
        return wrap(self.kek, data)

    def check(self, frame: bytes) -> None:
        eapol = frame[14:]
        assert eapol[81:97] == cmac(self.ptk_kck, eapol[:81] + bytes(16) + eapol[97:])


class Authenticator:
    """The access point's side of the 4-way and group handshakes, for WPA2 (AKM 2) or SAE (AKM 8)."""

    def __init__(self, pmk: bytes, sae: bool) -> None:
        self.pmk, self.sae = pmk, sae
        self.gtk = os.urandom(16)

    def frame(self, info: int, replay: int, anonce: bytes, data: bytes = b"", kck: bytes = b"") -> bytes:
        body = b"\2" + (info | (0 if self.sae else 2)).to_bytes(2, "big") + b"\0\x10"
        body += replay.to_bytes(8, "big") + anonce + bytes(16 + 8 + 8 + 16)
        body += len(data).to_bytes(2, "big") + data
        eapol = b"\2\3" + len(body).to_bytes(2, "big") + body
        if kck:
            eapol = eapol[:81] + self.mic(kck, eapol) + eapol[97:]
        return STA + AP + b"\x88\x8e" + eapol

    def mic(self, kck: bytes, eapol: bytes) -> bytes:
        return cmac(kck, eapol) if self.sae else hmac.new(kck, eapol, hashlib.sha1).digest()[:16]

    def signed_by(self, kck: bytes, frame: bytes) -> bool:
        eapol = frame[14:]
        return eapol[81:97] == self.mic(kck, eapol[:81] + bytes(16) + eapol[97:])

    def ptk(self, anonce: bytes, message2: bytes) -> tuple[bytes, bytes, bytes]:
        snonce = message2[31:63]
        context = min(STA, AP) + max(STA, AP) + min(snonce, anonce) + max(snonce, anonce)
        if self.sae:
            out = kdf(self.pmk, "Pairwise key expansion", context, 384)
        else:
            label = b"Pairwise key expansion\0"
            out = b"".join(
                hmac.new(self.pmk, label + context + bytes([i]), hashlib.sha1).digest() for i in range(3)
            )[:48]
        return out[:16], out[16:32], out[32:]

    def key_data(self, kek: bytes, ies: bytes) -> bytes:
        data = ies + b"\xdd\x16\0\x0f\xac\1\1\0" + self.gtk
        if len(data) % 8:
            data = (data + b"\xdd").ljust(len(data) + 8 - len(data) % 8, b"\0")
        return wrap(kek, data)

    def message3(self, keys: tuple[bytes, bytes, bytes], anonce: bytes, replay: int) -> bytes:
        ies = RSN_AP + RSNXE if self.sae else RSN_AP
        return self.frame(0x13C8, replay, anonce, self.key_data(keys[1], ies), keys[0])

    def group(self, keys: tuple[bytes, bytes, bytes], replay: int) -> bytes:
        return self.frame(0x1380, replay, bytes(32), self.key_data(keys[1], b""), keys[0])


class TestWifiSae(unittest.TestCase):
    _tmp: tempfile.TemporaryDirectory[str]
    _exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls._exe = Path(cls._tmp.name) / "sae"
        sources = [TESTS / "wifi_sae_driver.cpp", KEXT / "wifi_native_sae.cpp", KEXT / "wifi_native_wpa2.cpp"]
        generate = [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", cls._tmp.name]
        subprocess.run(generate, capture_output=True, check=True)
        flags = ["-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(KEXT), "-I", cls._tmp.name]
        proc = subprocess.run(
            [cxx, *flags, *map(str, sources), "-o", str(cls._exe)], capture_output=True, text=True, check=False
        )
        if proc.returncode:
            cls._tmp.cleanup()
            raise AssertionError(proc.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def setUp(self) -> None:
        self.driver = subprocess.Popen([self._exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def tearDown(self) -> None:
        self.driver.communicate()
        self.assertEqual(self.driver.returncode, 0)

    def ask(self, command: str, *args: bytes) -> list[str]:
        assert self.driver.stdin and self.driver.stdout
        self.driver.stdin.write(" ".join([command, *(a.hex() or "-" for a in args)]) + "\n")
        self.driver.stdin.flush()
        return self.driver.stdout.readline().split()

    def start(self, hashed: bool, password: bytes = PASSWORD, random: bytes = b"") -> bytes:
        random = random or os.urandom(640)
        return bytes.fromhex(self.ask("start", password, SSID, STA, AP, bytes([hashed]), random)[0])

    def test_reference_matches_published_values(self) -> None:
        self.assertEqual(
            enc(pt(PASSWORD + b"psk4internet", SSID)).hex(),
            "b6e38c98750c684b5d17c3d8c9a4100b39931279187ca6cced5f37ef46ddfa97"
            "5687e972e50f73e3898861e7edad21bea7d5f622df88243bb804920ae8e647fa",
        )
        key = bytes.fromhex("2b7e151628aed2a6abf7158809cf4f3c")
        text = bytes.fromhex(
            "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411"
        )
        for size, tag in (
            (0, "bb1d6929e95937287fa37d129b756746"),
            (16, "070a16b46b4d4144f79bdd9dd04a287c"),
            (40, "dfa66747de9ae63030ca32611497c827"),
        ):
            self.assertEqual(cmac(key, text[:size]).hex(), tag)
            self.assertEqual(self.ask("cmac", key, text[:size]), [tag])
        self.assertEqual(
            wrap(bytes(range(16)), bytes.fromhex("00112233445566778899aabbccddeeff")).hex(),
            "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5",
        )

    def test_published_exchange(self) -> None:
        rand = bytes.fromhex("992465fd3daa3c60aa6565b7f62a2a7f2e12dd12f198faf4fbed89d7ff1ace94")
        mask = bytes.fromhex("9507a90f777a044d6a0830b91ea3d5dd70bece44e1acffb86983b5e1bf9fb322")
        commit = self.start(False, random=rand + mask)
        self.assertEqual(
            commit.hex(),
            "03000100000013002e2c0f0db52440ad146d967114ce005ce1eab0aa2c2e5c2871b774f6c2575c65"
            "d5ad9e00829707aa36ba8b859738fc961d08243505f47c035376d7ac4bc8d7b95083bf43827d0fc3"
            "1ed778dd3671fd21a46d1091d64b6f9a1e1272621325dbe1",
        )
        peer = bytes.fromhex(
            "0300010000001300591b96f3397fb945100848e7b550543b6720d88337ee93fc49fd6df7e08b5223"
            "e71b9bb048d3873f20556953a96c91536fd8ee6ca9b4a68a148b056a909be03e83ae208f60f8ef55"
            "37858074db06687032399862999b511e0a1552a5fea317c2"
        )
        step, status, confirm = self.ask("input", peer)
        self.assertEqual((step, status), ("1", "0"))
        kck = bytes.fromhex("1e733f6d9bd53256287304338831b09a39406d121017073a5c30db36f36cb81a")
        self.assertEqual(bytes.fromhex(confirm)[8:], mac(kck, b"\1\0", commit[8:], peer[8:]))
        self.assertEqual(
            self.ask("keys"),
            [
                "4e4dfab1a2dd8ac1a91790f953faaa452ae5c6873ab75b63605ba663f8a7fe59",
                "8747a600eea3f9f22475df58ca1e5498",
            ],
        )

    def test_published_hash_to_element(self) -> None:
        # This example has other addresses and a password identifier, which is hashed right after the password.
        own, peer = bytes.fromhex("00095b66ec1e"), bytes.fromhex("000b6bd90246")
        self.assertEqual(
            self.ask("hash", PASSWORD + b"psk4internet", own, peer, SSID),
            [
                "c93049b9e64000f848201649e999f2b5c22dea69b5632c9df4d633b8aa1f6c1e"
                "73634e94b53d82e7383a8d258199d9dc1a5ee8269d060382ccbf33e614ff59a0"
            ],
        )

    def test_wpa2_key_from_password(self) -> None:
        for password, ssid, key in (
            (b"password", b"IEEE", "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"),
            (
                b"ThisIsAPassword",
                b"ThisIsASSID",
                "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af",
            ),
            (
                b"a" * 32,
                b"Z" * 32,
                "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62",
            ),
        ):
            self.assertEqual(self.ask("wpa2key", password, ssid), ["1", "0", key])
        for size in (8, 63):
            password = os.urandom(size)
            key = hashlib.pbkdf2_hmac("sha1", password, SSID, 4096, 32).hex()
            self.assertEqual(self.ask("wpa2key", password, SSID), ["1", "0", key])
        # WPA3 allows other lengths, WPA2 does not. The password stays what it was.
        for size in (7, 64):
            password = os.urandom(size)
            self.assertEqual(self.ask("wpa2key", password, SSID), ["0", "1", password.hex()])

    def test_password_points(self) -> None:
        for i in range(12):
            password = os.urandom(8 + 5 * i)
            self.assertEqual(self.ask("loop", password, STA, AP), [enc(pwe_loop(password)).hex()])
            self.assertEqual(self.ask("hash", password, STA, AP, SSID), [enc(pwe_hash(password, SSID)).hex()])

    def exchange(self, ap: AccessPoint, hashed: bool, password: bytes = PASSWORD) -> list[str]:
        answer = ap.commit(self.start(hashed, password))
        step, _, frame = self.ask("input", answer)
        if ap.token:
            self.assertEqual(step, "1")
            step, _, frame = self.ask("input", ap.commit(bytes.fromhex(frame)))
        self.assertEqual(step, "1")
        last = ap.confirm(bytes.fromhex(frame))
        if last is None:
            return ["rejected"]
        # A lost confirm is repeated with a new counter, and the access point takes that one too.
        again = bytes.fromhex(self.ask("repeat")[0])
        self.assertEqual(again[6:8], b"\2\0")
        self.assertIsNotNone(ap.confirm(again))
        return self.ask("input", last)

    def test_exchange(self) -> None:
        for hashed in (False, True):
            for token in (b"", os.urandom(32)):
                with self.subTest(hashed=hashed, token=bool(token)):
                    ap = AccessPoint(PASSWORD, hashed, token)
                    self.assertEqual(self.exchange(ap, hashed)[0], "2")
                    self.assertEqual(self.ask("keys"), [ap.pmk.hex(), ap.pmkid.hex()])

    def test_refusals(self) -> None:
        for hashed in (False, True):
            self.assertEqual(self.exchange(AccessPoint(b"another password", hashed), hashed), ["rejected"])
            # An access point that does not know the password cannot make a confirm we accept.
            ap = AccessPoint(PASSWORD, hashed)
            self.ask("input", ap.commit(self.start(hashed)))
            self.assertEqual(self.ask("input", b"\3\0\2\0\0\0\1\0" + bytes(32)), ["3", "15", "-"])

            ap = AccessPoint(PASSWORD, hashed)
            commit = self.start(hashed)
            good = ap.commit(commit)
            self.assertEqual(self.ask("input", commit)[0], "0")  # Our own frame coming back.
            self.assertEqual(self.ask("input", b"\3\0\2\0\0\0" + bytes(34))[0], "0")  # Confirm too early.
            self.assertEqual(self.ask("input", good[:-1])[0], "3")
            for bad in (
                bytes(32) + good[40:],  # scalar 0
                bytes(31) + b"\1" + good[40:],
                N.to_bytes(32, "big") + good[40:],
                good[8:40] + bytes(64),  # not on the curve
                good[8:72] + P.to_bytes(32, "big"),
                good[8:-1] + bytes([good[-1] ^ 1]),
            ):
                self.start(hashed)
                self.assertEqual(self.ask("input", good[:8] + bad)[0], "3")
            self.start(hashed)
            self.assertEqual(self.ask("input", b"\3\0\1\0\x4d\0\x13\0")[:2], ["3", "77"])
            self.start(hashed)
            other = b"\0\0" if hashed else b"\x7e\0"  # The access point used the other method.
            self.assertEqual(self.ask("input", good[:4] + other + good[6:])[0], "3")
            self.start(hashed)  # An access point that keeps asking for tokens.
            token = bytes([255, 5, 93]) + b"abcd" if hashed else b"abcd"
            steps = [self.ask("input", b"\3\0\1\0\x4c\0\x13\0" + token)[0] for _ in range(4)]
            self.assertEqual(steps, ["1", "1", "1", "3"])

    def test_handshake(self) -> None:
        for rsn, rsnxe in ((RSN_AP, RSNXE), (RSN_AP, b""), (RSN_MIXED, RSNXE)):
            with self.subTest(rsn=rsn.hex(), rsnxe=rsnxe.hex()):
                ap, igtk, sent = AccessPoint(PASSWORD, False), os.urandom(16), RSN_STA + rsnxe
                self.exchange(ap, False)
                self.assertEqual(self.ask("arm", ap.pmk, AP, STA, rsn, rsnxe, sent), ["1"])
                action, reply, *_ = self.ask("eapol", ap.message1())
                self.assertEqual(action, "1")
                third = ap.message3(bytes.fromhex(reply), sent, rsn + rsnxe, igtk)
                # A changed bit anywhere is noticed, and a network element that differs from the beacon as well.
                self.assertEqual(self.ask("eapol", third[:-1] + bytes([third[-1] ^ 1]))[0], "4")
                forged = ap.key_frame(0x13C8, 2, ap.wrapped(RSN_STA + rsnxe, igtk), ap.ptk_kck)
                self.assertEqual(self.ask("eapol", forged)[0], "4")
                action, reply, tk, *keys = self.ask("eapol", third)
                self.assertEqual([action, tk], ["2", ap.tk.hex()])
                self.assertEqual(keys, [ap.gtk.hex(), "1", igtk.hex(), "4", "010203040506"])
                fourth = bytes.fromhex(reply)
                ap.check(fourth)
                self.assertEqual(fourth[19:21], b"\3\x08")
                self.assertEqual(self.ask("eapol", third)[0], "0")  # Replayed.
                # Sent again with a new counter: answered, with the same pairwise key.
                again = ap.key_frame(0x13C8, 3, ap.wrapped(rsn + rsnxe, igtk), ap.ptk_kck)
                self.assertEqual(self.ask("eapol", again)[0:3:2], ["2", ap.tk.hex()])
                self.assertEqual(self.ask("eapol", third)[0], "0")  # An older counter.

                ap.gtk, igtk = os.urandom(16), os.urandom(16)
                renewed = ap.key_frame(0x1380, 4, ap.wrapped(b"", igtk), ap.ptk_kck)
                action, reply, _, *keys = self.ask("eapol", renewed)
                self.assertEqual([action, keys[0], keys[2]], ["3", ap.gtk.hex(), igtk.hex()])
                ap.check(bytes.fromhex(reply))
                self.assertEqual(bytes.fromhex(reply)[19:21], b"\3\0")

    def armed(self, sae: bool, pmk: bytes) -> Authenticator:
        if sae:
            self.assertEqual(self.ask("arm", pmk, AP, STA, RSN_AP, RSNXE, RSN_STA + RSNXE), ["1"])
        else:
            self.assertEqual(self.ask("arm2", pmk, AP, STA, RSN_STA), ["1"])
        return Authenticator(pmk, sae)

    def message1(self, ap: Authenticator, anonce: bytes, replay: int) -> tuple[bytes, bytes, bytes]:
        action, reply, *_ = self.ask("eapol", ap.frame(0x0088, replay, anonce))
        self.assertEqual(action, "1")
        keys = ap.ptk(anonce, bytes.fromhex(reply))
        self.assertTrue(ap.signed_by(keys[0], bytes.fromhex(reply)))
        return keys

    def installs(self, ap: Authenticator, keys: tuple[bytes, bytes, bytes], third: bytes) -> None:
        action, reply, tk, gtk, *_ = self.ask("eapol", third)
        self.assertEqual([action, tk, gtk], ["2", keys[2].hex(), ap.gtk.hex()])
        self.assertTrue(ap.signed_by(keys[0], bytes.fromhex(reply)))

    def rekeys_group(self, ap: Authenticator, keys: tuple[bytes, bytes, bytes], replay: int) -> None:
        ap.gtk = os.urandom(16)
        action, reply, _, gtk, *_ = self.ask("eapol", ap.group(keys, replay))
        self.assertEqual([action, gtk], ["3", ap.gtk.hex()])
        self.assertTrue(ap.signed_by(keys[0], bytes.fromhex(reply)))

    def test_message1_alone_changes_nothing(self) -> None:
        for sae in (False, True):
            with self.subTest(sae=sae):
                ap = self.armed(sae, os.urandom(32))
                first, second, forged = (os.urandom(32) for _ in range(3))
                # Message 1 again, with the same ANonce, gives the same keys.
                keys = self.message1(ap, first, 1)
                self.assertEqual(self.message1(ap, first, 2), keys)
                # No group message before the keys are in.
                self.assertEqual(self.ask("eapol", ap.group(keys, 3))[0], "0")
                self.installs(ap, keys, ap.message3(keys, first, 3))
                # A forged message 1 between message 3 and its repetition, and before a group message.
                self.message1(ap, forged, 9)
                self.installs(ap, keys, ap.message3(keys, first, 4))
                self.rekeys_group(ap, keys, 5)
                # A real rekey: the old keys stay in use until its message 3.
                new = self.message1(ap, second, 6)
                self.assertNotEqual(new, keys)
                self.assertEqual(self.ask("eapol", ap.group(new, 7))[0], "4")
                self.rekeys_group(ap, keys, 7)
                self.installs(ap, new, ap.message3(new, second, 8))
                self.installs(ap, new, ap.message3(new, second, 9))
                self.assertEqual(self.ask("eapol", ap.group(keys, 10))[0], "4")
                self.rekeys_group(ap, new, 10)

    def test_wrong_password(self) -> None:
        for sae in (False, True):
            with self.subTest(sae=sae):
                right = os.urandom(32)
                self.armed(sae, right)
                wrong, anonce = Authenticator(os.urandom(32), sae), os.urandom(32)
                action, reply, *_ = self.ask("eapol", wrong.frame(0x0088, 1, anonce))
                self.assertEqual(action, "1")
                keys = wrong.ptk(anonce, bytes.fromhex(reply))
                self.assertFalse(wrong.signed_by(keys[0], bytes.fromhex(reply)))
                self.assertEqual(self.ask("eapol", wrong.message3(keys, anonce, 2))[0], "4")

    def test_arming_forgets_the_keys(self) -> None:
        for sae in (False, True):
            with self.subTest(sae=sae):
                pmk, first, second = (os.urandom(32) for _ in range(3))
                ap = self.armed(sae, pmk)
                keys = self.message1(ap, first, 1)
                self.installs(ap, keys, ap.message3(keys, first, 2))
                new = self.message1(ap, second, 3)
                self.armed(sae, pmk)
                for frame in (ap.message3(keys, first, 4), ap.message3(new, second, 4), ap.group(keys, 4)):
                    self.assertEqual(self.ask("eapol", frame)[0], "0")


if __name__ == "__main__":
    unittest.main()
