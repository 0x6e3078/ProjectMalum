#!/bin/bash
# Malum's installer: macOS on a Raspberry Pi 5, made on a Mac or on Linux, the Pi's own included.
#
#   curl -fsSL https://raw.githubusercontent.com/Cam396/ProjectMalum/main/install.sh | bash
#
# Options for malum-install go behind "bash -s --":   ... | bash -s -- --dry-run
#
# What it does:
#   1. checks that this computer can do it
#   2. on a Mac, starts Apple's installer for the command line tools, if they're missing, and waits for it
#   3. downloads one Malum release (about 10 MB) into ~/Malum and checks its SHA-256
#   4. on Linux, installs the packages that are missing with apt, after saying which
#   5. starts malum-install from it, which asks its questions and shows its plan before it does anything
# On a Mac it never uses sudo itself, on Linux only for those packages. malum-install does, for building the disk image
# on a Mac and for writing the drive, and says so.
#
# Everything it makes is in ~/Malum. To remove it all:   rm -rf ~/Malum
# Another place: MALUM_DIR=/path before "bash". Another release: MALUM_VERSION and its MALUM_SHA256.
#
# All of it is in one function that the last line calls, so half a download of this file does nothing.

main() {
    set -eu
    # scripts/release_source.py writes these two when a release has been made.
    local pinned=v0.3.6
    local sha256=71a7035d26fa3586a41aef2a57f353d40ae2e5b797e5e25383fe7c8e93ac094f

    local version=${MALUM_VERSION:-$pinned}
    local dir=${MALUM_DIR:-$HOME/Malum}
    local archive=malum-$version.tar.gz
    local url=${MALUM_URL:-https://github.com/Cam396/ProjectMalum/releases/download/$version/$archive}
    local source=$dir/$version
    [ -z "${MALUM_SHA256:-}" ] && [ "$version" = "$pinned" ] || sha256=${MALUM_SHA256:-}

    local system
    system=$(uname -s)
    case $system in
        Darwin) check_mac "$#" ;;
        Linux) check_linux ;;
        *) stop "Malum is made on a Mac or on Linux, and this computer runs $system." ;;
    esac
    if [ -z "$sha256" ]; then
        [ "$version" = "$pinned" ] && stop "Malum $version isn't released yet. Please come back a little later."
        stop "Malum $version needs its checksum too: MALUM_SHA256, from the notes of that release."
    fi
    case $dir in
        /*) ;;
        *) stop "MALUM_DIR has to be a full path, one that starts with a slash." ;;
    esac
    if [ -e "$dir" ] && [ ! -e "$dir/.malum" ] && [ -n "$(ls -A "$dir" 2>/dev/null || echo unreadable)" ]; then
        stop "$dir is already there, and it isn't from this installer. Rename it, or pick another place:" \
            "curl -fsSL https://raw.githubusercontent.com/Cam396/ProjectMalum/main/install.sh | MALUM_DIR=~/malum-files bash"
    fi
    [ "$system" = Linux ] || command_line_tools

    mkdir -p "$dir/cache" || stop "$dir can't be created."
    : > "$dir/.malum"
    if [ "$(cat "$source/.malum-sha256" 2>/dev/null)" != "$sha256" ]; then
        fetch "$url" "$sha256" "$dir" "$source"
    fi
    [ "$system" != Linux ] || linux_packages "$source"
    # The downloads outlive a release: the next one finds them here too.
    mkdir -p "$source/build"
    [ -e "$source/build/install" ] || ln -s "$dir/cache" "$source/build/install"
    start "$source/malum-install" "$@"
}

say() {
    printf '%s\n' "$*" >&2
}

stop() {
    say
    for line in "$@"; do
        say "$line"
    done
    exit 3
}

check_mac() {
    if [ "$(id -u)" = 0 ]; then
        stop "Please run this as yourself, without sudo. It asks for your password when it needs it."
    fi
    if ! apple_silicon; then
        say "This Mac has an Intel processor. Malum is new on these: one Intel laptop has made a complete image so far."
        say "Please tell us how it goes: https://github.com/Cam396/ProjectMalum/issues"
    fi
    # The first run needs about 96 GB. With options, or when something is there already, malum-install knows better.
    local near=$dir free
    while [ ! -d "$near" ]; do
        near=$(dirname "$near")
    done
    free=$(($(df -k "$near" | awk 'END { print $4 }') * 1024 / 1000000000))
    if [ "$1" = 0 ] && [ ! -d "$dir/cache/ipsw" ] && [ "$free" -lt 96 ]; then
        stop "There isn't enough free space: Malum needs about 96 GB while it works, and this Mac has $free GB." \
            "macOS for the Pi is a 26 GB download that has to be unpacked. You can delete all of it afterwards." \
            "Make some room, or use another disk that's formatted as APFS: MALUM_DIR=/Volumes/NAME/Malum before \"bash\"."
    elif [ "$free" -lt 1 ]; then
        stop "There's no free space left on this Mac."
    fi
}

check_linux() {
    if [ "$(id -u)" = 0 ]; then
        stop "Please run this as yourself, without sudo. It asks for your password when it needs it."
    fi
    command -v python3 >/dev/null || stop "Malum needs python3. Install it and run the same line again."
}

linux_packages() {
    local missing check=$1/boards/raspberry-pi-5/installer/install_linux.py
    [ -f "$check" ] || check=$1/malum-xlate/install_linux.py  # where v0.3.5 has it
    missing=$(python3 "$check") || stop "Malum's own check of this computer failed, see above."
    [ -n "$missing" ] || return 0
    if ! command -v apt-get >/dev/null; then
        stop "Malum needs some tools that are missing here. Install them and run the same line again." \
            "Debian calls them: $missing"
    fi
    say "Malum needs these packages from your Linux: $missing"
    say "They're installed with apt now, which may ask for your password."
    # shellcheck disable=SC2086 # one word per package
    if ! { sudo apt-get update -q && sudo apt-get install -y -q $missing; } < /dev/null >&2; then
        stop "The packages couldn't be installed. Malum needs Debian 13, Raspberry Pi OS from October 2025, or newer." \
            "The line that failed: sudo apt-get install $missing"
    fi
}

apple_silicon() {
    [ "$(sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ]
}

have_tools() {
    local tools
    tools=$(xcode-select -p 2>/dev/null) && [ -x "$tools/usr/bin/python3" ] && [ -e "$tools/usr/bin/git" ]
}

command_line_tools() {
    if ! have_tools; then
        say "Malum needs Apple's command line tools. macOS opens a window for that now: click Install there."
        say "The window can be hidden behind this one. Its icon in the Dock is a white arrow on blue."
        say "This goes on by itself when they're ready. Ctrl-C stops."
        xcode-select --install >/dev/null 2>&1 || true
        local waited=0
        until have_tools; do
            sleep 5
            waited=$((waited + 5))
            if [ $((waited % 300)) = 0 ]; then
                say "Still waiting for the command line tools, $((waited / 60)) minutes now. No window? Type: xcode-select --install"
            fi
        done
        say "The command line tools are ready."
    fi
    if ! xcrun clang --version >/dev/null 2>&1; then
        stop "Apple's compiler doesn't start yet. If you have Xcode, open it once and accept its licence, then try again."
    fi
}

fetch() {
    local url=$1 sha256=$2 dir=$3 source=$4 got
    local shown=$dir
    case $dir in
        "$HOME"/*) shown="~${dir#"$HOME"}" ;;
    esac
    say "Downloading Malum ${source##*/} into $shown"
    rm -rf "$dir"/.new.*
    new=$(mktemp -d "$dir/.new.XXXXXX")
    trap 'rm -rf "$new"' EXIT
    if ! curl -fL --progress-bar --retry 3 --connect-timeout 20 -o "$new/archive" "$url"; then
        stop "The download didn't work. Check the internet connection and run the same line again."
    fi
    got=$({ sha256sum "$new/archive" 2>/dev/null || shasum -a 256 "$new/archive"; } | cut -d ' ' -f 1)
    if [ "$got" != "$sha256" ]; then
        stop "The download isn't the file that belongs to this release, so it was deleted. Please run the same line again." \
            "If that happens twice, tell us: https://github.com/Cam396/ProjectMalum/issues" "expected $sha256" "got      $got"
    fi
    mkdir "$new/source"
    tar -xzf "$new/archive" -C "$new/source" --strip-components 1
    printf '%s\n' "$sha256" > "$new/source/.malum-sha256"
    rm -rf "$source"
    mv "$new/source" "$source"
    rm -rf "$new"
    trap - EXIT
}

# Runs malum-install with the keyboard: this script's own input is the pipe from curl.
start() {
    local code=0 terminal='' native=''
    if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" != arm64 ] && apple_silicon; then
        native="arch -arm64"  # started from a Terminal that runs under Rosetta
    fi
    if (: < /dev/tty) 2>/dev/null; then
        terminal=$(stty -g < /dev/tty)
        trap : INT  # Ctrl-C is for malum-install, which tidies up and says what state things are in
        $native "$@" < /dev/tty || code=$?
        # Whatever happened to it, the cursor and the keyboard work again afterwards.
        stty "$terminal" < /dev/tty
        [ "$code" -le 128 ] || printf '\033[?25h' > /dev/tty
    else
        $native "$@" < /dev/null || code=$?
    fi
    exit "$code"
}

{ main "$@"; }
