#!/usr/bin/env bash
# malum-time-mdns.sh — Phase 17 (Time & Names) for Project Malum on Raspberry Pi 5.
#
# Configures and verifies:
#   1. Automatic NTP clock sync (timed + one-shot sntp step once en0 is online),
#      needed on Pi 5 boards without an RTC battery where RavynPi5RTC boots at
#      the build floor (RTCPlausible=0) until NTP writes real wall-clock time.
#   2. mDNS / Bonjour (.local) discovery and advertising over RP1 Ethernet (en0)
#      via mDNSResponder, SystemConfiguration hardware detection, and LocalHostName.
#
# LaunchDaemon labels are discovered dynamically by scanning
# /System/Library/LaunchDaemons plists for each daemon's executable path rather
# than hardcoding labels.
#
# Compatible with stock macOS Bash 3.2 (no Bash 4+ features).

set -euo pipefail

DEFAULT_NTP_SERVER="time.apple.com"
DEFAULT_IFACE="en0"
DEFAULT_WAIT_TIMEOUT="60"
DEFAULT_POLL_INTERVAL="2"
DEFAULT_FALLBACK_HOSTNAME="malum-pi5"
DAEMON_LABEL="local.malum.time-mdns"

MODE="apply"
DRY_RUN=0
NTP_ONLY=0
MDNS_ONLY=0
NO_WAIT=0
NO_SNTP=0
NO_DETECT=0
NTP_SERVER="$DEFAULT_NTP_SERVER"
HOSTNAME_ARG=""
IFACE="$DEFAULT_IFACE"
WAIT_TIMEOUT="$DEFAULT_WAIT_TIMEOUT"
POLL_INTERVAL="$DEFAULT_POLL_INTERVAL"
SYSTEM_ROOT=""
DATA_ROOT=""

usage() {
    cat <<'EOF'
Usage: malum-time-mdns.sh [OPTIONS]

Configure or inspect NTP time sync (timed + sntp) and mDNS/Bonjour (.local)
over Ethernet (en0) on a Raspberry Pi 5 running macOS 27.2.1 (Project Malum).

Modes (mutually exclusive; default: --apply):
  --apply                  Configure NTP and mDNS once en0 is online (default)
  --status                 Show read-only RTC, en0, NTP, and mDNS diagnostics
  --install-daemon         Install boot LaunchDaemon (local.malum.time-mdns)
  --uninstall-daemon       Remove boot LaunchDaemon and installed helper script

Options:
  --dry-run                Print planned actions without changing system state
  --ntp-only               Only configure NTP (skip mDNS/Bonjour steps)
  --mdns-only              Only configure mDNS/Bonjour (skip NTP steps)
  --ntp-server <host>      NTP server hostname or IP (default: time.apple.com)
  --hostname <name>        Set ComputerName, LocalHostName (.local), and HostName
  --iface <ifname>         Network interface to wait for (default: en0)
  --wait-timeout <sec>     Seconds to wait for interface online (default: 60)
  --poll-interval <sec>    Seconds between interface polls (default: 2)
  --no-wait                Do not wait for interface to acquire an IP address
  --no-sntp                Skip initial one-shot 'sntp -sS' clock step
  --no-detect              Skip 'networksetup -detectnewhardware'
  --system-root <dir>      Root prefix for /System/Library/LaunchDaemons (default: /)
  --data-root <dir>        Root prefix for /Library and /usr/local (default: /)
  -h, --help               Show this help message

Notes:
  - --apply, --install-daemon, and --uninstall-daemon require root unless --dry-run.
  - --status never modifies system state and does not require root.
  - On battery-less Pi 5 boards, RavynPi5RTC starts at the build floor epoch
    (RTCPlausible=0). Running 'sntp -sS' once en0 is up steps the wall clock
    immediately and writes the epoch back to the DA9091 PMIC RTC via IORTC.
EOF
}

die() {
    printf 'malum-time-mdns: error: %s\n' "$*" >&2
    exit 1
}

warn() {
    printf 'malum-time-mdns: warning: %s\n' "$*" >&2
}

info() {
    printf '[malum-time-mdns] %s\n' "$*"
}

is_root() {
    [ "$(id -u)" -eq 0 ]
}

validate_ntp_server() {
    local host="$1"
    [ -n "$host" ] || return 1
    [ "${#host}" -le 253 ] || return 1
    case "$host" in
        -*|*-|*..*|.*|*.)
            return 1
            ;;
    esac
    printf '%s' "$host" | grep -Eq '^[A-Za-z0-9][A-Za-z0-9.-]*$'
}

validate_hostname() {
    local name="$1"
    [ -n "$name" ] || return 1
    [ "${#name}" -le 63 ] || return 1
    case "$name" in
        -*|*-)
            return 1
            ;;
    esac
    printf '%s' "$name" | grep -Eq '^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$'
}

validate_iface() {
    printf '%s' "$1" | grep -Eq '^[a-z]+[0-9]+$'
}

validate_uint() {
    printf '%s' "$1" | grep -Eq '^[0-9]+$'
}

validate_pos_int() {
    printf '%s' "$1" | grep -Eq '^[1-9][0-9]*$'
}

find_plistbuddy() {
    if command -v PlistBuddy >/dev/null 2>&1; then
        command -v PlistBuddy
    elif [ -x /usr/libexec/PlistBuddy ]; then
        printf '%s\n' "/usr/libexec/PlistBuddy"
    else
        return 1
    fi
}

plist_get_key() {
    local plist="$1"
    local key="$2"
    local pb=""
    if pb="$(find_plistbuddy 2>/dev/null)"; then
        "$pb" -c "Print :$key" "$plist" 2>/dev/null || return 1
        return 0
    fi
    if command -v python3 >/dev/null 2>&1; then
        python3 -c '
import plistlib, sys
with open(sys.argv[1], "rb") as fh:
    data = plistlib.load(fh)
cur = data
for part in sys.argv[2].split(":"):
    if not part:
        continue
    if isinstance(cur, list):
        idx = int(part)
        cur = cur[idx]
    elif isinstance(cur, dict) and part in cur:
        cur = cur[part]
    else:
        sys.exit(1)
if isinstance(cur, bool):
    print("true" if cur else "false")
else:
    print(cur)
' "$plist" "$key" 2>/dev/null || return 1
        return 0
    fi
    return 1
}

# Dynamically discover launchd label(s) in /System/Library/LaunchDaemons whose
# Program or ProgramArguments[0] basename matches $1.
discover_daemon_labels() {
    local target_base="$1"
    local daemon_dir="${SYSTEM_ROOT}/System/Library/LaunchDaemons"
    local plist=""
    local prog=""
    local base=""
    local label=""
    local found=0

    [ -d "$daemon_dir" ] || return 0
    for plist in "$daemon_dir"/*.plist; do
        [ -f "$plist" ] || continue
        prog="$(plist_get_key "$plist" "ProgramArguments:0" 2>/dev/null || true)"
        if [ -z "$prog" ]; then
            prog="$(plist_get_key "$plist" "Program" 2>/dev/null || true)"
        fi
        [ -n "$prog" ] || continue
        base="${prog##*/}"
        if [ "$base" = "$target_base" ]; then
            label="$(plist_get_key "$plist" "Label" 2>/dev/null || true)"
            if [ -n "$label" ]; then
                printf '%s\n' "$label"
                found=1
            fi
        fi
    done
    if [ "$found" -eq 0 ]; then
        return 0
    fi
}

run_cmd() {
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run]'
        local arg=""
        for arg in "$@"; do
            printf ' %q' "$arg"
        done
        printf '\n'
        return 0
    fi
    "$@"
}

# Check whether $IFACE is UP, RUNNING, and has an assigned non-loopback IPv4 or IPv6 address.
iface_is_online() {
    local ifname="$1"
    local out=""
    if ! command -v ifconfig >/dev/null 2>&1; then
        return 1
    fi
    out="$(ifconfig "$ifname" 2>/dev/null || true)"
    [ -n "$out" ] || return 1
    printf '%s\n' "$out" | grep -Eq 'flags=.*<.*UP.*RUNNING.*>|flags=.*<.*RUNNING.*UP.*>' || return 1
    if printf '%s\n' "$out" | grep -Eq '^[[:space:]]+inet[[:space:]]+[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+'; then
        if ! printf '%s\n' "$out" | grep -Eq '^[[:space:]]+inet[[:space:]]+127\.'; then
            return 0
        fi
    fi
    if printf '%s\n' "$out" | grep -Eq '^[[:space:]]+inet6[[:space:]]+[0-9a-fA-F:]+'; then
        return 0
    fi
    return 1
}

wait_for_iface() {
    local ifname="$1"
    local timeout="$2"
    local interval="$3"
    local elapsed=0

    if iface_is_online "$ifname"; then
        info "interface $ifname is online"
        return 0
    fi
    if [ "$timeout" -eq 0 ]; then
        warn "interface $ifname is not online (wait-timeout=0)"
        return 1
    fi
    info "waiting up to ${timeout}s for $ifname to come online..."
    while [ "$elapsed" -lt "$timeout" ]; do
        sleep "$interval"
        elapsed=$((elapsed + interval))
        if iface_is_online "$ifname"; then
            info "interface $ifname came online after ${elapsed}s"
            return 0
        fi
    done
    warn "timed out after ${timeout}s waiting for $ifname to acquire an address"
    return 1
}

read_mdns_no_multicast() {
    local pref="${DATA_ROOT}/Library/Preferences/com.apple.mDNSResponder.plist"
    if [ ! -f "$pref" ]; then
        printf 'unset\n'
        return 0
    fi
    local val=""
    val="$(plist_get_key "$pref" "NoMulticastAdvertisements" 2>/dev/null || true)"
    case "$val" in
        1|true|TRUE|YES|yes)
            printf 'true\n'
            ;;
        0|false|FALSE|NO|no)
            printf 'false\n'
            ;;
        *)
            printf 'unset\n'
            ;;
    esac
}

clear_mdns_no_multicast() {
    local pref="${DATA_ROOT}/Library/Preferences/com.apple.mDNSResponder.plist"
    local state=""
    state="$(read_mdns_no_multicast)"
    if [ "$state" != "true" ]; then
        info "mDNS multicast advertisements already enabled (NoMulticastAdvertisements=${state})"
        return 0
    fi
    info "re-enabling mDNS multicast advertisements in $pref"
    local pb=""
    if pb="$(find_plistbuddy 2>/dev/null)"; then
        run_cmd "$pb" -c "Set :NoMulticastAdvertisements false" "$pref"
    elif command -v defaults >/dev/null 2>&1; then
        run_cmd defaults write "$pref" NoMulticastAdvertisements -bool false
    else
        warn "neither PlistBuddy nor defaults available to clear NoMulticastAdvertisements"
    fi
}

kickstart_or_reload_daemon() {
    local label="$1"
    local proc_name="$2"
    local rc=0

    if [ "$DRY_RUN" -eq 1 ]; then
        run_cmd launchctl kickstart -k "system/${label}"
        return 0
    fi

    launchctl kickstart -k "system/${label}" || rc=$?
    if [ "$rc" -eq 0 ]; then
        return 0
    fi

    warn "launchctl kickstart -k system/${label} failed (rc=${rc}); using SIP-safe non-fatal reload for ${proc_name}"
    if [ "$proc_name" = "mDNSResponder" ]; then
        if command -v dscacheutil >/dev/null 2>&1; then
            dscacheutil -flushcache 2>/dev/null || true
        fi
        if command -v killall >/dev/null 2>&1; then
            killall -HUP mDNSResponder 2>/dev/null || true
        fi
    elif [ "$proc_name" = "timed" ]; then
        if command -v killall >/dev/null 2>&1; then
            killall -HUP timed 2>/dev/null || true
        fi
    fi
    return 0
}

configure_ntp() {
    local iface_online="$1"
    local labels=""
    local label=""

    info "configuring NTP (server=${NTP_SERVER})"
    labels="$(discover_daemon_labels "timed")"
    if [ -n "$labels" ]; then
        while IFS= read -r label; do
            [ -n "$label" ] || continue
            run_cmd launchctl enable "system/${label}"
        done <<EOF
$labels
EOF
    else
        warn "no LaunchDaemon plist found for timed under ${SYSTEM_ROOT}/System/Library/LaunchDaemons"
    fi

    if command -v systemsetup >/dev/null 2>&1; then
        run_cmd systemsetup -setnetworktimeserver "$NTP_SERVER"
        run_cmd systemsetup -setusingnetworktime on
    else
        warn "systemsetup not found; skipping network time configuration"
    fi

    if [ "$NO_SNTP" -eq 0 ]; then
        if [ "$DRY_RUN" -eq 1 ] || [ "$iface_online" -eq 1 ]; then
            if command -v sntp >/dev/null 2>&1; then
                info "performing one-shot sntp clock step against ${NTP_SERVER}"
                if ! run_cmd sntp -sS "$NTP_SERVER"; then
                    warn "sntp -sS ${NTP_SERVER} failed (timed will retry in background)"
                fi
            else
                warn "sntp not found; relying on timed for clock sync"
            fi
        else
            warn "skipping one-shot sntp step because ${IFACE} is not online yet"
        fi
    fi

    if [ -n "$labels" ]; then
        while IFS= read -r label; do
            [ -n "$label" ] || continue
            kickstart_or_reload_daemon "$label" "timed"
        done <<EOF
$labels
EOF
    fi
}

configure_mdns() {
    local labels=""
    local helper_labels=""
    local label=""
    local target_host=""
    local current_local=""

    info "configuring mDNS / Bonjour (.local) on ${IFACE}"
    labels="$(discover_daemon_labels "mDNSResponder")"
    helper_labels="$(discover_daemon_labels "mDNSResponderHelper")"

    if [ -n "$labels" ]; then
        while IFS= read -r label; do
            [ -n "$label" ] || continue
            run_cmd launchctl enable "system/${label}"
        done <<EOF
$labels
EOF
    else
        warn "no LaunchDaemon plist found for mDNSResponder under ${SYSTEM_ROOT}/System/Library/LaunchDaemons"
    fi

    if [ -n "$helper_labels" ]; then
        while IFS= read -r label; do
            [ -n "$label" ] || continue
            run_cmd launchctl enable "system/${label}"
        done <<EOF
$helper_labels
EOF
    fi

    clear_mdns_no_multicast

    if [ -n "$HOSTNAME_ARG" ]; then
        target_host="$HOSTNAME_ARG"
    elif command -v scutil >/dev/null 2>&1; then
        current_local="$(scutil --get LocalHostName 2>/dev/null || true)"
        if [ -z "$current_local" ]; then
            target_host="$DEFAULT_FALLBACK_HOSTNAME"
            info "LocalHostName is unset; defaulting to ${target_host}"
        else
            info "keeping existing LocalHostName=${current_local} (${current_local}.local)"
        fi
    fi

    if [ -n "$target_host" ] && command -v scutil >/dev/null 2>&1; then
        run_cmd scutil --set ComputerName "$target_host"
        run_cmd scutil --set LocalHostName "$target_host"
        run_cmd scutil --set HostName "$target_host"
    fi

    if [ -n "$labels" ]; then
        while IFS= read -r label; do
            [ -n "$label" ] || continue
            kickstart_or_reload_daemon "$label" "mDNSResponder"
        done <<EOF
$labels
EOF
    fi
}

do_status() {
    printf '=== Malum Time & mDNS Status ===\n'
    printf 'UTC clock: %s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"

    printf '\n-- Hardware RTC (RavynPi5RTC) --\n'
    if command -v ioreg >/dev/null 2>&1; then
        local rtc_out=""
        rtc_out="$(ioreg -r -l -n RavynPi5RTC 2>/dev/null || true)"
        if [ -n "$rtc_out" ]; then
            printf '%s\n' "$rtc_out" | grep -E 'RTC(EpochSeconds|Plausible|BatteryLow|BatteryMicrovolts)' || printf '(no RTC properties matched)\n'
        else
            printf 'RavynPi5RTC: not present in IORegistry\n'
        fi
    else
        printf 'ioreg: unavailable\n'
    fi

    printf '\n-- Network Interface (%s) --\n' "$IFACE"
    if command -v ifconfig >/dev/null 2>&1; then
        local if_out=""
        if_out="$(ifconfig "$IFACE" 2>/dev/null || true)"
        if [ -n "$if_out" ]; then
            printf '%s\n' "$if_out" | grep -E 'flags=|inet |inet6 |status:' || printf '%s\n' "$if_out"
            if iface_is_online "$IFACE"; then
                printf 'Online: yes\n'
            else
                printf 'Online: no\n'
            fi
        else
            printf '%s: interface not found\n' "$IFACE"
        fi
    else
        printf 'ifconfig: unavailable\n'
    fi

    if command -v netstat >/dev/null 2>&1; then
        local mcast_out=""
        mcast_out="$(netstat -g -n 2>/dev/null | grep -E '224\.0\.0\.251|ff02::fb|01:00:5e:00:00:fb|33:33:00:00:00:fb' || true)"
        if [ -n "$mcast_out" ]; then
            printf 'mDNS multicast groups:\n%s\n' "$mcast_out"
        else
            printf 'mDNS multicast groups: none reported\n'
        fi
    fi

    printf '\n-- NTP (timed) --\n'
    local timed_labels=""
    timed_labels="$(discover_daemon_labels "timed")"
    printf 'timed launchd label(s): %s\n' "${timed_labels:-none}"
    if command -v systemsetup >/dev/null 2>&1; then
        systemsetup -getusingnetworktime 2>/dev/null || true
        systemsetup -getnetworktimeserver 2>/dev/null || true
    else
        printf 'systemsetup: unavailable\n'
    fi

    printf '\n-- mDNS / Bonjour (.local) --\n'
    local mdns_labels=""
    local helper_labels=""
    mdns_labels="$(discover_daemon_labels "mDNSResponder")"
    helper_labels="$(discover_daemon_labels "mDNSResponderHelper")"
    printf 'mDNSResponder launchd label(s): %s\n' "${mdns_labels:-none}"
    printf 'mDNSResponderHelper launchd label(s): %s\n' "${helper_labels:-none}"
    printf 'NoMulticastAdvertisements: %s\n' "$(read_mdns_no_multicast)"
    if command -v scutil >/dev/null 2>&1; then
        printf 'ComputerName: %s\n' "$(scutil --get ComputerName 2>/dev/null || printf '(unset)')"
        local lhn=""
        lhn="$(scutil --get LocalHostName 2>/dev/null || true)"
        if [ -n "$lhn" ]; then
            printf 'LocalHostName: %s (%s.local)\n' "$lhn" "$lhn"
        else
            printf 'LocalHostName: (unset)\n'
        fi
        printf 'HostName: %s\n' "$(scutil --get HostName 2>/dev/null || printf '(unset)')"
    else
        printf 'scutil: unavailable\n'
    fi
}

xml_escape() {
    printf '%s' "$1" | sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g'
}

do_install_daemon() {
    local dest_dir="${DATA_ROOT}/usr/local/libexec"
    local dest_script="${dest_dir}/malum-time-mdns.sh"
    local plist_dir="${DATA_ROOT}/Library/LaunchDaemons"
    local plist_path="${plist_dir}/${DAEMON_LABEL}.plist"
    local self_path="$0"

    local args_xml=""
    args_xml="${args_xml}        <string>/usr/local/libexec/malum-time-mdns.sh</string>
        <string>--apply</string>
        <string>--iface</string>
        <string>$(xml_escape "$IFACE")</string>
        <string>--ntp-server</string>
        <string>$(xml_escape "$NTP_SERVER")</string>
        <string>--wait-timeout</string>
        <string>$(xml_escape "$WAIT_TIMEOUT")</string>"
    if [ -n "$HOSTNAME_ARG" ]; then
        args_xml="${args_xml}
        <string>--hostname</string>
        <string>$(xml_escape "$HOSTNAME_ARG")</string>"
    fi
    if [ "$NTP_ONLY" -eq 1 ]; then
        args_xml="${args_xml}
        <string>--ntp-only</string>"
    fi
    if [ "$MDNS_ONLY" -eq 1 ]; then
        args_xml="${args_xml}
        <string>--mdns-only</string>"
    fi
    if [ "$NO_SNTP" -eq 1 ]; then
        args_xml="${args_xml}
        <string>--no-sntp</string>"
    fi

    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run] install -m 0755 %q %q\n' "$self_path" "$dest_script"
        printf '[dry-run] write LaunchDaemon plist %q (Label=%s)\n' "$plist_path" "$DAEMON_LABEL"
        run_cmd launchctl enable "system/${DAEMON_LABEL}"
        return 0
    fi

    mkdir -p "$dest_dir" "$plist_dir"
    cp "$self_path" "$dest_script"
    chmod 0755 "$dest_script"

    cat > "$plist_path" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>${DAEMON_LABEL}</string>
    <key>ProgramArguments</key>
    <array>
${args_xml}
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>StandardOutPath</key>
    <string>/var/log/malum-time-mdns.log</string>
    <key>StandardErrorPath</key>
    <string>/var/log/malum-time-mdns.log</string>
</dict>
</plist>
EOF
    chmod 0644 "$plist_path"
    if command -v launchctl >/dev/null 2>&1; then
        run_cmd launchctl enable "system/${DAEMON_LABEL}"
    fi
    info "installed ${dest_script} and ${plist_path}"
}

do_uninstall_daemon() {
    local dest_script="${DATA_ROOT}/usr/local/libexec/malum-time-mdns.sh"
    local plist_path="${DATA_ROOT}/Library/LaunchDaemons/${DAEMON_LABEL}.plist"

    if command -v launchctl >/dev/null 2>&1; then
        run_cmd launchctl bootout "system/${DAEMON_LABEL}" 2>/dev/null || true
        run_cmd launchctl disable "system/${DAEMON_LABEL}" 2>/dev/null || true
    fi
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run] rm -f %q %q\n' "$plist_path" "$dest_script"
        return 0
    fi
    rm -f "$plist_path" "$dest_script"
    info "removed ${plist_path} and ${dest_script}"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --apply)
            MODE="apply"
            shift
            ;;
        --status)
            MODE="status"
            shift
            ;;
        --install-daemon)
            MODE="install-daemon"
            shift
            ;;
        --uninstall-daemon)
            MODE="uninstall-daemon"
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --ntp-only)
            NTP_ONLY=1
            shift
            ;;
        --mdns-only)
            MDNS_ONLY=1
            shift
            ;;
        --no-wait)
            NO_WAIT=1
            shift
            ;;
        --no-sntp)
            NO_SNTP=1
            shift
            ;;
        --no-detect)
            NO_DETECT=1
            shift
            ;;
        --ntp-server)
            [ "$#" -ge 2 ] || die "--ntp-server requires a value"
            NTP_SERVER="$2"
            shift 2
            ;;
        --hostname)
            [ "$#" -ge 2 ] || die "--hostname requires a value"
            HOSTNAME_ARG="$2"
            shift 2
            ;;
        --iface)
            [ "$#" -ge 2 ] || die "--iface requires a value"
            IFACE="$2"
            shift 2
            ;;
        --wait-timeout)
            [ "$#" -ge 2 ] || die "--wait-timeout requires a value"
            WAIT_TIMEOUT="$2"
            shift 2
            ;;
        --poll-interval)
            [ "$#" -ge 2 ] || die "--poll-interval requires a value"
            POLL_INTERVAL="$2"
            shift 2
            ;;
        --system-root)
            [ "$#" -ge 2 ] || die "--system-root requires a value"
            SYSTEM_ROOT="${2%/}"
            shift 2
            ;;
        --data-root)
            [ "$#" -ge 2 ] || die "--data-root requires a value"
            DATA_ROOT="${2%/}"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die "unknown option: $1 (try --help)"
            ;;
    esac
done

if [ "$NTP_ONLY" -eq 1 ] && [ "$MDNS_ONLY" -eq 1 ]; then
    die "--ntp-only and --mdns-only cannot both be set"
fi
validate_ntp_server "$NTP_SERVER" || die "invalid --ntp-server: $NTP_SERVER"
if [ -n "$HOSTNAME_ARG" ]; then
    validate_hostname "$HOSTNAME_ARG" || die "invalid --hostname (must be RFC 1034/6762 label): $HOSTNAME_ARG"
fi
validate_iface "$IFACE" || die "invalid --iface: $IFACE"
validate_uint "$WAIT_TIMEOUT" || die "invalid --wait-timeout: $WAIT_TIMEOUT"
validate_pos_int "$POLL_INTERVAL" || die "invalid --poll-interval: $POLL_INTERVAL"

case "$MODE" in
    status)
        do_status
        ;;
    install-daemon)
        if [ "$DRY_RUN" -eq 0 ] && ! is_root; then
            die "--install-daemon must be run as root (or pass --dry-run)"
        fi
        do_install_daemon
        ;;
    uninstall-daemon)
        if [ "$DRY_RUN" -eq 0 ] && ! is_root; then
            die "--uninstall-daemon must be run as root (or pass --dry-run)"
        fi
        do_uninstall_daemon
        ;;
    apply)
        if [ "$DRY_RUN" -eq 0 ] && ! is_root; then
            die "--apply must be run as root (or pass --dry-run / --status)"
        fi
        if [ "$NO_DETECT" -eq 0 ] && command -v networksetup >/dev/null 2>&1; then
            run_cmd networksetup -detectnewhardware
        fi
        iface_online=0
        if [ "$DRY_RUN" -eq 1 ]; then
            if [ "$NO_WAIT" -eq 0 ]; then
                printf '[dry-run] wait up to %ss for %s to come online\n' "$WAIT_TIMEOUT" "$IFACE"
            fi
            iface_online=1
        elif [ "$NO_WAIT" -eq 0 ]; then
            if wait_for_iface "$IFACE" "$WAIT_TIMEOUT" "$POLL_INTERVAL"; then
                iface_online=1
            fi
        else
            if iface_is_online "$IFACE"; then
                iface_online=1
            fi
        fi
        if [ "$MDNS_ONLY" -eq 0 ]; then
            configure_ntp "$iface_online"
        fi
        if [ "$NTP_ONLY" -eq 0 ]; then
            configure_mdns
        fi
        ;;
    *)
        die "internal error: unknown mode $MODE"
        ;;
esac
