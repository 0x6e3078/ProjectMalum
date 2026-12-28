#!/usr/bin/env python3
"""Repository hygiene, secret, binary, and portability audit for Project Malum.

Checks:
  1. All tracked files: no proprietary Apple binaries (Mach-O, IPSW, DMG, metallib, kernelcache).
  2. All tracked text files: no private keys or credentials.
  3. Active modules and governance files: no hardcoded workstation/scratch paths,
     no misplaced Python shebangs, no stale pre-rename vma2_el2 references,
     and no NDEBUG-elided assert() calls inside malum-air2v3d/tests/.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

ACTIVE_DIRS = (
    "core",
    "drivers",
    "boards",
    "malum-xlate",
    "malum-metal",
    "malum-air2v3d",
    "malum-audio",
    "malum-bmc",
    "scripts",
    "tests",
    ".github",
)

ACTIVE_ROOT_FILES = (
    "README.md",
    "ROADMAP.md",
    "AGENTS.md",
    "CONTRIBUTING.md",
    "SECURITY.md",
    "pyproject.toml",
    ".clang-format",
    ".editorconfig",
)

SELF_EXEMPT_PATH_CHECK = {
    "scripts/audit_repo.py",
    "tests/test_repo_portability.py",
}

PRIVATE_PATH_PATTERNS = (
    (re.compile(r"/mnt/[a-zA-Z]/Users/"), "hardcoded Windows/WSL user path"),
    (re.compile(r"[A-Za-z]:\\Users\\"), "hardcoded Windows user path"),
    (re.compile(r"/home/[A-Za-z0-9._-]+/"), "hardcoded Linux home directory path"),
    (re.compile(r"/mnt/build/"), "hardcoded /mnt/build scratch path"),
    (re.compile(r"Snapintosh-latest"), "hardcoded private scratch directory"),
    (re.compile(r"\.gemini/antigravity/"), "hardcoded agent scratch path"),
)

SECRET_PATTERNS = (
    (re.compile(r"-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----"), "private key material"),
    (re.compile(r"\bghp_[A-Za-z0-9]{20,}\b"), "GitHub personal access token"),
    (re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b"), "GitHub fine-grained token"),
    (re.compile(r"\bAKIA[0-9A-Z]{16}\b"), "AWS access key ID"),
)

FORBIDDEN_EXTENSIONS = {
    ".ipsw",
    ".dmg",
    ".metallib",
    ".dylib",
    ".macho",
}

MACHO_MAGICS = (
    b"\xcf\xfa\xed\xfe",  # MH_MAGIC_64
    b"\xfe\xed\xfa\xcf",  # MH_CIGAM_64
    b"\xce\xfa\xed\xfe",  # MH_MAGIC
    b"\xfe\xed\xfa\xce",  # MH_CIGAM
    b"\xca\xfe\xba\xbe",  # FAT_MAGIC
    b"\xbe\xba\xfe\xca",  # FAT_CIGAM
)


def list_files(scan_root: Path, use_git: bool) -> list[str]:
    if use_git:
        try:
            out = subprocess.check_output(["git", "ls-files", "-z"], cwd=scan_root)
            return [p for p in out.decode("utf-8", errors="surrogateescape").split("\0") if p]
        except (subprocess.CalledProcessError, FileNotFoundError):
            pass
    files: list[str] = []
    for p in scan_root.rglob("*"):
        if p.is_file() and ".git" not in p.parts:
            files.append(p.relative_to(scan_root).as_posix())
    return sorted(files)


def is_active_file(rel: str) -> bool:
    if rel in ACTIVE_ROOT_FILES:
        return True
    first = rel.split("/", 1)[0]
    return first in ACTIVE_DIRS


def audit_tree(scan_root: Path, use_git: bool = True) -> tuple[list[str], int, int]:
    violations: list[str] = []
    tracked = list_files(scan_root, use_git=use_git)

    for rel in tracked:
        path = scan_root / rel
        if not path.is_file():
            continue

        suffix = path.suffix.lower()
        name_lower = path.name.lower()
        if suffix in FORBIDDEN_EXTENSIONS or name_lower.startswith("kernelcache"):
            violations.append(f"{rel}: forbidden proprietary binary artifact")
            continue

        try:
            raw = path.read_bytes()
        except OSError as exc:
            violations.append(f"{rel}: failed to read file ({exc})")
            continue

        if len(raw) >= 4 and raw[:4] in MACHO_MAGICS:
            violations.append(f"{rel}: tracked Mach-O binary detected")
            continue

        if b"\x00" in raw[:4096]:
            continue

        text = raw.decode("utf-8", errors="replace")
        lines = text.splitlines()

        # Secret scan runs across ALL tracked text files (not just active modules)
        if rel not in SELF_EXEMPT_PATH_CHECK:
            for lineno, line in enumerate(lines, 1):
                for rx, desc in SECRET_PATTERNS:
                    if rx.search(line):
                        violations.append(f"{rel}:{lineno}: {desc}")

        if not is_active_file(rel):
            continue

        if rel not in SELF_EXEMPT_PATH_CHECK:
            for lineno, line in enumerate(lines, 1):
                for rx, desc in PRIVATE_PATH_PATTERNS:
                    if rx.search(line):
                        violations.append(f"{rel}:{lineno}: {desc}")

        if rel.endswith(".py") and rel not in SELF_EXEMPT_PATH_CHECK:
            for lineno, line in enumerate(lines[:5], 1):
                if lineno > 1 and line.startswith("#!"):
                    violations.append(f"{rel}:{lineno}: misplaced shebang (must be on line 1)")
            for lineno, line in enumerate(lines, 1):
                if re.search(r"""["']vma2_el2\.[Sc]["']""", line):
                    violations.append(f"{rel}:{lineno}: stale vma2_el2 source reference (use malum_el2)")

        if rel.startswith("malum-air2v3d/tests/") and rel.endswith((".cpp", ".cc", ".c", ".h", ".hpp")):
            for lineno, line in enumerate(lines, 1):
                if re.search(r"\bassert\s*\(", line):
                    violations.append(
                        f"{rel}:{lineno}: bare assert() is stripped in Release (-DNDEBUG) builds; use MALUM_CHECK()"
                    )

    active_count = sum(1 for r in tracked if is_active_file(r))
    return violations, len(tracked), active_count


def main() -> int:
    ap = argparse.ArgumentParser(description="Project Malum repository hygiene and portability audit")
    ap.add_argument(
        "--scan-root",
        type=Path,
        default=None,
        help="Optional directory to audit without git ls-files (used by negative/mutation tests)",
    )
    args = ap.parse_args()

    if args.scan_root is not None:
        scan_root = args.scan_root.resolve()
        use_git = False
    else:
        scan_root = Path(__file__).resolve().parent.parent
        use_git = True

    violations, total_count, active_count = audit_tree(scan_root, use_git=use_git)
    if violations:
        print(f"[AUDIT] FAILED with {len(violations)} violation(s):", file=sys.stderr)
        for v in violations:
            print(f"  - {v}", file=sys.stderr)
        return 1

    print(
        f"[AUDIT] PASS ({total_count} files checked for binaries/secrets; "
        f"{active_count} active files scanned for paths/hygiene)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
