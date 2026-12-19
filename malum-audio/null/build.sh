#!/bin/bash
# Build MalumNullAudio.driver (the null CoreAudio output device) and its probe tool on an Apple silicon Mac.
# Output goes to build/malum-audio/ in the repo, or to $MALUM_OUT_DIR.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PROJECT="$(cd "$HERE/../.." && pwd)"
OUT="${MALUM_OUT_DIR:-$PROJECT/build/malum-audio}"
if [[ "$(uname -s)" != Darwin ]]; then
  echo "MalumNullAudio builds on macOS with the command line tools. See malum-audio/README.md." >&2
  exit 1
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
CC="$(xcrun -f clang)"
# Same CPU baseline as the rest of Malum's user space: the Pi 5's Cortex-A76.
CFLAGS=(-arch arm64 -mcpu=cortex-a76 -mmacosx-version-min=15.0 -isysroot "$SDK" -std=c17 -O2 -g
  -Wall -Wextra -Werror -fvisibility=hidden)

NAME=MalumNullAudio
BUNDLE="$OUT/$NAME.driver"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources" "$OUT/obj"
# Compile and link separately so clang doesn't drop a .dSYM inside the bundle.
"$CC" "${CFLAGS[@]}" -c "$HERE/$NAME.c" -o "$OUT/obj/$NAME.o"
"$CC" "${CFLAGS[@]}" -bundle -Wl,-exported_symbol,_${NAME}_Create \
  "$OUT/obj/$NAME.o" -framework CoreFoundation -o "$BUNDLE/Contents/MacOS/$NAME"
cp "$HERE/Info.plist" "$BUNDLE/Contents/Info.plist"
plutil -lint -s "$BUNDLE/Contents/Info.plist"
cp "$PROJECT/LICENSE" "$BUNDLE/Contents/Resources/LICENSE"
# Sign the whole bundle so the seal covers Info.plist and the licence too.
codesign --force --sign - --timestamp=none "$BUNDLE"
codesign --verify --strict "$BUNDLE"

PROBE="$OUT/malum-null-audio-probe"
"$CC" "${CFLAGS[@]}" -c "$HERE/null_audio_probe.c" -o "$OUT/obj/null_audio_probe.o"
"$CC" "${CFLAGS[@]}" "$OUT/obj/null_audio_probe.o" -framework CoreAudio -framework CoreFoundation -o "$PROBE"
codesign --force --sign - --timestamp=none "$PROBE"

cdhash() { codesign -d -vvv "$1" 2>&1 | sed -n 's/^CDHash=//p'; }
echo "BUNDLE=$BUNDLE"
echo "ARCHS=$(lipo -archs "$BUNDLE/Contents/MacOS/$NAME")"
echo "CDHASH_DRIVER=$(cdhash "$BUNDLE")"
echo "PROBE=$PROBE"
echo "CDHASH_PROBE=$(cdhash "$PROBE")"
