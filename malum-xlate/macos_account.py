"""Create a local administrator in a macOS Data volume before first boot.

From Pectin (github.com/Cosmo/pectin, 093ac1c) by Cosmo; used with permission.

The record is made by the unprivileged installer, so the password never reaches the root
process. install() runs as root against a mounted Data volume.
"""
from __future__ import annotations

import hashlib
import os
import plistlib
import re
import shutil
from pathlib import Path
from uuid import uuid4

UID, GID = 501, 20
PBKDF2_ITERATIONS = 210000
RESERVED = {"root", "daemon", "nobody", "guest", "admin", "staff"}
# loginwindow's /etc/kcpassword obfuscation. It is reversible; it is not encryption.
KCPASSWORD_KEY = bytes.fromhex("7d895223d2bcddeaa3b91f")


def check_name(name: str) -> str:
    if not re.fullmatch(r"[a-z][a-z0-9_]{0,30}", name) or name in RESERVED:
        raise ValueError(f"invalid account name {name!r}: use a lowercase letter, then letters, digits or _")
    return name


def check_password(secret: str) -> str:
    if not secret or "\0" in secret or "\n" in secret:
        raise ValueError("the password must be non-empty, on one line, without NUL characters")
    return secret


def record(name: str, secret: str, salt: bytes | None = None) -> dict:
    """The dslocal user record, with a SALTED-SHA512-PBKDF2 ShadowHash."""
    check_name(name)
    check_password(secret)
    salt = salt if salt is not None else os.urandom(32)
    shadow = {"salt": salt, "iterations": PBKDF2_ITERATIONS,
              "entropy": hashlib.pbkdf2_hmac("sha512", secret.encode(), salt, PBKDF2_ITERATIONS, 128)}
    return dict(name=[name], realname=[name], uid=[str(UID)], gid=[str(GID)], home=["/Users/" + name],
                shell=["/bin/zsh"], generateduid=[str(uuid4()).upper()], passwd=["********"],
                authentication_authority=[";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"],
                ShadowHashData=[plistlib.dumps({"SALTED-SHA512-PBKDF2": shadow}, fmt=plistlib.FMT_BINARY)])


def kcpassword(secret: str) -> bytes:
    raw = check_password(secret).encode()
    padded = raw.ljust((len(raw) // 12 + 1) * 12, b"\0")
    return bytes(byte ^ KCPASSWORD_KEY[i % len(KCPASSWORD_KEY)] for i, byte in enumerate(padded))


def write_private(path: Path, data: bytes) -> None:
    """Create a 0600 file; refuse to replace an existing one."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)


def load_record(path: Path) -> dict:
    rec = plistlib.loads(path.read_bytes())
    check_name(rec["name"][0])
    if rec.get("uid") != [str(UID)] or not re.fullmatch(r"[0-9A-F-]{36}", rec["generateduid"][0]):
        raise ValueError(f"{path} is not an account record from malum_install.py")
    return rec


def _root_file(path: Path, data: bytes, mode: int, owner: tuple[int, int] = (0, 0)) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    os.chown(path, *owner)
    path.chmod(mode)


def _add_member(group: Path, name: str, guid: str) -> None:
    data = plistlib.loads(group.read_bytes())
    for field, value in (("users", name), ("groupmembers", guid)):
        members = data.setdefault(field, [])
        if value not in members:
            members.append(value)
    group.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY))


def show_full_name(data: Path) -> None:
    # The avatar picker can crash SecurityAgent on the Pi, including after automatic login.
    path = data / "Library/Preferences/com.apple.loginwindow.plist"
    prefs = plistlib.loads(path.read_bytes()) if path.exists() else {}
    prefs["SHOWFULLNAME"] = True
    _root_file(path, plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY), 0o644)


def install(data: Path, system: Path, account: Path, kcpassword_file: Path | None = None,
            ssh_key: str | None = None) -> str:
    """Add the user to the Data volume; returns the account name."""
    rec = load_record(account)
    name, guid = rec["name"][0], rec["generateduid"][0]
    db = data / "private/var/db/dslocal/nodes/Default"
    user = db / "users" / f"{name}.plist"
    if not (db / "groups/admin.plist").is_file() or not (db / "groups/staff.plist").is_file():
        raise ValueError(f"no local directory at {db}; was Data seeded from the System template?")
    if user.exists() or (data / "Users" / name).exists():
        raise ValueError(f"account {name} already exists in this Data volume")
    _root_file(user, plistlib.dumps(rec, fmt=plistlib.FMT_BINARY), 0o600)
    for group in ("admin", "staff"):
        _add_member(db / "groups" / f"{group}.plist", name, guid)

    template = next((p for p in (data / "Library/User Template/Non_localized",
                                 system / "System/Library/User Template/Non_localized") if p.is_dir()), None)
    if template is None:
        raise ValueError("no User Template/Non_localized in Data or System")
    home = data / "Users" / name
    shutil.copytree(template, home, symlinks=True)
    if ssh_key:
        ssh = home / ".ssh"
        ssh.mkdir(mode=0o700, exist_ok=True)
        (ssh / "authorized_keys").write_text(ssh_key + "\n")
        (ssh / "authorized_keys").chmod(0o600)
    for path in [home, *home.rglob("*")]:
        os.lchown(path, UID, GID)
    home.chmod(0o750)
    _root_file(data / "private/var/db/.AppleSetupDone", b"", 0o644)
    show_full_name(data)

    if kcpassword_file:
        login = data / "Library/Preferences/com.apple.loginwindow.plist"
        prefs = plistlib.loads(login.read_bytes())
        prefs.update(autoLoginUser=name, autoLoginUserUID=UID)
        _root_file(login, plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY), 0o644)
        target = data / "private/etc/kcpassword"
        if target.exists():
            raise ValueError(f"{target} already exists")
        _root_file(target, kcpassword_file.read_bytes(), 0o600)
    return name
