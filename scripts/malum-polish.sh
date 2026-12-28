#!/usr/bin/env bash
# malum-polish.sh: bring an installed Malum system up to what build_nvme_image.py now writes into new images,
# without rebuilding it. Run on the Pi as root; everything takes full effect after a reboot.
#
#   sudo ./malum-polish.sh [--hostname NAME] [--full-name "NAME"] [--hide-volume NAME]... [--user SHORTNAME]
#   sudo ./malum-polish.sh --undo
#
# It disables the launchd jobs that can't work on a Pi, turns off automatic macOS updates and Rapid Security
# Responses (XProtect and Gatekeeper data stay on), marks Setup Assistant's panes as seen for the user, and
# optionally sets the computer name, the user's full name and hides leftover volumes from Finder. If the DVFS
# sweep's com.malum.perf-ceilings job is installed, it stops retrying on kernels without the governor.
# The previous values are kept in $STATE; --undo puts them back, Finder's list of sidebar volumes included.
#
# Compatible with stock macOS Bash 3.2.
set -euo pipefail

STATE="${MALUM_POLISH_STATE:-/private/var/db/malum-polish}"
FSTAB="${MALUM_POLISH_FSTAB:-/etc/fstab}"
SU_DOMAIN="${MALUM_POLISH_SU_DOMAIN:-/Library/Preferences/com.apple.SoftwareUpdate}"
SETUP_DOMAIN="${MALUM_POLISH_SETUP_DOMAIN:-com.apple.SetupAssistant}"
PERF_PLIST="${MALUM_POLISH_PERF_PLIST:-/Library/LaunchDaemons/com.malum.perf-ceilings.plist}"
SIDEBAR="${MALUM_POLISH_SIDEBAR:-}"
SYSTEM_VERSION="${MALUM_POLISH_SYSTEM_VERSION:-/System/Library/CoreServices/SystemVersion}"

# The same values as boards/raspberry-pi-5/installer/build_nvme_image.py and macos_account.py; tests/test_malum_polish.py compares them.
LABELS="com.apple.peakpowermanagerd com.apple.iomfb_fdr_loader com.apple.lskdd"
UPDATE_OFF="AutomaticDownload AutomaticallyInstallMacOSUpdates CriticalUpdateInstall SplatEnabled"
UPDATE_ON="ConfigDataInstall DisableSoftwareUpdateBadging"
SETUP_SEEN="DidSeeAccessibility DidSeeActivationLock DidSeeAppStore DidSeeAppearanceSetup DidSeeApplePaySetup
DidSeeCloudSetup DidSeeLockdownMode DidSeePrivacy DidSeeScreenTime DidSeeSiriSetup DidSeeSyncSetup DidSeeSyncSetup2
DidSeeTermsOfAddress DidSeeTouchIDSetup DidSeeiCloudLoginForStorageServices"
SETUP_SEEN_VERSION="LastPreLoginTasksPerformedVersion LastSeenAgeRangeSelectionProductVersion
LastSeenCloudProductVersion LastSeenDiagnosticsProductVersion LastSeenGlassTintUpsellProductVersion
LastSeenIntelligenceProductVersion LastSeenSiriProductVersion LastSeenSyncProductVersion
LastSeeniCloudStorageServicesProductVersion"
SETUP_SEEN_BUILD="LastPreLoginTasksPerformedBuild LastSeenBuddyBuildVersion"
SETUP_NOT_PENDING="MiniBuddyLaunchedPostMigration MiniBuddyShouldLaunchToResumeSetup"

# The job's own command, except that a kernel without the governor (malum-perf reports kIOReturnUnsupported,
# 0xe00002c7) counts as done. launchd relaunches it every 10 seconds for as long as it fails.
# shellcheck disable=SC2016
PERF_COMMAND='[ -r /var/db/malum/perf-ceilings ] || exit 0; read -r a v rest < /var/db/malum/perf-ceilings
out=$(/usr/local/bin/malum-perf ceilings "$a" "$v" 2>&1); rc=$?; echo "$out"
case "$out" in *0xe00002c7*) exit 0 ;; esac; exit $rc'

die() { echo "ERROR: $*" >&2; exit 1; }

UNDO=0 HOST="" FULL="" TARGET_USER="" VOLUMES=()
while [ "$#" -gt 0 ]; do
    case "$1" in
        --undo) UNDO=1; shift ;;
        --hostname|--full-name|--hide-volume|--user)
            [ "$#" -ge 2 ] || die "$1 needs a value"
            case "$1" in
                --hostname) HOST="$2" ;;
                --full-name) FULL="$2" ;;
                --hide-volume) VOLUMES+=("$2") ;;
                --user) TARGET_USER="$2" ;;
            esac
            shift 2 ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option '$1' (see --help)" ;;
    esac
done
[ "$(id -u)" -eq 0 ] || die "run as root (sudo $0)"

as_user() { sudo -u "$TARGET_USER" "$@"; }

# Finder's sidebar comes from the user's sharedfilelistd. It leaves out nobrowse volumes that mount while it runs,
# but at login it also shows every mounted volume it saved earlier, nobrowse or not. So a volume that was once
# visible needs what "Remove from Sidebar" does, which marks its saved entry hidden.
find_sidebar() {
    local home
    [ -z "$SIDEBAR" ] || return 0
    home="$(dscl . -read "/Users/$TARGET_USER" NFSHomeDirectory | sed 's/^NFSHomeDirectory: *//')"
    SIDEBAR="$home/Library/Application Support/com.apple.sharedfilelist/com.apple.LSSharedFileList.FavoriteVolumes.sfl4"
}
hide_in_sidebar() {  # volume UUIDs; prints a line per entry it hides
    launchctl asuser "$(id -u "$TARGET_USER")" sudo -u "$TARGET_USER" osascript -l JavaScript - "$@" <<'JS'
function run(uuids) {
    ObjC.import("Foundation");
    ObjC.import("CoreServices");
    ObjC.bindFunction("LSSharedFileListCreate", ["id", ["void *", "id", "id"]]);
    ObjC.bindFunction("LSSharedFileListCopySnapshot", ["id", ["id", "void *"]]);
    ObjC.bindFunction("LSSharedFileListItemCopyResolvedURL", ["id", ["id", "unsigned int", "void *"]]);
    ObjC.bindFunction("LSSharedFileListItemRemove", ["int", ["id", "id"]]);
    const list = $.LSSharedFileListCreate(null, $("com.apple.LSSharedFileList.FavoriteVolumes"), $());
    const items = $.LSSharedFileListCopySnapshot(list, null), out = [];
    for (let i = 0; i < items.count; i++) {
        const item = items.objectAtIndex(i);
        const url = $.LSSharedFileListItemCopyResolvedURL(item, 3, null);  // no user interaction, no mounting
        if (url.isNil() || !url.isFileURL) continue;
        const uuid = Ref();
        url.getResourceValueForKeyError(uuid, $.NSURLVolumeUUIDStringKey, null);
        if (uuids.includes(ObjC.unwrap(uuid[0])) && $.LSSharedFileListItemRemove(list, item) === 0)
            out.push("Removed from the sidebar: " + ObjC.unwrap(url.path));
    }
    return out.join("\n");
}
JS
}

if [ "$UNDO" -eq 1 ]; then
    [ -f "$STATE/user" ] || die "nothing to undo ($STATE is missing)"
    TARGET_USER="$(cat "$STATE/user")"
    while read -r label; do launchctl enable "system/$label"; done < "$STATE/labels"
    for key in $UPDATE_OFF $UPDATE_ON; do defaults delete "$SU_DOMAIN" "$key" 2>/dev/null || true; done
    defaults import "$SU_DOMAIN" "$STATE/softwareupdate.plist"
    for key in $SETUP_SEEN $SETUP_SEEN_VERSION $SETUP_SEEN_BUILD $SETUP_NOT_PENDING; do
        as_user defaults delete "$SETUP_DOMAIN" "$key" 2>/dev/null || true
    done
    # The user can't read $STATE, so the backup goes through stdin.
    as_user defaults import "$SETUP_DOMAIN" - < "$STATE/setupassistant.plist"
    for key in ComputerName LocalHostName HostName; do
        if [ -s "$STATE/$key" ]; then scutil --set "$key" "$(cat "$STATE/$key")"; fi
    done
    if [ -f "$STATE/HostName.unset" ]; then scutil --set HostName ""; fi
    if [ -s "$STATE/RealName" ]; then dscl . -create "/Users/$TARGET_USER" RealName "$(cat "$STATE/RealName")"; fi
    if [ -s "$STATE/fstab.added" ] && [ -f "$FSTAB" ]; then
        grep -v -x -F -f "$STATE/fstab.added" "$FSTAB" > "$STATE/fstab.new" || true
        if [ -s "$STATE/fstab.new" ]; then cat "$STATE/fstab.new" > "$FSTAB"; else rm -f "$FSTAB"; fi
    fi
    if [ -f "$STATE/perf-ceilings.plist" ]; then cat "$STATE/perf-ceilings.plist" > "$PERF_PLIST"; fi
    if [ -s "$STATE/sidebar.sfl4" ]; then
        find_sidebar
        cat "$STATE/sidebar.sfl4" > "$SIDEBAR"
        killall -9 -u "$TARGET_USER" sharedfilelistd 2>/dev/null || true  # it would write its own copy back
    fi
    rm -rf "$STATE"
    echo "Undone. Reboot to finish."
    exit 0
fi

[ ! -e "$STATE" ] || die "already applied ($STATE exists); run --undo first"
if [ -z "$TARGET_USER" ]; then TARGET_USER="$(stat -f %Su /dev/console)"; fi
[ "$TARGET_USER" != root ] || die "nobody is logged in at the desktop; pass --user"
id "$TARGET_USER" >/dev/null 2>&1 || die "no user '$TARGET_USER'"
if [ -n "$HOST" ] && ! [[ "$HOST" =~ ^[A-Za-z0-9-]{1,63}$ ]]; then die "--hostname: letters, digits and hyphens"; fi
FSTAB_LINES="" UUIDS=()
for volume in ${VOLUMES[@]+"${VOLUMES[@]}"}; do
    uuid="$(diskutil info -plist "$volume" | plutil -extract VolumeUUID raw -)" || die "no volume '$volume'"
    [[ "$uuid" =~ ^[0-9A-Fa-f-]{36}$ ]] || die "no volume '$volume'"
    FSTAB_LINES="${FSTAB_LINES}UUID=$uuid none apfs rw,nobrowse"$'\n'
    UUIDS+=("$uuid")
done
version="$(defaults read "$SYSTEM_VERSION" ProductVersion)"
build="$(defaults read "$SYSTEM_VERSION" ProductBuildVersion)"

# Save everything first, so an interrupted run can still be undone.
mkdir -p "$STATE"
chmod 700 "$STATE"
disabled="$(launchctl print-disabled system)"
for label in $LABELS; do
    if ! grep -E -q "\"$label\" => (disabled|true)" <<< "$disabled"; then echo "$label"; fi
done > "$STATE/labels"
defaults export "$SU_DOMAIN" "$STATE/softwareupdate.plist"
as_user defaults export "$SETUP_DOMAIN" - > "$STATE/setupassistant.plist"
if [ -n "$HOST" ]; then
    for key in ComputerName LocalHostName HostName; do scutil --get "$key" > "$STATE/$key" 2>/dev/null || true; done
    [ -s "$STATE/HostName" ] || touch "$STATE/HostName.unset"
fi
if [ -n "$FULL" ]; then
    dscl . -read "/Users/$TARGET_USER" RealName | sed -e 's/^RealName://' -e 's/^ //' | sed '/^$/d' > "$STATE/RealName"
fi
if [ -f "$PERF_PLIST" ]; then cp "$PERF_PLIST" "$STATE/perf-ceilings.plist"; fi
printf '%s' "$FSTAB_LINES" > "$STATE/fstab.added"
if [ -n "$FSTAB_LINES" ]; then
    find_sidebar
    if [ -f "$SIDEBAR" ]; then cp "$SIDEBAR" "$STATE/sidebar.sfl4"; fi
fi
echo "$TARGET_USER" > "$STATE/user"

# launchctl, not an edit of disabled.plist: launchd keeps its own copy and writes it back over a changed file.
for label in $LABELS; do launchctl disable "system/$label"; done
for key in $UPDATE_OFF; do defaults write "$SU_DOMAIN" "$key" -bool false; done
for key in $UPDATE_ON; do defaults write "$SU_DOMAIN" "$key" -bool true; done
defaults delete "$SU_DOMAIN" RecommendedUpdates 2>/dev/null || true  # what the badge counts
# Off, this would stop the check XProtect data comes through. macOS 27 deletes it by itself; don't wait for that.
defaults delete "$SU_DOMAIN" AutomaticCheckEnabled 2>/dev/null || true
if [ -f "$PERF_PLIST" ]; then
    # -replace on an array index inserts, so remove the old command first.
    plutil -remove ProgramArguments.2 "$PERF_PLIST"
    plutil -insert ProgramArguments.2 -string "$PERF_COMMAND" "$PERF_PLIST"
fi
for key in $SETUP_SEEN; do as_user defaults write "$SETUP_DOMAIN" "$key" -bool true; done
for key in $SETUP_NOT_PENDING; do as_user defaults write "$SETUP_DOMAIN" "$key" -bool false; done
for key in $SETUP_SEEN_VERSION; do as_user defaults write "$SETUP_DOMAIN" "$key" -string "$version"; done
for key in $SETUP_SEEN_BUILD; do as_user defaults write "$SETUP_DOMAIN" "$key" -string "$build"; done
if [ -n "$HOST" ]; then
    for key in ComputerName LocalHostName HostName; do scutil --set "$key" "$HOST"; done
fi
if [ -n "$FULL" ]; then dscl . -create "/Users/$TARGET_USER" RealName "$FULL"; fi
if [ -n "$FSTAB_LINES" ]; then
    # Without a final newline the first line would be joined to the last one already there.
    if [ -s "$FSTAB" ] && [ -n "$(tail -c 1 "$FSTAB")" ]; then echo >> "$FSTAB"; fi
    printf '%s' "$FSTAB_LINES" >> "$FSTAB"
    hidden="$(hide_in_sidebar "${UUIDS[@]}")" || echo "WARNING: couldn't change Finder's sidebar" >&2
    if [ -n "$hidden" ]; then
        echo "$hidden"
        # sharedfilelistd saves the change a few seconds later; a reboot before that would lose it.
        for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
            if ! cmp -s "$SIDEBAR" "$STATE/sidebar.sfl4"; then break; fi
            sleep 1
        done
    fi
fi
echo "Applied for $TARGET_USER (macOS $version, $build). Reboot, then run malum-polish-check.sh."
