#!/bin/bash
# Project Malum — Raspberry Pi 5 macOS 27 post-boot desktop & daemon optimization script.
# Installed into the provisioned user's home directory during image creation.
#
# Run on the Pi 5 after first boot (via SSH or Terminal):
#   sudo ~/pi5_postboot_optimize.sh
#
# Options:
#   --dry-run          Print planned commands without changing system state
#   --user <name>      Target console username (default: $SUDO_USER or current user)
#   --keep-coreauthd   Keep LocalAuthentication (coreauthd) enabled for GUI admin prompts
#   --help             Show this help
set -euo pipefail

DRY_RUN=0
KEEP_COREAUTHD=0
TARGET_USER="${SUDO_USER:-$(id -un)}"

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            ;;
        --keep-coreauthd)
            KEEP_COREAUTHD=1
            ;;
        --user)
            shift
            if [ $# -eq 0 ] || [ -z "$1" ]; then
                echo "ERROR: --user requires a username." >&2
                exit 2
            fi
            TARGET_USER="$1"
            ;;
        -h|--help)
            sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
    shift
done

if [ "$(uname -s)" != "Darwin" ]; then
    echo "ERROR: this script must be run on macOS (detected: $(uname -s))." >&2
    exit 1
fi

if [ "$DRY_RUN" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: root privileges required. Run with: sudo $0" >&2
    exit 1
fi

if ! id "$TARGET_USER" >/dev/null 2>&1; then
    echo "ERROR: target user '$TARGET_USER' does not exist." >&2
    exit 1
fi

TARGET_UID="$(id -u "$TARGET_USER")"
if [ "$TARGET_UID" -eq 0 ]; then
    echo "ERROR: target user must be a non-root console account (use --user <name>)." >&2
    exit 1
fi

TARGET_HOME="$(dscl . -read "/Users/$TARGET_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}' || true)"
if [ -z "$TARGET_HOME" ] || [ ! -d "$TARGET_HOME" ]; then
    TARGET_HOME="/Users/$TARGET_USER"
fi

OS_VER="$(sw_vers -productVersion)"
OS_BUILD="$(sw_vers -buildVersion)"

run_cmd() {
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run]'
        printf ' %q' "$@"
        printf '\n'
    else
        "$@"
    fi
}

run_as_user() {
    run_cmd sudo -u "$TARGET_USER" -H "$@"
}

echo "=== Project Malum Pi 5 post-boot optimization ==="
echo "Target user : $TARGET_USER (uid=$TARGET_UID, home=$TARGET_HOME)"
echo "macOS build : $OS_VER ($OS_BUILD)"
[ "$DRY_RUN" -eq 1 ] && echo "Mode        : DRY-RUN (no changes applied)"

# ---------------------------------------------------------------------------
# 1. Login Window & Setup Assistant (MiniBuddy) suppression
# ---------------------------------------------------------------------------
echo "[1/5] Configuring loginwindow and Setup Assistant completion..."
run_cmd touch /private/var/db/.AppleSetupDone
run_cmd defaults write /Library/Preferences/com.apple.loginwindow DisableScreenLock -bool true
run_cmd defaults delete /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked 2>/dev/null || true

SETUP_PLIST="$TARGET_HOME/Library/Preferences/com.apple.SetupAssistant"
SETUP_BOOL_KEYS=(
    DidSeeCloudSetup
    DidSeeSiriSetup
    DidSeePrivacy
    DidSeeAppearanceSetup
    DidSeeTouchIDSetup
    DidSeeActivationLock
    DidSeeScreenTime
    DidSeeAppleIntelligence
    DidSeeTrueTonePrivacy
    DidSeeAccessibility
    DidSeeLockdownMode
    DidSeeTermsOfAddress
    DidSeeSyncDesktopAndDocuments
    DidSeeiCloudLoginForStorageServices
    DidSeeAvatarSetup
    DidSeeFileVaultSetup
    DidSeeMigrationSetup
    DidSeeAppStore
    DidSeeApplePaySetup
    GestureMovieSeen
)
for k in "${SETUP_BOOL_KEYS[@]}"; do
    run_as_user defaults write "$SETUP_PLIST" "$k" -bool true
done
run_as_user defaults write "$SETUP_PLIST" MiniBuddyShouldLaunchToResumeSetup -bool false
run_as_user defaults write "$SETUP_PLIST" LastSeenCloudProductVersion -string "$OS_VER"
run_as_user defaults write "$SETUP_PLIST" LastSeenBuddyBuildVersion -string "$OS_BUILD"
run_as_user defaults write "$SETUP_PLIST" LastPreloginTasksPerformedVersion -string "$OS_VER"
run_as_user defaults write "$SETUP_PLIST" LastPreloginTasksPerformedBuild -string "$OS_BUILD"

# ---------------------------------------------------------------------------
# 2. Screen Saver, Sleep & Aerial 4K HEVC Wallpaper Guard
# ---------------------------------------------------------------------------
echo "[2/5] Disabling screen saver idle timer, display sleep, and Aerial video decoder..."
run_as_user defaults -currentHost write com.apple.screensaver idleTime -int 0
run_as_user defaults write com.apple.screensaver idleTime -int 0
run_cmd pmset -a displaysleep 0 sleep 0
if [ "$DRY_RUN" -eq 0 ]; then
    killall -9 WallpaperAerialsExtension VTDecoderXPCService 2>/dev/null || true
else
    echo "[dry-run] killall -9 WallpaperAerialsExtension VTDecoderXPCService"
fi

# ---------------------------------------------------------------------------
# 3. UI Responsiveness (Reduce Transparency/Motion, Solarium off, Dock animations)
# ---------------------------------------------------------------------------
echo "[3/5] Applying UI performance defaults (reduce transparency/motion, Solarium off)..."
run_as_user defaults write com.apple.universalaccess reduceTransparency -bool true
run_as_user defaults write com.apple.universalaccess reduceMotion -bool true
run_as_user defaults write -g NSAutomaticWindowAnimationsEnabled -bool false
run_as_user defaults write -g NSScrollAnimationEnabled -bool false
run_as_user defaults write -g NSAlertGlassSolariumEnabled -bool false
run_as_user defaults write com.apple.dock magnification -bool false
run_as_user defaults write com.apple.dock launchanim -bool false
run_as_user defaults write com.apple.dock expose-animation-duration -float 0

run_cmd mkdir -p /Library/Preferences/FeatureFlags/Domain
run_cmd defaults write /Library/Preferences/FeatureFlags/Domain/SwiftUI.plist Solarium -dict Enabled -bool false

# ---------------------------------------------------------------------------
# 4. Spotlight Indexing Off (saves microSD I/O and CPU)
# ---------------------------------------------------------------------------
echo "[4/5] Disabling Spotlight indexing..."
run_cmd mdutil -a -i off || true

# ---------------------------------------------------------------------------
# 5. Disable Heavy / SEP-only / AI / Telemetry / Cloud Daemons & Agents
# ---------------------------------------------------------------------------
echo "[5/5] Disabling heavy and SEP-only macOS background services..."

SYSTEM_SERVICES=(
    # SEP-only / activation / crash-looping daemons on BCM2712
    com.apple.mobileactivationd
    com.apple.AppSSODaemon
    com.apple.adid
    com.apple.DumpPanic
    com.apple.osanalytics.osanalyticshelper
    com.apple.SubmitDiagInfo
    com.apple.analyticsd
    com.apple.diagnostics_agent
    com.apple.spindump
    com.apple.symptomsd
    com.apple.metrickitd
    # Setup Assistant trampoline
    com.apple.mbusertrampoline
    # Spotlight / indexing
    com.apple.metadata.mds
    com.apple.metadata.mds.scan
    com.apple.metadata.mds.spindump
    com.apple.metadata.mdbulkimport
    # FindMy / SearchParty / Continuity / Software Update / MDM
    com.apple.findmymac
    com.apple.findmymacmessenger
    com.apple.searchpartyd
    com.apple.softwareupdated
    com.apple.SoftwareUpdateNotificationManager
    com.apple.mdmclient.daemon
    com.apple.mdmclient.daemon.runatboot
    com.apple.accessibility.axassetsd
    com.apple.visualintelligenced
    com.apple.triald.system
    com.apple.biomed
    com.apple.CSCSupportd
)

USER_SERVICES=(
    # Known CPU spinners on Pi 5 (no SEP / no Apple Silicon ANE / no Continuity)
    com.apple.imagent
    com.apple.rapportd
    com.apple.accessibility.axassetsd
    com.apple.mbuseragent
    com.apple.ScreenTimeAgent
    # Siri / Apple Intelligence / ML / Photo & Media Analysis
    com.apple.Siri.agent
    com.apple.assistantd
    com.apple.assistant_service
    com.apple.siriinferenced
    com.apple.siriknowledged
    com.apple.intelligenceplatformd
    com.apple.visualintelligenced
    com.apple.mediaanalysisd
    com.apple.photoanalysisd
    com.apple.suggestd
    com.apple.knowledge-agent
    com.apple.proactived
    com.apple.duetexpertd
    com.apple.ContextStoreAgent
    com.apple.biomesyncd
    com.apple.biome.BiomeAgent
    # Spotlight user agents
    com.apple.corespotlightd
    com.apple.spotlightknowledged
    com.apple.metadata.mdbulkimport
    com.apple.Spotlight
    # FindMy / Home / Weather / Widgets / Sharing / iCloud / Sync
    com.apple.findmylocateagent
    com.apple.findmydevice-user-agent
    com.apple.homed
    com.apple.weatherd
    com.apple.chronod
    com.apple.sharingd
    com.apple.sidecar-relay
    com.apple.AirPlayUIAgent
    com.apple.cloudd
    com.apple.bird
    com.apple.cloudphotod
    com.apple.photolibraryd
    com.apple.accountsd
    com.apple.identityservicesd
    com.apple.exchangesyncd
    com.apple.parsecd
    com.apple.peopled
    com.apple.contactsd
    com.apple.linkd
    com.apple.triald
    com.apple.diagnostics_agent
    com.apple.SoftwareUpdateNotificationManager
    com.apple.appleseed.seedusaged.postinstall
)

if [ "$KEEP_COREAUTHD" -eq 0 ]; then
    SYSTEM_SERVICES+=(com.apple.CoreAuthentication.daemon)
    USER_SERVICES+=(com.apple.CoreAuthentication.agent)
fi

HAVE_GUI=0
if launchctl print "gui/$TARGET_UID" >/dev/null 2>&1; then
    HAVE_GUI=1
fi

SYS_OK=0
SYS_FAIL=0
for svc in "${SYSTEM_SERVICES[@]}"; do
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "[dry-run] launchctl disable system/$svc"
        SYS_OK=$((SYS_OK + 1))
    elif launchctl disable "system/$svc" 2>/dev/null; then
        SYS_OK=$((SYS_OK + 1))
    else
        SYS_FAIL=$((SYS_FAIL + 1))
    fi
done

USR_OK=0
USR_FAIL=0
for svc in "${USER_SERVICES[@]}"; do
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "[dry-run] launchctl disable user/$TARGET_UID/$svc"
        [ "$HAVE_GUI" -eq 1 ] && echo "[dry-run] launchctl disable gui/$TARGET_UID/$svc"
        USR_OK=$((USR_OK + 1))
    else
        ok=0
        if launchctl disable "user/$TARGET_UID/$svc" 2>/dev/null; then
            ok=1
        fi
        if [ "$HAVE_GUI" -eq 1 ] && launchctl disable "gui/$TARGET_UID/$svc" 2>/dev/null; then
            ok=1
        fi
        if [ "$ok" -eq 1 ]; then
            USR_OK=$((USR_OK + 1))
        else
            USR_FAIL=$((USR_FAIL + 1))
        fi
    fi
done

echo "Done: system services disabled=$SYS_OK (skipped=$SYS_FAIL), user agents disabled=$USR_OK (skipped=$USR_FAIL)."
echo "Reboot with 'sudo reboot' so all disabled services and UI defaults take full effect."
