#!/usr/bin/env python3
"""Offline macOS Data-volume local admin user & auto-login provisioner.

Provisions a local UID 501 admin account, Apple `kcpassword` auto-login,
`.AppleSetupDone`, and pure-CPU `WallpaperImageExtension` (`DefaultAerial.jpg`)
configuration on a mounted target macOS Data volume (e.g. `/Volumes/Data`) so
macOS 27.2.1 on Raspberry Pi 5 boots directly into the Aqua desktop (`gui/501`)
without blocking on Setup Assistant's VideoToolbox/mobileactivationd flow.
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import getpass
import hashlib
import os
from pathlib import Path
import plistlib
import re
import secrets
import uuid

KCPASSWORD_XOR_KEY = bytes((0x7D, 0x89, 0x52, 0x23, 0xD2, 0xBC, 0xDD, 0xEA, 0xA3, 0xB9, 0x1F))
DEFAULT_WALLPAPER_URL = "file:///System/Library/Wallpapers/.default/DefaultAerial.jpg"
POSTBOOT_OPTIMIZE_SCRIPT = Path(__file__).resolve().parent / "pi5_postboot_optimize.sh"
USERNAME_RE = re.compile(r"^[a-z_][a-z0-9_-]{0,30}$")
RESERVED_USERNAMES = frozenset({"root", "nobody", "daemon", "Guest", "Shared"})
SEPLESS_DISABLED_SYSTEM_SERVICES = (
    "com.apple.mobileactivationd",
    "com.apple.AppSSODaemon",
    "com.apple.DumpPanic",
)
SEPLESS_DISABLED_USER_SERVICES = (
    "com.apple.ScreenTimeAgent",
)


def validate_username(username: str) -> str:
    if not USERNAME_RE.match(username) or username in RESERVED_USERNAMES:
        raise ValueError(
            f"Invalid username {username!r}: must match ^[a-z_][a-z0-9_-]{{0,30}}$ and not be a reserved system account"
        )
    return username


def encode_kcpassword(password: str, *, pad_bytes: bytes | None = None) -> bytes:
    """Encode a password in Apple's `/private/etc/kcpassword` XOR format."""
    if not password:
        raise ValueError("Auto-login password must not be empty.")
    raw = password.encode("utf-8") + b"\x00"
    rem = len(raw) % 12
    pad_len = (12 - rem) if rem else 0
    if pad_bytes is not None:
        if len(pad_bytes) < pad_len:
            raise ValueError(f"pad_bytes too short ({len(pad_bytes)} < {pad_len})")
        padding = pad_bytes[:pad_len]
    else:
        padding = secrets.token_bytes(pad_len)
    plain = raw + padding
    key_len = len(KCPASSWORD_XOR_KEY)
    return bytes(b ^ KCPASSWORD_XOR_KEY[i % key_len] for i, b in enumerate(plain))


def build_dslocal_user_record(
    username: str,
    password: str,
    *,
    realname: str | None = None,
    uid: int = 501,
    gid: int = 20,
    user_uuid: str | None = None,
    salt: bytes | None = None,
    iterations: int = 50000,
) -> tuple[dict[str, object], str]:
    """Build an Apple `dslocal/nodes/Default/users/<user>.plist` record with SALTED-SHA512-PBKDF2."""
    validate_username(username)
    if not password:
        raise ValueError("User password must not be empty.")
    if uid < 500 or uid > 65534:
        raise ValueError(f"UID must be in 500..65534, got {uid}")
    if iterations < 10000:
        raise ValueError(f"PBKDF2 iterations must be >= 10000, got {iterations}")

    gen_uuid = (user_uuid or str(uuid.uuid4())).upper()
    pw_salt = salt if salt is not None else secrets.token_bytes(32)
    entropy = hashlib.pbkdf2_hmac("sha512", password.encode("utf-8"), pw_salt, iterations, dklen=128)
    shadow_blob = plistlib.dumps(
        {
            "SALTED-SHA512-PBKDF2": {
                "entropy": entropy,
                "iterations": iterations,
                "salt": pw_salt,
            }
        },
        fmt=plistlib.FMT_BINARY,
    )
    display_name = realname or username
    record: dict[str, object] = {
        "IsHidden": ["0"],
        "ShadowHashData": [shadow_blob],
        "_writers_UserCertificate": [username],
        "_writers_hint": [username],
        "_writers_jpegphoto": [username],
        "_writers_passwd": [username],
        "_writers_picture": [username],
        "_writers_realname": [username],
        "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"],
        "generateduid": [gen_uuid],
        "gid": [str(gid)],
        "home": [f"/Users/{username}"],
        "name": [username],
        "passwd": ["********"],
        "realname": [display_name],
        "shell": ["/bin/zsh"],
        "uid": [str(uid)],
    }
    return record, gen_uuid


def build_wallpaper_index_plist(
    image_url: str = DEFAULT_WALLPAPER_URL,
    *,
    now: datetime | None = None,
) -> dict[str, object]:
    """Build a macOS 27 `com.apple.wallpaper/Store/Index.plist` selecting pure-CPU `WallpaperImageExtension`."""
    ts = (now.astimezone(timezone.utc).replace(tzinfo=None) if (now and now.tzinfo) else now) or datetime.now(
        timezone.utc
    ).replace(tzinfo=None)
    choice_cfg = plistlib.dumps(
        {
            "type": "imageFile",
            "url": {"relative": image_url},
        },
        fmt=plistlib.FMT_BINARY,
    )
    content = {
        "Choices": [
            {
                "Configuration": choice_cfg,
                "Files": [],
                "Provider": "com.apple.wallpaper.choice.image",
            }
        ],
        "EncodedOptionValues": "$null",
        "Shuffle": "$null",
    }
    entry = {
        "Content": content,
        "LastSet": ts,
        "LastUse": ts,
    }
    space_cfg = {
        "Desktop": entry,
        "Idle": entry,
        "Linked": entry,
        "Type": "individual",
    }
    return {
        "AllSpacesAndDisplays": space_cfg,
        "Displays": {},
        "Spaces": {},
        "SystemDefault": space_cfg,
    }


def _write_atomic(path: Path, data: bytes, mode: int, uid: int | None, gid: int | None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f".{path.name}.tmp.{os.getpid()}")
    tmp.write_bytes(data)
    os.chmod(tmp, mode)
    if uid is not None and gid is not None:
        os.chown(tmp, uid, gid)
    os.replace(tmp, path)


def _append_group_member(
    group_plist: Path,
    *,
    username: str | None,
    user_uuid: str,
    apply_ownership: bool,
) -> None:
    if not group_plist.is_file():
        return
    rec = plistlib.loads(group_plist.read_bytes())
    if username is not None:
        users = list(rec.get("users", []))
        if username not in users:
            users.append(username)
            rec["users"] = users
    members = list(rec.get("groupmembers", []))
    if user_uuid not in members:
        members.append(user_uuid)
        rec["groupmembers"] = members
    _write_atomic(
        group_plist,
        plistlib.dumps(rec, fmt=plistlib.FMT_BINARY),
        0o600,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )


def _merge_disabled_plist(path: Path, services: tuple[str, ...], *, apply_ownership: bool) -> Path:
    data = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    for svc in services:
        data[svc] = True
    _write_atomic(
        path,
        plistlib.dumps(data, fmt=plistlib.FMT_XML),
        0o644,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )
    return path


def disable_sepless_crash_daemons(
    data_root: Path,
    *,
    uid: int = 501,
    disable_spotlight: bool = False,
    apply_ownership: bool = True,
) -> tuple[Path, Path]:
    """Disable SEP-only crash-looping daemons via standard launchd disabled.plist overrides."""
    resolved_root = data_root.resolve()
    if resolved_root == Path("/"):
        raise ValueError("SAFETY ABORT: refusing to modify host root filesystem '/'.")
    if apply_ownership and os.geteuid() != 0:
        raise PermissionError("Root privileges (sudo) are required to set launchd override ownership.")
    launchd_db = resolved_root / "private" / "var" / "db" / "com.apple.xpc.launchd"
    sys_svcs = SEPLESS_DISABLED_SYSTEM_SERVICES + (("com.apple.metadata.mds",) if disable_spotlight else ())
    sys_plist = _merge_disabled_plist(launchd_db / "disabled.plist", sys_svcs, apply_ownership=apply_ownership)
    usr_plist = _merge_disabled_plist(
        launchd_db / f"disabled.{uid}.plist", SEPLESS_DISABLED_USER_SERVICES, apply_ownership=apply_ownership
    )
    return sys_plist, usr_plist


def provision_autologin_user(
    data_root: Path,
    username: str,
    password: str,
    *,
    realname: str | None = None,
    uid: int = 501,
    gid: int = 20,
    wallpaper_url: str = DEFAULT_WALLPAPER_URL,
    apply_ownership: bool = True,
) -> dict[str, Path]:
    """Provision a local UID 501 admin user, auto-login, and CPU wallpaper on a target Data volume."""
    resolved_root = data_root.resolve()
    if resolved_root == Path("/"):
        raise ValueError("SAFETY ABORT: refusing to provision the host root filesystem '/'.")
    dslocal_default = resolved_root / "private" / "var" / "db" / "dslocal" / "nodes" / "Default"
    users_dir = dslocal_default / "users"
    groups_dir = dslocal_default / "groups"
    if not users_dir.is_dir():
        raise FileNotFoundError(
            f"Target Data volume is missing {users_dir}; ensure Templates/Data has been copied first."
        )
    if apply_ownership and os.geteuid() != 0:
        raise PermissionError("Root privileges (sudo) are required to set macOS system and user ownership.")

    record, gen_uuid = build_dslocal_user_record(username, password, realname=realname, uid=uid, gid=gid)
    user_plist = users_dir / f"{username}.plist"
    _write_atomic(
        user_plist,
        plistlib.dumps(record, fmt=plistlib.FMT_BINARY),
        0o600,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )

    _append_group_member(groups_dir / "admin.plist", username=username, user_uuid=gen_uuid, apply_ownership=apply_ownership)
    _append_group_member(groups_dir / "staff.plist", username=None, user_uuid=gen_uuid, apply_ownership=apply_ownership)

    kc_path = resolved_root / "private" / "etc" / "kcpassword"
    _write_atomic(
        kc_path,
        encode_kcpassword(password),
        0o600,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )

    lw_plist = resolved_root / "Library" / "Preferences" / "com.apple.loginwindow.plist"
    lw_data = plistlib.loads(lw_plist.read_bytes()) if lw_plist.is_file() else {}
    lw_data["autoLoginUser"] = username
    lw_data["DisableScreenLock"] = True
    lw_data.pop("autoLoginUserScreenLocked", None)
    lw_data.pop("lastLoginPanic", None)
    _write_atomic(
        lw_plist,
        plistlib.dumps(lw_data, fmt=plistlib.FMT_BINARY),
        0o644,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )

    setup_done = resolved_root / "private" / "var" / "db" / ".AppleSetupDone"
    _write_atomic(
        setup_done,
        b"",
        0o644,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )

    home_dir = resolved_root / "Users" / username
    subdirs = (
        home_dir,
        home_dir / "Desktop",
        home_dir / "Documents",
        home_dir / "Downloads",
        home_dir / "Library",
        home_dir / "Library" / "Preferences",
        home_dir / "Library" / "Application Support",
        home_dir / "Library" / "Application Support" / "com.apple.wallpaper",
        home_dir / "Library" / "Application Support" / "com.apple.wallpaper" / "Store",
    )
    for d in subdirs:
        d.mkdir(parents=True, exist_ok=True)
        os.chmod(d, 0o755 if d == home_dir else 0o700)
        if apply_ownership:
            os.chown(d, uid, gid)

    wp_bytes = plistlib.dumps(build_wallpaper_index_plist(wallpaper_url), fmt=plistlib.FMT_BINARY)
    wp_index = home_dir / "Library" / "Application Support" / "com.apple.wallpaper" / "Store" / "Index.plist"
    _write_atomic(
        wp_index,
        wp_bytes,
        0o644,
        uid if apply_ownership else None,
        gid if apply_ownership else None,
    )
    sys_wp_index = resolved_root / "Library" / "Application Support" / "com.apple.wallpaper" / "Store" / "Index.plist"
    _write_atomic(
        sys_wp_index,
        wp_bytes,
        0o644,
        0 if apply_ownership else None,
        0 if apply_ownership else None,
    )

    postboot_script = home_dir / "pi5_postboot_optimize.sh"
    if not POSTBOOT_OPTIMIZE_SCRIPT.is_file():
        raise FileNotFoundError(f"Missing post-boot optimization script: {POSTBOOT_OPTIMIZE_SCRIPT}")
    _write_atomic(
        postboot_script,
        POSTBOOT_OPTIMIZE_SCRIPT.read_bytes(),
        0o755,
        uid if apply_ownership else None,
        gid if apply_ownership else None,
    )

    sys_disabled, usr_disabled = disable_sepless_crash_daemons(
        resolved_root, uid=uid, apply_ownership=apply_ownership
    )

    return {
        "user_plist": user_plist,
        "kcpassword": kc_path,
        "loginwindow_plist": lw_plist,
        "setup_done": setup_done,
        "home_dir": home_dir,
        "wallpaper_index": wp_index,
        "postboot_script": postboot_script,
        "launchd_disabled_sys": sys_disabled,
        "launchd_disabled_user": usr_disabled,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Provision a local UID 501 auto-login admin user on a mounted macOS Data volume")
    ap.add_argument("--data-root", type=Path, required=True, help="Mounted macOS Data volume path (e.g. /Volumes/Data)")
    ap.add_argument("--username", type=str, default=None, help="Short POSIX username (e.g. malum)")
    ap.add_argument("--realname", type=str, default=None, help="Optional display name")
    ap.add_argument("--password", type=str, default=None, help="Password (prompted securely if omitted)")
    ap.add_argument("--uid", type=int, default=501, help="User ID (default: 501)")
    ap.add_argument("--gid", type=int, default=20, help="Primary group ID (default: 20 = staff)")
    ap.add_argument(
        "--disable-crash-daemons-only",
        action="store_true",
        help="Only write launchd disabled.plist overrides for SEP-only crash-looping daemons",
    )
    ap.add_argument(
        "--disable-spotlight",
        action="store_true",
        help="Also disable Spotlight indexing (com.apple.metadata.mds) to reduce microSD I/O",
    )
    args = ap.parse_args()

    if args.disable_crash_daemons_only:
        sys_p, usr_p = disable_sepless_crash_daemons(
            args.data_root, uid=args.uid, disable_spotlight=args.disable_spotlight, apply_ownership=True
        )
        print(f"[LAUNCHD] Wrote SEP-less crash-daemon overrides:\n  {sys_p}\n  {usr_p}")
        return 0

    if not args.username:
        raise SystemExit("ERROR: --username is required unless --disable-crash-daemons-only is set.")

    password = args.password
    if password is None:
        password = getpass.getpass(f"Password for {args.username}: ")
        confirm = getpass.getpass("Confirm password: ")
        if password != confirm:
            raise SystemExit("ERROR: Passwords do not match.")
    if not password:
        raise SystemExit("ERROR: Password must not be empty.")

    out = provision_autologin_user(
        data_root=args.data_root,
        username=args.username,
        password=password,
        realname=args.realname,
        uid=args.uid,
        gid=args.gid,
        apply_ownership=True,
    )
    if args.disable_spotlight:
        disable_sepless_crash_daemons(args.data_root, uid=args.uid, disable_spotlight=True, apply_ownership=True)
    print(f"[USER] Provisioned local auto-login admin '{args.username}' (uid={args.uid}) on {args.data_root}:")
    for label, path in out.items():
        print(f"  {label:22s}: {path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
