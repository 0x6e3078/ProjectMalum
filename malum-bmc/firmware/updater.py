"""A/B safe firmware updater (USB-only, 90 s confirm window, never overwrites /main.py)."""
import json
import os

try:
    import ubinascii as binascii
except ImportError:
    import binascii

try:
    import uhashlib as hashlib
except ImportError:
    import hashlib

BOOT_STATE_PATH = "/boot_state.json"
VALID_SLOTS = ("slot_a", "slot_b")
CONFIRM_TIMEOUT_MS = 90000


def _join(base, name):
    if base.endswith("/"):
        return base + name
    return base + "/" + name


def _ensure_dir(path):
    try:
        os.mkdir(path)
    except OSError:
        pass


def _valid_filename(name):
    if not isinstance(name, str) or not name or len(name) > 64:
        return False
    if "/" in name or "\\" in name or ".." in name or name.startswith("."):
        return False
    return True


def load_state(path=BOOT_STATE_PATH):
    try:
        with open(path, "r") as f:
            st = json.load(f)
        if isinstance(st, dict) and st.get("active") in VALID_SLOTS:
            return st
    except Exception:
        pass
    return {
        "active": "slot_a",
        "pending": None,
        "fallback": "slot_b",
        "boot_attempts": 0,
        "confirmed": True,
    }


def save_state(st, path=BOOT_STATE_PATH):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(st, f)
    if hasattr(os, "replace"):
        os.replace(tmp, path)
    else:
        os.rename(tmp, path)


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(512)
            if not chunk:
                break
            h.update(chunk)
    return binascii.hexlify(h.digest()).decode("ascii")


class SlotUpdater:
    """Stages firmware files into the inactive A/B slot and manages confirm/rollback."""

    def __init__(self, root="/", state_path=BOOT_STATE_PATH):
        self.root = root
        self.state_path = state_path
        self._staging_slot = None
        self._staged_files = []

    def _slot_dir(self, slot):
        return _join(self.root, slot)

    def status(self):
        st = load_state(self.state_path)
        return {
            "active": st.get("active"),
            "pending": st.get("pending"),
            "fallback": st.get("fallback"),
            "boot_attempts": st.get("boot_attempts", 0),
            "confirmed": bool(st.get("confirmed", True)),
            "staging_slot": self._staging_slot,
            "confirm_timeout_ms": CONFIRM_TIMEOUT_MS,
        }

    def begin(self):
        st = load_state(self.state_path)
        active = st.get("active", "slot_a")
        if st.get("pending") in VALID_SLOTS:
            return {"ok": False, "error": "confirm_pending_update_first", "pending": st["pending"]}
        target = "slot_b" if active == "slot_a" else "slot_a"
        tdir = self._slot_dir(target)
        _ensure_dir(tdir)
        try:
            for name in os.listdir(tdir):
                try:
                    os.remove(_join(tdir, name))
                except OSError:
                    pass
        except OSError:
            pass
        self._staging_slot = target
        self._staged_files = []
        return {"ok": True, "active": active, "target_slot": target}

    def write_chunk(self, filename, data_b64, append=False):
        if self._staging_slot is None:
            return {"ok": False, "error": "update_not_started"}
        if not _valid_filename(filename):
            return {"ok": False, "error": "invalid_filename"}
        try:
            raw = binascii.a2b_base64(data_b64.encode("ascii"))
        except Exception:
            return {"ok": False, "error": "invalid_base64"}
        path = _join(self._slot_dir(self._staging_slot), filename)
        mode = "ab" if append else "wb"
        with open(path, mode) as f:
            f.write(raw)
        if filename not in self._staged_files:
            self._staged_files.append(filename)
        return {"ok": True, "slot": self._staging_slot, "filename": filename, "bytes": len(raw)}

    def commit(self, expected_hashes=None, on_file=None):
        if self._staging_slot is None:
            return {"ok": False, "error": "update_not_started"}
        tdir = self._slot_dir(self._staging_slot)
        if expected_hashes:
            for name, want in expected_hashes.items():
                if not _valid_filename(name):
                    return {"ok": False, "error": "invalid_filename", "filename": name}
                got = _sha256_file(_join(tdir, name))
                if on_file is not None:
                    on_file(name)
                if got != want:
                    return {"ok": False, "error": "sha256_mismatch", "filename": name}
        st = load_state(self.state_path)
        prev_active = st.get("active", "slot_a")
        st["fallback"] = prev_active
        st["pending"] = self._staging_slot
        st["boot_attempts"] = 0
        st["confirmed"] = False
        save_state(st, self.state_path)
        committed = self._staging_slot
        self._staging_slot = None
        return {"ok": True, "pending": committed, "fallback": prev_active, "reset_required": True}

    def confirm(self):
        st = load_state(self.state_path)
        pending = st.get("pending")
        if pending not in VALID_SLOTS:
            return {"ok": True, "already_confirmed": True, "active": st.get("active")}
        st["active"] = pending
        st["pending"] = None
        st["boot_attempts"] = 0
        st["confirmed"] = True
        save_state(st, self.state_path)
        return {"ok": True, "confirmed": True, "active": st["active"], "fallback": st.get("fallback")}

    def rollback(self):
        st = load_state(self.state_path)
        cur = st.get("pending") or st.get("active", "slot_a")
        fb = st.get("fallback")
        if fb not in VALID_SLOTS or fb == cur:
            fb = "slot_b" if cur == "slot_a" else "slot_a"
        st["active"] = fb
        st["fallback"] = cur
        st["pending"] = None
        st["boot_attempts"] = 0
        st["confirmed"] = True
        save_state(st, self.state_path)
        return {"ok": True, "active": fb, "previous": cur, "reset_required": True}
