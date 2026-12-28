#!/bin/sh
# malum-plugin-install.sh: install or update the Metal plug-in on a running Malum system, without a second Mac.
#
#   sudo ./malum-plugin-install.sh MalumV3DMetal.bundle    then restart
#   sudo ./malum-plugin-install.sh remove                  then restart: back to how it was started without this
#   ./malum-plugin-install.sh status
#
# Safari's GPU process may only load the plug-in from /System/Library/Extensions, and the running system can't write
# there. A small job puts it there at every start instead: it mounts a RAM disk holding the plug-in at that place
# (about 80 MB of memory) and an empty one over /Library/GPUBundles, which Metal would search first. The System volume
# stays as it is. If the kernel doesn't trust a new build, the job keeps the old one. WindowServer may start before
# the job; it then uses the copy in /Library/GPUBundles, which is the same build.
# Needs SIP as open as Malum's images have it. scripts/malum-plugin-try.sh tests a build without installing it.
set -eu

NAME=MalumV3DMetal.bundle
TYPES_NAME=MalumTypes.bundle
ROOT="${MALUM_TEST_ROOT:-}" # a scratch tree for tests
KIT="$ROOT/Library/Malum/plugin"
EXTENSIONS="$ROOT/System/Library/Extensions"
LIBRARY="$ROOT/Library/GPUBundles"
CORE_TYPES="$ROOT/System/Library/CoreServices/CoreTypes.bundle"
TYPES_DIR="$CORE_TYPES/Contents/Library"
LSREGISTER="$ROOT/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"
LABEL=com.malum.plugin
PLIST="$ROOT/Library/LaunchDaemons/$LABEL.plist"

die() { echo "malum-plugin-install: $*" >&2; exit 1; }
covered() { /sbin/mount | grep -qF " on $1 (tmpfs"; }
cdhash() { codesign -dvvv "$1" 2>&1 | sed -n 's/^CDHash=//p'; }
root_only() { [ "$(id -u)" = 0 ] || die "run it with sudo"; }
# in a process of its own: an untrusted build is killed or refused there
loads() {
    [ -x "$1/Contents/MacOS/MalumV3DMetal" ] &&
        perl -MDynaLoader -e 'exit(DynaLoader::dl_load_file(shift, 0) ? 0 : 1)' "$1/Contents/MacOS/MalumV3DMetal"
}
uncover() {
    for path in "$LIBRARY" "$EXTENSIONS/$NAME" "$EXTENSIONS"; do
        if covered "$path"; then umount "$path" || true; fi
    done
}

# Move the staged build to $LIBRARY. A start that was cut off half way is finished by the next one.
take_staged() {
    if [ ! -d "$LIBRARY/$NAME" ] && [ -d "$LIBRARY/$NAME.old" ]; then mv "$LIBRARY/$NAME.old" "$LIBRARY/$NAME"; fi
    [ -d "$KIT/$NAME" ] || return 0
    if ! loads "$KIT/$NAME"; then
        echo "this kernel doesn't load the new build $(cdhash "$KIT/$NAME"): keeping the old one"
        return 0
    fi
    rm -rf "$LIBRARY/$NAME.old"
    if [ -d "$LIBRARY/$NAME" ]; then mv "$LIBRARY/$NAME" "$LIBRARY/$NAME.old"; fi
    mv "$KIT/$NAME" "$LIBRARY/$NAME"
    rm -rf "$LIBRARY/$NAME.old"
}

mount_plugin() {
    megabytes=$(($(du -sk "$LIBRARY/$NAME" | cut -f1) / 1024 + 16))
    if [ -d "$EXTENSIONS/$NAME" ]; then
        mount_tmpfs -o nobrowse -s "${megabytes}m" "$EXTENSIONS/$NAME" || return 1
    else # nothing to mount on: add the folder to the directory, everything else in it stays reachable
        mount_tmpfs -o union,nobrowse -s "${megabytes}m" "$EXTENSIONS" || return 1
        chmod 755 "$EXTENSIONS" && mkdir "$EXTENSIONS/$NAME" || return 1
    fi
    cp -R "$LIBRARY/$NAME/Contents" "$EXTENSIONS/$NAME/" && chown -R 0:0 "$EXTENSIONS/$NAME" &&
        chmod -R u+rwX,go+rX,go-w "$EXTENSIONS/$NAME" &&
        diff -r "$LIBRARY/$NAME/Contents" "$EXTENSIONS/$NAME/Contents" &&
        mount_tmpfs -o nobrowse -s 1m "$LIBRARY" && chmod 755 "$LIBRARY"
}

# The Raspberry Pi 5 picture for About This Mac. This place is on the Data volume; an install never fails because of it.
install_types() {
    source="$(dirname "$0")/../boards/raspberry-pi-5/types/$TYPES_NAME"
    [ -d "$source" ] || source="$(dirname "$1")/$TYPES_NAME"
    if [ -d "$source" ] && [ -d "$TYPES_DIR" ] && rm -rf "${TYPES_DIR:?}/$TYPES_NAME" &&
        cp -R "$source" "$TYPES_DIR/" && chown -R 0:0 "$TYPES_DIR/$TYPES_NAME" &&
        chmod -R u=rwX,go=rX "$TYPES_DIR/$TYPES_NAME"; then
        # Each user has an own list of types. It takes ours only when all of CoreTypes is registered again.
        if [ -n "${SUDO_USER:-}" ] && [ -x "$LSREGISTER" ]; then
            sudo -u "$SUDO_USER" "$LSREGISTER" -f "$CORE_TYPES" ||
                echo "About This Mac may keep its usual picture: registering $TYPES_NAME failed"
        fi
        return 0
    fi
    echo "About This Mac keeps its usual picture: can't copy $TYPES_NAME to $TYPES_DIR"
}

case "${1:-}" in
boot) # run by launchd
    root_only
    date
    if covered "$LIBRARY"; then echo "already mounted"; exit 0; fi
    if [ -e "$KIT/remove" ]; then
        if [ -e "$KIT/no-library-copy" ]; then rm -rf "${LIBRARY:?}/$NAME"; fi
        rm -rf "$PLIST" "$KIT"
        echo "removed"
        exit 0
    fi
    take_staged
    loads "$LIBRARY/$NAME" || die "no usable plug-in in $LIBRARY: nothing mounted"
    if ! mount_plugin; then
        uncover
        die "mounting failed: the system runs as without this"
    fi
    echo "in place: $(cdhash "$EXTENSIONS/$NAME")"
    ;;
remove)
    root_only
    [ -d "$KIT" ] || die "not installed"
    touch "$KIT/remove"
    echo "restart to finish"
    ;;
status)
    if covered "$LIBRARY"; then echo "active: $(cdhash "$EXTENSIONS/$NAME")"; else echo "not active"; fi
    if [ -d "$KIT/$NAME" ]; then echo "waiting for a restart: $(cdhash "$KIT/$NAME")"; fi
    if [ -e "$KIT/remove" ]; then echo "a restart removes it"; fi
    if [ -f "$KIT/log" ]; then tail -n 3 "$KIT/log"; fi
    ;;
*)
    bundle="${1:-}"
    if [ ! -d "$bundle" ]; then sed -n '2,6s/^# \{0,1\}//p' "$0"; exit 2; fi
    root_only
    bundle=$(cd "$bundle" && pwd) # dlopen refuses relative paths here
    codesign --verify --strict --all-architectures "$bundle" || die "$bundle is not signed correctly"
    if ! loads "$bundle"; then
        echo "The running kernel doesn't load this build. Install the kernel image that came with it before you restart."
    fi
    if [ ! -d "$KIT" ]; then
        mkdir -p "$KIT" "$LIBRARY"
        if [ ! -d "$LIBRARY/$NAME" ]; then touch "$KIT/no-library-copy"; fi
    fi
    rm -rf "$KIT/remove" "${KIT:?}/$NAME" "$KIT/new"
    cp -R "$bundle" "$KIT/new"
    chown -R 0:0 "$KIT"
    chmod -R u+rwX,go+rX,go-w "$KIT"
    diff -r "$bundle" "$KIT/new" || die "the copy differs"
    mv "$KIT/new" "$KIT/$NAME"
    cp "$0" "$KIT/run.sh"
    cat > "$PLIST" <<END
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$LABEL</string>
<key>ProgramArguments</key><array><string>/bin/sh</string><string>$KIT/run.sh</string><string>boot</string></array>
<key>RunAtLoad</key><true/>
<key>StandardOutPath</key><string>$KIT/log</string>
<key>StandardErrorPath</key><string>$KIT/log</string>
</dict></plist>
END
    chown 0:0 "$PLIST" "$KIT/run.sh"
    chmod 644 "$PLIST" "$KIT/run.sh"
    install_types "$bundle"
    sync
    echo "ready: $(cdhash "$KIT/$NAME"). Restart to use it."
    ;;
esac
