#!/bin/bash
# Local-only immutable shader seed cache harvester for MalumV3DMetal.
#
# Harvests verified MFV3DSC1 / WS-NIR-1 shader cache entries already compiled on
# THIS machine (from the local user / WindowServer / app sandbox caches) into a
# root-owned, read-only seed directory versioned by MalumV3DMetal's LC_UUID:
#   /Library/Malum/ShaderSeed/<lc_uuid_hex>/
# and optionally stages it into:
#   <MalumV3DMetal.bundle>/Contents/Resources/SeedCache/<lc_uuid_hex>/
#
# Zero Apple shaders are redistributed; zero macOS sandbox entitlements change.
set -euo pipefail

BUNDLE="${MALUM_BUNDLE:-/System/Library/Extensions/MalumV3DMetal.bundle}"
SEED_ROOT="${MALUM_SEED_ROOT:-/Library/Malum/ShaderSeed}"
MAX_BYTES="${MALUM_SEED_MAX_BYTES:-$((32 * 1024 * 1024))}"

usage() {
    echo "Usage: sudo $0 [--bundle PATH] [--seed-root PATH] [--stage]" >&2
    exit 2
}

STAGE=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --bundle) BUNDLE="$2"; shift 2 ;;
        --seed-root) SEED_ROOT="$2"; shift 2 ;;
        --stage) STAGE=1; shift ;;
        -h|--help) usage ;;
        *) usage ;;
    esac
done

BIN="$BUNDLE/Contents/MacOS/MalumV3DMetal"
if [[ ! -f "$BIN" ]]; then
    echo "malum-shader-seed: bundle binary not found: $BIN" >&2
    exit 1
fi

UUID="$(dwarfdump --uuid "$BIN" 2>/dev/null | awk '/arm64/{gsub(/-/, "", $2); print tolower($2); exit}' || true)"
if [[ ! "$UUID" =~ ^[0-9a-f]{32}$ ]]; then
    echo "malum-shader-seed: could not read arm64 LC_UUID from $BIN" >&2
    exit 1
fi

DEST="$SEED_ROOT/$UUID"
TMP="${DEST}.staging.$$"
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

python3 - "$TMP" "$MAX_BYTES" << 'PY'
import glob, os, shutil, sys

tmp_dir = sys.argv[1]
max_bytes = int(sys.argv[2])
valid_magics = (b"MFV3DSC1", b"WS-NIR-1")
hex_chars = set("0123456789abcdef")

roots = [
    "/var/folders/*/*/C/com.malum.MalumV3DMetal",
    "/var/folders/*/*/C/*/com.malum.MalumV3DMetal",
    "/Users/*/Library/Containers/*/Data/Library/Caches/com.malum.MalumV3DMetal",
]

candidates = {}
for pat in roots:
    for d in glob.glob(pat):
        if not os.path.isdir(d) or os.path.islink(d):
            continue
        try:
            for name in os.listdir(d):
                if len(name) != 64 or any(c not in hex_chars for c in name):
                    continue
                fp = os.path.join(d, name)
                st = os.lstat(fp)
                if not os.path.isfile(fp) or os.path.islink(fp) or st.st_size < 88:
                    continue
                with open(fp, "rb") as f:
                    magic = f.read(8)
                if magic not in valid_magics:
                    continue
                if name not in candidates or st.st_mtime > candidates[name][0]:
                    candidates[name] = (st.st_mtime, st.st_size, fp)
        except OSError:
            continue

total = 0
copied = 0
for name, (_, size, fp) in sorted(candidates.items(), key=lambda kv: -kv[1][0]):
    if total + size > max_bytes:
        continue
    dst = os.path.join(tmp_dir, name)
    shutil.copyfile(fp, dst)
    os.chmod(dst, 0o444)
    total += size
    copied += 1

print(f"malum-shader-seed: harvested {copied} verified entries ({total // 1024} KiB)")
PY

chown -R 0:0 "$TMP"
chmod 0555 "$TMP"
rm -rf "$DEST"
mv "$TMP" "$DEST"
trap - EXIT

if [[ "$STAGE" -eq 1 ]]; then
    TARGET="$BUNDLE/Contents/Resources/SeedCache/$UUID"
    mkdir -p "$(dirname "$TARGET")"
    rm -rf "$TARGET"
    cp -a "$DEST" "$TARGET"
    chown -R 0:0 "$TARGET"
    chmod 0555 "$TARGET"
    chmod 0444 "$TARGET"/* 2>/dev/null || true
    echo "malum-shader-seed: staged read-only seed cache at $TARGET"
fi
