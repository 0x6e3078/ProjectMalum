#!/usr/bin/env bash
# malum-quiet.sh — apply or undo the Pi 5 daemon diet on a running Malum install.
#
# The daemon list is not kept here. It is read from IDLE_DAEMONS (system domain) and
# IDLE_AGENTS (per-user gui/<uid> domain) in boards/raspberry-pi-5/installer/build_nvme_image.py, the same
# launchd labels that build_nvme_image.py writes into launchd's disabled overrides when
# it builds an image. Use this script on an image built before those lists existed or
# changed, or to --undo them for a before/after load benchmark.
#
# Safety: refuses any label that matches the protected denylist (WindowServer,
# loginwindow, launchd, logd, mds, networking, auth, keychain), even if it appears in
# the source lists.
#
# Compatible with stock macOS Bash 3.2 (no Bash 4+ features).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SOURCE_FILE="${SCRIPT_DIR}/../boards/raspberry-pi-5/installer/build_nvme_image.py"

# Print the string items of a Python tuple assignment "NAME = (...)", one per line.
read_label_tuple() {
    awk -v name="$1" '
        !found && index($0, name " = (") == 1 { found = 1 }
        found {
            line = $0
            while (match(line, /"[^"]*"/)) {
                print substr(line, RSTART + 1, RLENGTH - 2)
                line = substr(line, RSTART + RLENGTH)
            }
            if (index($0, ")")) exit
        }' "$2"
}

# ---------------------------------------------------------------------------
# Protected safety denylist: NEVER disable core desktop, init, logging,
# Spotlight (mds), networking, authentication, or keychain services.
# ---------------------------------------------------------------------------
is_protected_name() {
    local lower
    lower="$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')"
    case "$lower" in
        windowserver|loginwindow|launchd|logd|mds|mds_stores|mdworker|mdbulkimport|\
        dock|finder|systemuiserver|cfprefsd|distnoted|usereventagent|notifyd|\
        fseventsd|diskarbitrationd|coreaudiod|powerd|thermald|watchdogd|\
        kernelmanagerd|kextd|syspolicyd|\
        configd|mdnsresponder|mdnsresponderhelper|networkd|netbiosd|discoveryd|\
        airportd|wifid|wifiagent|symptomsd|nehelper|nesessionmanager|racoon|\
        bootpd|dhcpd|ipconfiguration|sshd|sshd-keygen-wrapper|\
        opendirectoryd|securityd|secd|securityagent|authd|authorizationhost|\
        trustd|akd|ctkd|directoryservice|usermanagerd|coreauthd|accountsd|\
        tccd|amfid|endpointsecurityd|sandboxd|sudo|su)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

is_protected_label() {
    local lower
    lower="$(printf '%s' "$1" | tr '[:upper:]' '[:lower:]')"
    case "$lower" in
        *windowserver*|*loginwindow*|*launchd*|*.logd|*metadata.mds*|*.mds|\
        *configd*|*mdnsresponder*|*opendirectoryd*|*securityd*|*.secd|\
        *.authd|*trustd*|*coreauthd*|*.tccd|*amfid*|*openssh*|*sshd*)
            return 0
            ;;
    esac
    # Also check the last label component as a program name (a label ending in .wifid -> wifid).
    is_protected_name "${1##*.}"
}

usage() {
    cat <<'EOF'
Usage: malum-quiet.sh [OPTIONS]

Disable (or re-enable) the background daemons and agents listed in IDLE_DAEMONS and
IDLE_AGENTS in boards/raspberry-pi-5/installer/build_nvme_image.py, with launchctl in the system domain
(daemons) and the gui/<uid> domain (agents).

Options:
  --dry-run            Print launchctl commands without executing them (no root needed)
  --undo               Re-enable the labels via 'launchctl enable' instead of disabling
  --list               List the labels, their domain, and whether a plist declares them
  --only <a,b,...>     Comma-separated subset of the listed labels to target
  --uid <uid>          Console user UID for the agents (default: auto-detect, else 501)
  --source <path>      build_nvme_image.py to read the lists from
                       (default: ../boards/raspberry-pi-5/installer/build_nvme_image.py next to this script)
  --system-root <dir>  Root prefix for /System/Library/Launch* in --list (default: /)
  -h, --help           Show this help message

Notes:
  - Must be run as root (e.g. sudo ./scripts/malum-quiet.sh) unless --dry-run or --list.
  - To change what gets disabled, edit IDLE_DAEMONS / IDLE_AGENTS in
    build_nvme_image.py; new images pick the change up at build time.
  - Protected services (WindowServer, loginwindow, launchd, logd, mds, networking,
    auth, keychain) can never be disabled by this script.
EOF
}

detect_console_uid() {
    if [ -n "${SUDO_UID:-}" ] && [[ "${SUDO_UID}" =~ ^[0-9]+$ ]] && [ "${SUDO_UID}" -ne 0 ]; then
        printf '%s\n' "${SUDO_UID}"
        return 0
    fi
    if [ -e /dev/console ]; then
        local cuid=""
        cuid="$(stat -f %u /dev/console 2>/dev/null || true)"
        if [ -n "$cuid" ] && [[ "$cuid" =~ ^[0-9]+$ ]] && [ "$cuid" -ne 0 ]; then
            printf '%s\n' "$cuid"
            return 0
        fi
    fi
    printf '501\n'
}

# Print the Label of a plist file (binary or XML), or nothing.
read_plist_label() {
    local plist="$1"
    local plistbuddy="${MALUM_QUIET_PLISTBUDDY:-/usr/libexec/PlistBuddy}"
    if [ -x "$plistbuddy" ]; then
        "$plistbuddy" -c "Print :Label" "$plist" 2>/dev/null || true
        return 0
    fi
    if command -v python3 >/dev/null 2>&1; then
        python3 -c '
import plistlib, sys
try:
    with open(sys.argv[1], "rb") as fh:
        data = plistlib.load(fh)
except Exception:
    sys.exit(0)
label = data.get("Label") if isinstance(data, dict) else None
if isinstance(label, str):
    print(label)
' "$plist"
    fi
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
MODE="apply"
DRY_RUN=0
ACTION="disable"
ONLY_LIST=""
TARGET_UID=""
SYSTEM_ROOT="/"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --undo)
            ACTION="enable"
            shift
            ;;
        --list)
            MODE="list"
            shift
            ;;
        --only)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --only requires a comma-separated list of launchd labels" >&2
                exit 2
            fi
            ONLY_LIST="$2"
            shift 2
            ;;
        --uid)
            if [ "$#" -lt 2 ] || ! [[ "$2" =~ ^[0-9]+$ ]]; then
                echo "ERROR: --uid requires a non-negative integer" >&2
                exit 2
            fi
            TARGET_UID="$2"
            shift 2
            ;;
        --source)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --source requires a file path" >&2
                exit 2
            fi
            SOURCE_FILE="$2"
            shift 2
            ;;
        --system-root)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --system-root requires a directory path" >&2
                exit 2
            fi
            SYSTEM_ROOT="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown option '$1' (see --help)" >&2
            exit 2
            ;;
    esac
done

if [ -z "$TARGET_UID" ]; then
    TARGET_UID="$(detect_console_uid)"
fi
ROOT_PREFIX="${SYSTEM_ROOT%/}"

# ---------------------------------------------------------------------------
# Load IDLE_DAEMONS / IDLE_AGENTS and enforce the safety denylist up front.
# TARGETS entries are "domain|label".
# ---------------------------------------------------------------------------
if [ ! -f "$SOURCE_FILE" ]; then
    echo "ERROR: daemon list source not found: $SOURCE_FILE (pass --source)" >&2
    exit 1
fi

TARGETS=()
load_targets() {
    local tuple="$1" domain="$2" count=0 label
    while IFS= read -r label; do
        if ! [[ "$label" =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]]; then
            echo "ERROR: invalid launchd label '$label' in $tuple ($SOURCE_FILE)" >&2
            exit 1
        fi
        if is_protected_label "$label"; then
            echo "ERROR: refusing protected service '$label' listed in $tuple ($SOURCE_FILE)" >&2
            exit 1
        fi
        TARGETS+=("${domain}|${label}")
        count=$((count + 1))
    done < <(read_label_tuple "$tuple" "$SOURCE_FILE")
    if [ "$count" -eq 0 ]; then
        echo "ERROR: could not read $tuple from $SOURCE_FILE" >&2
        exit 1
    fi
}
load_targets IDLE_DAEMONS "system"
load_targets IDLE_AGENTS "gui/${TARGET_UID}"

if [ -n "$ONLY_LIST" ]; then
    SELECTED=()
    IFS=',' read -r -a _raw_only <<< "$ONLY_LIST"
    for item in "${_raw_only[@]}"; do
        item="${item#"${item%%[![:space:]]*}"}"
        item="${item%"${item##*[![:space:]]}"}"
        [ -z "$item" ] && continue
        if is_protected_label "$item"; then
            echo "ERROR: refusing to touch protected service '$item' (desktop/init/logging/mds/networking/auth/keychain)." >&2
            exit 1
        fi
        matched=0
        for t in "${TARGETS[@]}"; do
            if [ "${t#*|}" = "$item" ]; then
                SELECTED+=("$t")
                matched=1
            fi
        done
        if [ "$matched" -eq 0 ]; then
            echo "ERROR: '$item' is not in IDLE_DAEMONS or IDLE_AGENTS ($SOURCE_FILE)" >&2
            exit 2
        fi
    done
    if [ "${#SELECTED[@]}" -eq 0 ]; then
        echo "ERROR: --only produced an empty target list" >&2
        exit 2
    fi
    TARGETS=("${SELECTED[@]}")
fi

# ---------------------------------------------------------------------------
# --list mode
# ---------------------------------------------------------------------------
if [ "$MODE" = "list" ]; then
    printf 'Malum daemon diet (source=%s, gui_uid=%s, root=%s)\n\n' "$SOURCE_FILE" "$TARGET_UID" "$SYSTEM_ROOT"
    printf '%-48s  %s\n' "LAUNCHD TARGET" "PLIST"
    for t in "${TARGETS[@]}"; do
        domain="${t%%|*}"
        label="${t#*|}"
        dir="${ROOT_PREFIX}/System/Library/LaunchAgents"
        [ "$domain" = "system" ] && dir="${ROOT_PREFIX}/System/Library/LaunchDaemons"
        found="(no plist with this Label)"
        for plist in "$dir"/*.plist; do
            [ -f "$plist" ] || continue
            if [ "$(read_plist_label "$plist")" = "$label" ]; then
                found="$plist"
                break
            fi
        done
        printf '%-48s  %s\n' "${domain}/${label}" "$found"
    done
    exit 0
fi

# ---------------------------------------------------------------------------
# Apply / --undo / --dry-run
# ---------------------------------------------------------------------------
if [ "$DRY_RUN" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: malum-quiet.sh must be run as root (try: sudo $0), or pass --dry-run / --list." >&2
    exit 1
fi

applied=0
for t in "${TARGETS[@]}"; do
    target="${t%%|*}/${t#*|}"
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run] launchctl %s %s\n' "$ACTION" "$target"
    else
        printf '[%s] launchctl %s %s\n' "$ACTION" "$ACTION" "$target"
        launchctl "$ACTION" "$target"
    fi
    applied=$((applied + 1))
done

if [ "$DRY_RUN" -eq 1 ]; then
    printf '\nDry run complete: %d launchd target(s) would be %sd (no changes made).\n' "$applied" "$ACTION"
else
    printf '\nDone: %d launchd target(s) %sd. Reboot (or log out/in for agents) for running instances to stop.\n' "$applied" "$ACTION"
fi
