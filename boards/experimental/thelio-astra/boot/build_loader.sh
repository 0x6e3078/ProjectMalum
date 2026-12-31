#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Builds the UEFI loader: build_loader.sh [FILE]. Needs clang and lld.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../../../.." && pwd)"
out="${1:-$root/build/work/thelio-astra/MalumAltra.efi}"
mkdir -p "$(dirname "$out")"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

clang --target=aarch64-unknown-windows -std=gnu11 -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector \
    -mgeneral-regs-only -mstrict-align -I "$root/drivers/experimental/altra/boot" \
    -c "$here/thelio_astra_loader.c" -o "$work/loader.obj"
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib "/out:$work/loader.efi" "$work/loader.obj"
mv "$work/loader.efi" "$out"
