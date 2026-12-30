"""Fetch and verify the macOS 27.2.1 (26B131) IPSW and the images build_nvme_image.py needs.

The release pins (URL, size, archive and manifest SHA-256, decrypted image SHA-256) are from
Pectin (github.com/Cosmo/pectin, 093ac1c and 639afea) by Cosmo; used with permission.

Runs on a stock macOS Python 3.9. AEA images are decrypted with /usr/bin/aea; the HPKE key unwrap
uses /usr/bin/openssl for ECDH and AES, so the cryptography package is not needed. The device
trees and base images also download on Linux, with urllib.
"""
from __future__ import annotations

import base64
import contextlib
import fcntl
import hashlib
import json
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401
import fetch_macos27_rootfs as wkms
import install_events as events
import metal_plugin  # noqa: E402
import radio_firmware

BUILD = "26B131"
VERSION = "27.2.1"
IPSW_URL = wkms.IPSW_URL
IPSW_NAME = IPSW_URL.rsplit("/", 1)[1]
IPSW_BYTES = 25_595_954_706
IPSW_DIGEST = "sha256:233e85a09887579d47d0b195e7db72be7f204261059c6946f719acf6b300814f"
MANIFEST_SHA256 = "45be69d19a69efd09e7ccf75664e524117604dc8257a4e1a03e6462f952face2"
IDENTITY = ("vma2macosap", "Customer Erase Install (IPSW)")
# Manifest key -> (file build_nvme_image.py reads, digest of the decrypted image). AppOS is not
# encrypted; None means the member is checked against the manifest's SHA-384.
IMAGES = {
    "OS": ("141-12228-174.dmg", "sha256:6a7a7d1e4ddf03760b976527e9ede8585dc4c1357ce5127e9079445d274efbc1"),
    "Cryptex1,SystemOS": ("141-12293-176.dmg",
                          "sha256:51af8c0b45364da2c0156bf552645ebbb453672f75686263c087c337bee299f9"),
    "Cryptex1,AppOS": ("141-12233-179.dmg", None),
}
FIRMWARE_URL = "https://raw.githubusercontent.com/raspberrypi/firmware/65b6a5a78b5b8e9e9f1832ade0bb8749bca72c98/boot/"
DTBS = {
    "bcm2712-rpi-5-b.dtb": "5dc2627ac581eb9f82366bc28011e1e70a7da41a63a10ecca908ab2719766945",
    "bcm2712d0-rpi-5-b.dtb": "5a44e1041339a04a037f4ee60213a586c6105cf23153b20398f880ec7e535d11",
    "bcm2712-rpi-500.dtb": "8854aa3bd4d56803df588d7164ef9dace390e2e0f7222c40c45a7adc321090fb",
    "bcm2712-rpi-cm5-cm5io.dtb": "a60798b1cbf0ba8ef206d499f10eacb004b63e9f5f181a64681349dd1e36ce83",
    "bcm2712-rpi-cm5l-cm5io.dtb": "ff79a7889a5ede71d177e09caa0b5a0665dfc552eed83a3e93fec179f398874c",
}
P256_SPKI_PREFIX = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d030107034200")
OPENSSL = "/usr/bin/openssl" if Path("/usr/bin/openssl").exists() else "openssl"
CHUNK = 4 << 20


class MediaError(Exception):
    """A problem with downloaded or local media; the message says what to do next."""

    def __init__(self, message: str, code: int = events.MEDIA) -> None:
        super().__init__(message)
        self.code = code


STEP = "media"  # the step name progress events carry; malum_install.py sets it per step


class Meter:
    def __init__(self, label: str, total: int, step: str | None = None) -> None:
        self.label, self.total, self.done, self.step = label, total, 0, step or STEP
        self.started = time.monotonic()

    def add(self, count: int) -> None:
        self.done += count
        rate = self.done / max(time.monotonic() - self.started, 1e-3)
        events.CURRENT.progress(self.step, self.done, self.total, self.label, rate)


def digest_stream(stream, total: int, label: str, algorithm: str | None, consume=None) -> str:
    """Copy stream to consume with a progress line; returns "<algorithm>:<hex>" ("" for None)."""
    h, meter = hashlib.new(algorithm) if algorithm else None, Meter(label, total)
    for chunk in iter(lambda: stream.read(CHUNK), b""):
        if h:
            h.update(chunk)
        if consume:
            consume(chunk)
        meter.add(len(chunk))
    if meter.done != total:
        raise MediaError(f"{label}: expected {total} bytes, read {meter.done}")
    return f"{algorithm}:{h.hexdigest()}" if h else ""


def _stamp(path: Path) -> Path:
    return path.with_name(path.name + ".verified")


def _identity(path: Path, digest: str) -> dict:
    st = path.stat()
    return {"size": st.st_size, "mtime_ns": st.st_mtime_ns, "inode": st.st_ino, "digest": digest}


def mark_verified(path: Path, digest: str) -> None:
    _stamp(path).write_text(json.dumps(_identity(path, digest)))


def verified(path: Path, digest: str, label: str) -> bool:
    """True if path has this digest. A stamp next to the file skips rehashing an unchanged file."""
    if not path.is_file() or path.is_symlink():
        return False
    try:
        if json.loads(_stamp(path).read_text()) == _identity(path, digest):
            return True
    except (OSError, ValueError):
        pass
    with path.open("rb") as f:
        actual = digest_stream(f, path.stat().st_size, f"Checking {label}", digest.split(":")[0])
    if actual != digest:
        return False
    mark_verified(path, digest)
    return True


def publish(part: Path, final: Path, digest: str) -> None:
    part.replace(final)
    _stamp(part).unlink(missing_ok=True)
    mark_verified(final, digest)


class Lock:
    """One installer per cache directory, and none while a helper of an earlier one is still at work."""

    def __init__(self, cache: Path) -> None:
        cache.mkdir(parents=True, exist_ok=True)
        self.file = (cache / "lock").open("a")
        self.helper = cache / "helper.lock"  # install_helper.py holds it; made here, so that it isn't root's

    def __enter__(self) -> "Lock":
        try:
            fcntl.flock(self.file, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise MediaError(f"another malum-install is using {Path(self.file.name).parent}",
                             events.PREFLIGHT) from None
        with self.helper.open("a") as file:
            try:
                fcntl.flock(file, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                self.file.close()
                raise MediaError("an earlier malum-install has ended, but its helper is still finishing. Nothing was "
                                 "changed. Wait a minute, then run the same command again. If it still says this, "
                                 "restart the computer first", events.PREFLIGHT) from None
        return self

    def __exit__(self, *exc) -> None:
        self.file.close()

    @staticmethod
    def busy(cache: Path) -> bool:
        """True while another malum-install holds the cache (for doctor; takes no lock)."""
        path = cache / "lock"
        if not path.exists():
            return False
        with path.open("a") as f:
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
            fcntl.flock(f, fcntl.LOCK_UN)
        return False


CURL = "/usr/bin/curl"
USER_AGENT = "malum-install"


def _watch(part: Path, total: int, label: str, stop: threading.Event) -> None:
    started, first = time.monotonic(), (part.stat().st_size if part.exists() else 0)
    while not stop.wait(1.0):
        done = part.stat().st_size if part.exists() else 0
        rate = (done - first) / max(time.monotonic() - started, 1e-3)
        events.CURRENT.progress(STEP, min(done, total), total, label, rate)


def _urllib_fetch(url: str, part: Path, total: int | None, label: str, tries: int = 5) -> None:
    for attempt in range(tries):
        have = part.stat().st_size if part.exists() else 0
        if total is not None and have == total:
            return
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        if have:
            req.add_header("Range", f"bytes={have}-")
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                if have and getattr(r, "status", None) != 206:
                    have = 0  # the server ignored the range: start over
                size = (have + int(r.headers["Content-Length"])) if r.headers.get("Content-Length") else total
                meter = Meter(label, size or 0)
                meter.done = have
                with part.open("ab" if have else "wb") as out:
                    for chunk in iter(lambda: r.read(CHUNK), b""):
                        out.write(chunk)
                        if size:
                            meter.add(len(chunk))
            got = part.stat().st_size if part.exists() else 0
            need = total if total is not None else size
            if need is None or got >= need:  # too much is for the checksum to refuse
                return
            last = OSError(f"short download: {got} of {need} bytes")
        except urllib.error.HTTPError as error:
            if error.code == 416 and total is not None and have == total:
                return
            if 400 <= error.code < 500:
                raise MediaError(f"{url}: HTTP {error.code}") from None
            last = error
        except (urllib.error.URLError, OSError) as error:
            last = error
        time.sleep(min(2 ** attempt, 30))
    raise MediaError(f"the download of {url} stopped ({last}). Run the same command to resume")


def fetch(url: str, part: Path, total: int | None, label: str) -> None:
    """Download url into part, resuming what is there. curl on macOS (the system Python's TLS
    setup is curl's), urllib everywhere else."""
    part.parent.mkdir(parents=True, exist_ok=True)
    if sys.platform != "darwin" or not Path(CURL).exists() or not url.startswith("https://"):
        _urllib_fetch(url, part, total, label)
        return
    have = lambda: part.stat().st_size if part.exists() else 0  # noqa: E731
    best, since, pause = have(), time.monotonic(), 1
    while total is None or have() != total:
        code, status = _curl(url, part, total, label)
        if code == 0:
            return
        refused = status[:1] in ("4", "5") and status not in BUSY  # curl's exit code for it is 22, over HTTP/2 also 56
        if refused or code not in LOST and not (code == 22 and status in BUSY):
            raise MediaError(f"the download of {url} stopped (curl exit {code}, HTTP {status}). Run the same command "
                             "to resume")
        now = time.monotonic()
        if have() > best:
            best, since, pause = have(), now, 1
        if now - since > (PATIENCE if total else 60):
            raise MediaError(f"the download of {url} stopped, and there was no connection for "
                             f"{round((now - since) / 60)} min (curl exit {code}). Run the same command to resume")
        events.CURRENT.info(STEP, f"Connection lost (curl exit {code}, HTTP {status}), trying again in {pause} s")
        if total:
            events.CURRENT.progress(STEP, min(have(), total), total, label, 0.0)
        time.sleep(pause)
        pause = min(2 * pause, 30)


# curl's exit codes for a network that is gone: no DNS, no connection, cut off, too slow (--speed-time), TLS cut off.
LOST = (5, 6, 7, 16, 18, 28, 35, 52, 55, 56, 92)
BUSY = ("408", "429", "500", "502", "503", "504")  # answers of a server that are worth another try
PATIENCE = 900  # seconds without a single new byte before a download is given up


def _curl(url: str, part: Path, total: int | None, label: str) -> tuple:
    """One try, continuing what is there: (exit code, HTTP status)."""
    stop = threading.Event()
    if total:
        threading.Thread(target=_watch, args=(part, total, label, stop), daemon=True).start()
    try:
        r = subprocess.run([CURL, "-q", "-sS", "--fail", "--location", "--proto", "=https", "--connect-timeout", "30",
                            "--speed-limit", "1000", "--speed-time", "45", "--continue-at", "-", "--output", str(part),
                            "--write-out", "%{http_code}", url], stdout=subprocess.PIPE, text=True)
    finally:
        stop.set()
    return r.returncode, r.stdout.strip()[-3:]


def reachable(url: str, timeout: int = 10) -> str | None:
    """None if url answers a HEAD request (any HTTP status), else the reason it doesn't."""
    if sys.platform == "darwin" and Path(CURL).exists():
        r = subprocess.run([CURL, "-q", "-sS", "-I", "-o", "/dev/null", "--max-time", str(timeout), "-w",
                            "%{http_code}", url], capture_output=True, text=True)
        return None if r.returncode == 0 and r.stdout.strip() not in ("", "000") else \
            (r.stderr.strip() or f"curl exit {r.returncode}")
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(req, timeout=timeout):
            return None
    except urllib.error.HTTPError:
        return None
    except (urllib.error.URLError, OSError) as error:
        return str(getattr(error, "reason", error))


def ipsw_path(cache: Path) -> Path:
    return cache / "ipsw" / IPSW_NAME


def ipsw_left(cache: Path) -> int:
    """Bytes of the IPSW that still have to be downloaded."""
    final = ipsw_path(cache)
    part = final.with_name(final.name + ".part")
    return 0 if final.exists() else max(0, IPSW_BYTES - (part.stat().st_size if part.exists() else 0))


def check_ipsw(path: Path) -> Path:
    if not path.is_file() or path.stat().st_size != IPSW_BYTES:
        raise MediaError(f"{path} is not the {IPSW_BYTES}-byte macOS {VERSION} ({BUILD}) IPSW")
    if not verified(path, IPSW_DIGEST, "IPSW"):
        raise MediaError(f"{path} has the wrong SHA-256. It was left in place; delete it or pick another copy")
    return path


def download_ipsw(cache: Path) -> Path:
    """Download into the cache with curl, resuming a partial file, then verify."""
    final = ipsw_path(cache)
    if final.exists():
        return check_ipsw(final)
    final.parent.mkdir(parents=True, exist_ok=True)
    part = final.with_name(final.name + ".part")
    if part.exists() and (part.is_symlink() or not part.is_file() or part.stat().st_size > IPSW_BYTES):
        raise MediaError(f"{part} is not a partial download of this IPSW; delete it and run again")
    need = IPSW_BYTES - (part.stat().st_size if part.exists() else 0)
    free = shutil.disk_usage(final.parent).free
    if need > free:
        raise MediaError(f"{need / 1e9:.1f} GB more is needed in {final.parent}, {free / 1e9:.1f} GB is free",
                         events.PREFLIGHT)
    if need:
        events.CURRENT.info(STEP, f"Downloading macOS {VERSION} ({BUILD}), {need / 1e9:.1f} GB to go. "
                            "Interrupting is safe; the next run resumes.")
        fetch(IPSW_URL, part, IPSW_BYTES, "Downloading the IPSW")
    if part.stat().st_size != IPSW_BYTES:
        raise MediaError("the download of macOS ended too early. Run the same command to resume")
    if not verified(part, IPSW_DIGEST, "IPSW"):
        part.unlink()  # going on with it could never work
        raise MediaError("the downloaded macOS was damaged, so it was removed. Run the same command to download it again")
    publish(part, final, IPSW_DIGEST)
    return final


def manifest_identity(archive: zipfile.ZipFile) -> dict:
    data = archive.read("BuildManifest.plist")
    if hashlib.sha256(data).hexdigest() != MANIFEST_SHA256:
        raise MediaError("BuildManifest.plist does not match the pinned 26B131 manifest")
    found = [i["Manifest"] for i in plistlib.loads(data)["BuildIdentities"]
             if (i["Info"]["DeviceClass"], i["Info"]["Variant"]) == IDENTITY]
    if len(found) != 1:
        raise MediaError(f"expected one {IDENTITY} build identity, found {len(found)}")
    return found[0]


def _openssl(*args: str, data: bytes | None = None) -> bytes:
    r = subprocess.run([OPENSSL, *args], input=data, capture_output=True)
    if r.returncode:
        raise MediaError(f"openssl {args[0]} failed: {r.stderr.decode(errors='replace').strip()}")
    return r.stdout


def _ghash(h: bytes, ciphertext: bytes) -> int:
    """GHASH (NIST SP 800-38D) over the ciphertext with empty additional data."""
    def mul(x: int, y: int) -> int:
        z, v = 0, y
        for i in range(127, -1, -1):
            if (x >> i) & 1:
                z ^= v
            v = (v >> 1) ^ (0xE1 << 120) if v & 1 else v >> 1
        return z

    hk = int.from_bytes(h, "big")
    data = ciphertext + bytes(-len(ciphertext) % 16) + struct.pack(">QQ", 0, len(ciphertext) * 8)
    y = 0
    for i in range(0, len(data), 16):
        y = mul(y ^ int.from_bytes(data[i:i + 16], "big"), hk)
    return y


def aes_gcm_open(key: bytes, nonce: bytes, sealed: bytes) -> bytes:
    """AES-256-GCM decrypt of a short message (96-bit nonce, no AAD); raises on a bad tag."""
    if len(key) != 32 or len(nonce) != 12 or len(sealed) < 16:
        raise MediaError("bad AES-GCM parameters")
    ciphertext, tag = sealed[:-16], sealed[-16:]
    blocks = _openssl("enc", "-aes-256-ecb", "-nopad", "-K", key.hex(), data=bytes(16) + nonce + b"\0\0\0\1")
    expect = _ghash(blocks[:16], ciphertext) ^ int.from_bytes(blocks[16:32], "big")
    if expect.to_bytes(16, "big") != tag:
        raise MediaError("the AEA key did not authenticate")
    return _openssl("enc", "-d", "-aes-256-ctr", "-K", key.hex(), "-iv", (nonce + b"\0\0\0\2").hex(),
                    data=ciphertext)


def hpke_unwrap(private_pem: bytes, enc: bytes, wrapped: bytes) -> bytes:
    if len(enc) != 65 or enc[0] != 4:
        raise MediaError("unexpected HPKE encapsulated key")
    with tempfile.TemporaryDirectory() as tmp:
        priv, peer = Path(tmp, "fcs.pem"), Path(tmp, "enc.pem")
        priv.write_bytes(private_pem)
        der = base64.encodebytes(P256_SPKI_PREFIX + enc).decode()
        peer.write_text(f"-----BEGIN PUBLIC KEY-----\n{der}-----END PUBLIC KEY-----\n")
        spki = _openssl("pkey", "-in", str(priv), "-pubout", "-outform", "DER")
        shared = _openssl("pkeyutl", "-derive", "-inkey", str(priv), "-peerkey", str(peer))
    if not spki.startswith(P256_SPKI_PREFIX) or len(spki) != len(P256_SPKI_PREFIX) + 65 or len(shared) != 32:
        raise MediaError("the FCS key is not a P-256 key")
    key, nonce = wkms.hpke_key_nonce(shared, enc, spki[len(P256_SPKI_PREFIX):])
    return aes_gcm_open(key, nonce, wrapped)


def aea_key(header: bytes) -> bytes:
    """Unwrap the AEA profile 1 symmetric key named by the archive's auth data."""
    if len(header) < 12:
        raise MediaError("not an AEA profile 1 archive")
    magic, profile, auth_len = struct.unpack_from("<4sII", header)
    if magic != b"AEA1" or profile & 0xFFFFFF != 1 or len(header) < 12 + auth_len:
        raise MediaError("not an AEA profile 1 archive")
    url, enc, wrapped = wkms.wkms_fields(header[12:12 + auth_len])
    return hpke_unwrap(wkms.fetch_fcs_key(url), enc, wrapped)


def decrypt(src, total: int, key: bytes, out, label: str) -> str:
    """Stream an AEA archive through /usr/bin/aea into out; returns the plaintext's SHA-256."""
    proc = subprocess.Popen(["/usr/bin/aea", "decrypt", "-key-value", "base64:" + base64.b64encode(key).decode()],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    plain = hashlib.sha256()

    failed = []

    def drain() -> None:
        try:
            for chunk in iter(lambda: proc.stdout.read(CHUNK), b""):
                plain.update(chunk)
                out.write(chunk)
        except OSError as error:
            failed.append(error)
            proc.kill()  # or aea, and with it the writer below, waits for a reader that is gone

    reader = threading.Thread(target=drain)
    reader.start()
    try:
        digest_stream(src, total, f"Decrypting {label}", None, proc.stdin.write)
    except BrokenPipeError:
        pass
    finally:
        with contextlib.suppress(BrokenPipeError):
            proc.stdin.close()
        code = proc.wait()
        reader.join()
    if failed:
        raise MediaError(f"writing the decrypted {label} failed: {failed[0]}")
    if code:
        raise MediaError(f"aea decrypt failed for {label} (exit {code}). Run again; the IPSW is kept")
    return "sha256:" + plain.hexdigest()


def extract_images(ipsw: Path, images: Path) -> dict:
    """Write the OS, SystemOS and AppOS images into images/; returns {name: digest}."""
    images.mkdir(parents=True, exist_ok=True)
    result = {}
    with zipfile.ZipFile(ipsw) as archive:
        manifest = manifest_identity(archive)
        for key, (name, pinned) in IMAGES.items():
            info = archive.getinfo(manifest[key]["Info"]["Path"])
            want = pinned or "sha384:" + manifest[key]["Digest"].hex()
            out, part = images / name, images / (name + ".part")
            if pinned and verified(out, want, name):
                result[name] = want
                continue
            if not pinned and stamped(out, want):
                result[name] = want
                continue
            free = shutil.disk_usage(images).free
            if free < info.file_size * 1.1:
                raise MediaError(f"{name} needs {info.file_size / 1e9:.1f} GB in {images}; "
                                 f"{free / 1e9:.1f} GB is free", events.PREFLIGHT)
            with part.open("wb") as dst:
                if pinned:
                    with archive.open(info) as src:
                        key_bytes = aea_key(src.read(1 << 16))
                    with archive.open(info) as src:
                        got = decrypt(src, info.file_size, key_bytes, dst, name)
                else:
                    with archive.open(info) as src:
                        got = digest_stream(src, info.file_size, f"Extracting {name}", "sha384", dst.write)
            if got != want:
                part.unlink()
                raise MediaError(f"{name} from the IPSW has digest {got}, expected {want}")
            publish(part, out, want)
            result[name] = want
    return result


def fetch_dtbs(directory: Path) -> list:
    directory.mkdir(parents=True, exist_ok=True)
    for name, sha in DTBS.items():
        out, part = directory / name, directory / (name + ".part")
        if verified(out, "sha256:" + sha, name):
            continue
        part.unlink(missing_ok=True)
        try:
            fetch(FIRMWARE_URL + name, part, None, name)
        except MediaError as error:
            part.unlink(missing_ok=True)
            raise MediaError(f"could not fetch {name}: {error}") from None
        if not verified(part, "sha256:" + sha, name):
            part.unlink(missing_ok=True)
            raise MediaError(f"{name} from {FIRMWARE_URL} doesn't match its pinned SHA-256")
        publish(part, out, "sha256:" + sha)
    return sorted(DTBS)


def fetch_radio(directory: Path) -> Path:
    """The pinned Wi-Fi and Bluetooth firmware from Raspberry Pi's repositories, cached in directory."""
    directory.mkdir(parents=True, exist_ok=True)
    for name, (url, sha) in radio_firmware.SOURCES.items():
        out, part = directory / name, directory / (name + ".part")
        if verified(out, "sha256:" + sha, name):
            continue
        part.unlink(missing_ok=True)
        try:
            fetch(url, part, None, name)
            if not verified(part, "sha256:" + sha, name):
                raise MediaError("it doesn't match its pinned SHA-256")
        except MediaError as error:
            part.unlink(missing_ok=True)
            raise MediaError(f"could not fetch {name}: {error}") from None
        publish(part, out, "sha256:" + sha)
    return directory


def fetch_plugin(directory: Path) -> Path:
    """The Metal plug-in's release file, cached in directory, and the bundle unpacked from it."""
    directory.mkdir(parents=True, exist_ok=True)
    out = directory / metal_plugin.URL.rsplit("/", 1)[1]
    part, digest = out.with_name(out.name + ".part"), "sha256:" + metal_plugin.SHA256
    if not verified(out, digest, out.name):
        part.unlink(missing_ok=True)
        try:
            fetch(metal_plugin.URL, part, metal_plugin.BYTES, out.name)
            if not verified(part, digest, out.name):
                raise MediaError("it doesn't match its pinned SHA-256")
        except MediaError as error:
            part.unlink(missing_ok=True)
            raise MediaError(f"could not fetch the Metal plug-in from {metal_plugin.URL}: {error}") from None
        publish(part, out, digest)
    return metal_plugin.unpack(out, directory)


def dtbs_cached(directory: Path) -> bool:
    return all(stamped(directory / name, "sha256:" + sha) for name, sha in DTBS.items())


def stamped(path: Path, digest: str) -> bool:
    """True if path has an up-to-date .verified stamp for digest (no hashing)."""
    try:
        return path.is_file() and json.loads(_stamp(path).read_text()) == _identity(path, digest)
    except (OSError, ValueError):
        return False
