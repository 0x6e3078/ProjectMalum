#!/bin/bash -p
# Ported from Pectin (github.com/Cosmo/pectin, 8e19239) by Cosmo; used with permission.
# Explicit, board-local provisioning. The runtime never invokes this script.
set -euo pipefail
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
unset CDPATH
umask 077
source_dir=$(cd "$(/usr/bin/dirname "$0")" && pwd -P)
source "$source_dir/malum-boot"
cd /

command_path=/usr/local/bin/malum-boot
policy=/private/etc/sudoers.d/malum-boot
marker='# Managed by malum-boot setup.sh'

check_directory() {
    local mode listing
    [[ -d $1 && ! -L $1 ]] || fail "Expected a real directory at $1"
    [[ $(/usr/bin/stat -f %u "$1") == 0 ]] || fail "Expected root ownership of $1"
    mode=$(/usr/bin/stat -f %Lp "$1")
    (( (8#$mode & 0022) == 0 )) || fail "Unsafe directory permissions on $1"
    listing=$(/bin/ls -lde "$1")
    [[ $listing != *$'\n'* ]] || fail "Review access control entries on $1 before setup"
}

install_tool() {
    local user=$1
    [[ $user =~ ^[a-z_][a-z0-9._-]*$ && $user != root ]] || fail 'Expected a non-root account short name'
    [[ $(/usr/bin/id -un "$user") == "$user" && $(/usr/bin/id -u "$user") != 0 ]] ||
        fail "Cannot confirm local account $user"
    for path in "$helper" "$command_path" "$policy"; do
        [[ ! -e $path && ! -L $path ]] || fail "Refusing to overwrite $path"
    done
    /usr/sbin/visudo -cq

    # Stage the rule outside the include directory. Grant access last.
    stage=$(/usr/bin/mktemp -d /private/etc/.malum-boot.XXXXXXXX)
    created=()
    trap cleanup EXIT
    trap 'exit 1' HUP INT TERM
    printf '%s\n%s ALL=(root) NOPASSWD: %s ^(mount|unmount)( disk[0-9]+(s[0-9]+)?)?$\n' \
        "$marker" "$user" "$helper" > "$stage/rule"
    /bin/chmod 0440 "$stage/rule"
    /usr/sbin/visudo -cqf "$stage/rule"
    /usr/bin/install -o root -g wheel -m 0755 "$source_dir/malum-boot" "$helper"
    created+=("$helper")
    /bin/ln -s "$helper" "$command_path"
    created+=("$command_path")
    /bin/bash -n "$helper"
    /bin/ln "$stage/rule" "$policy"
    created+=("$policy")
    local parsed
    parsed=$(/usr/sbin/visudo -c)
    [[ $parsed == *'/sudoers.d/malum-boot:'* ]] || fail 'sudoers does not include the malum-boot rule'
    created=()
    printf 'Enabled maintenance of eligible BOOT volumes on connected drives for %s. Run malum-boot list.\n' "$user"
}

cleanup() {
    local i
    for ((i=${#created[@]}-1; i>=0; i--)); do
        /bin/unlink "${created[i]}"
    done
    if [[ -f $stage/rule ]]; then /bin/unlink "$stage/rule"; fi
    /bin/rmdir "$stage"
}

uninstall_tool() {
    [[ -f $policy && ! -L $policy && $(/usr/bin/head -n 1 "$policy") == "$marker" ]] ||
        fail 'No managed malum-boot rule found'
    [[ -L $command_path && $(/usr/bin/readlink "$command_path") == "$helper" ]] ||
        fail "Unexpected command at $command_path"
    [[ -f $helper && ! -L $helper ]] || fail 'Unexpected helper'
    /bin/unlink "$policy"
    /bin/unlink "$command_path"
    /bin/unlink "$helper"
    /usr/sbin/visudo -cq
    echo 'Removed malum-boot and its passwordless access rule.'
}

if ! { [[ $# == 2 && $1 == install ]] || [[ $# == 1 && $1 == uninstall ]]; }; then
    fail 'Usage: setup.sh install USER | setup.sh uninstall'
fi
(( EUID == 0 )) || fail 'Setup requires administrator authorization'
check_platform
for directory in /private /private/etc /private/etc/sudoers.d /usr /usr/local /usr/local/bin /usr/local/libexec; do
    check_directory "$directory"
done
case "$1" in
    install) install_tool "$2" ;;
    uninstall) uninstall_tool ;;
esac
