#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
INPUTS="${MALUM_GRAPHICS_INPUTS:-$ROOT/build/downloads}"
B="${1:?pass the signed bundle executable path}"
python3 -B - "$B" <<'PYTEST'
import os, pathlib, sys
image = pathlib.Path(sys.argv[1]).read_bytes()
diagnostics = os.environ.get("MALUM_GRAPHICS_DIAGNOSTICS", "0") == "1"
for flag in ("off", "on", "trace", "perf_reset", "perf_frames", "present_timing"):
    path = ("/private/tmp/malum_" + flag).encode() + b"\0"
    if (path in image) != diagnostics:
        sys.exit(f"Unexpected diagnostic flag in driver configuration: {flag}")
PYTEST
principal=$(plutil -extract NSPrincipalClass raw -o - "$(dirname "$B")/../Info.plist")
mkdir -p "$ROOT/build/tests/metal/caps"
cd "$ROOT/build/tests/metal"
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test caps_host_test surfuse_host_test ms_host_test lay_host_test stitch_refl_test blitall_host_test smp_host_test vis_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test reflection_host_test sim_host_test surface_size_test lifetime_host_test; do
  xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -I"$ROOT/drivers/v3d71/air2v3d/runtime" -I"$ROOT/drivers/v3d71/metal/v3d" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface -framework CoreVideo -framework QuartzCore "$ROOT/tests/metal/$t.m" -o "$t"
done
xcrun swiftc -swift-version 5 -O "$ROOT/tests/metal/await_test.swift" -o await_test
mkdir -p surfuse; cp surfuse_host_test surfuse/WindowServer
# WebKit's ANGLE on the plug-in: the library half stands in for the accelerator, so it must be there at launch
webgl=(-I"$ROOT/drivers/v3d71" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface -framework IOKit "$ROOT/tests/metal/webgl_host_test.m")
xcrun clang -DWEBGL_HOST_INTERPOSE -dynamiclib -install_name @executable_path/libwebglhost.dylib "${webgl[@]}" -o libwebglhost.dylib
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" "${webgl[@]}" libwebglhost.dylib -o webgl_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/metal/minecraft_host_test.m" libwebglhost.dylib -o minecraft_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework AppKit -framework Metal -framework SpriteKit "$ROOT/tests/metal/spritekit_host_test.m" libwebglhost.dylib -o spritekit_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/metal/heap_alias_host_test.m" libwebglhost.dylib -o heap_alias_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface "$ROOT/tests/metal/root_host_test.m" libwebglhost.dylib -o root_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -Wno-four-char-constants -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface "$ROOT/tests/metal/surface_seed_test.m" libwebglhost.dylib -o surface_seed_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/metal/buffer_owner_test.m" libwebglhost.dylib -o buffer_owner_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/pi/clip_distances.m" libwebglhost.dylib -o clip_distances
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/pi/stage_values.m" libwebglhost.dylib -o stage_values
mkdir -p owner; cp libwebglhost.dylib owner/; cp buffer_owner_test owner/WindowServer
# Cache maintenance, on a stand-in whose CPU cache the GPU does not see
xcrun clang -DWEBGL_HOST_INTERPOSE -dynamiclib -install_name @executable_path/libcachetest.dylib -I"$ROOT/drivers/v3d71" -fobjc-arc -g -O2 -framework Foundation -framework Metal -framework IOSurface -framework IOKit "$ROOT/tests/metal/cache_test.m" -o libcachetest.dylib
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -O2 -framework Foundation -framework Metal "$ROOT/tests/metal/cache_test.m" libcachetest.dylib -o cache_test
cache() { # as it is, with each part switched off (diagnostics builds), and with faults that it must find
    local w m
    for w in none cleanrange cleanonce cleanread "cleanrange cleanonce cleanread"; do
        CACHE_OFF=$w ./cache_test "$B" 40 200 2>/dev/null > cache_words.txt || { echo "off: $w"; tail -5 cache_words.txt; return 1; }
        echo "off: $w: $(tail -2 cache_words.txt | head -1)"
    done
    for m in 1 2 3 4; do
        CACHE_MUTANT=$m ./cache_test "$B" 40 200 2>/dev/null > cache_mutant.txt && { echo "fault $m was not found"; return 1; }
        grep -q '^FAIL seed' cache_mutant.txt || { echo "fault $m ended otherwise"; tail -3 cache_mutant.txt; return 1; }
        echo "fault $m: $(grep '^FAIL seed' cache_mutant.txt)"
    done
    echo PASSED
}
# Merged render passes against separate ones, on a model of the hardware's loads, stores and copies
G="$ROOT/build/graphics"
model=(-I"$ROOT/drivers/v3d71" -I"$ROOT/drivers/v3d71/metal" -I"$ROOT/drivers/v3d71/metal/freestanding" -I"$G/out/generated" -I"$G/mesa/src" -I"$G/mesa/include" -I"$G/out/mesa-build/src/broadcom/cle" -I"$G/out/mesa-build/src/broadcom" -I"$G/out/mesa-build/src")
frameworks=(-fobjc-arc -g -O2 -framework Foundation -framework Metal -framework IOSurface -framework IOKit)
xcrun clang -DWEBGL_HOST_INTERPOSE -dynamiclib -install_name @executable_path/libwebjobs.dylib -Wno-initializer-overrides "${model[@]}" "${frameworks[@]}" "$ROOT/tests/metal/web_jobs_test.m" -o libwebjobs.dylib
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" "${frameworks[@]}" "$ROOT/tests/metal/web_jobs_test.m" libwebjobs.dylib -o web_jobs_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface "$ROOT/tests/metal/queue_order_test.m" libwebjobs.dylib -o queue_order_test
# A pass on two planes, as WindowServer records the screen
mkdir -p targets; cp libwebjobs.dylib targets/
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" "${frameworks[@]}" "$ROOT/tests/metal/two_targets_test.m" libwebjobs.dylib -o targets/WindowServer
# Targets of two Y'CbCr planes, as WindowServer records in the other formats
mkdir -p ycbcr; cp libwebjobs.dylib ycbcr/
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -Wno-four-char-constants "-I$ROOT/drivers/v3d71/metal" "${frameworks[@]}" "$ROOT/tests/metal/ycbcr_targets_test.m" libwebjobs.dylib -o ycbcr/WindowServer
# Depth and stencil textures filled, copied and read, against what a pass loads from them
xcrun clang -DSTENCIL_ACCESS_STANDIN -DWEBGL_HOST_INTERPOSE -dynamiclib -install_name @executable_path/libstencil.dylib -Wno-initializer-overrides "${model[@]}" "${frameworks[@]}" "$ROOT/tests/metal/stencil_access_test.m" -o libstencil.dylib
xcrun clang -DSTENCIL_ACCESS_HOST "-DMALUM_DEVICE_CLASS=\"$principal\"" "${frameworks[@]}" "$ROOT/tests/metal/stencil_access_test.m" libstencil.dylib -o stencil_access_test
web_jobs_async_vs_sync() { # always-on: real pixel determinism and async == sync equivalence
    # the sibling textures alone, also where a surface's seed does not move and so gives nothing away
    WEB_JOBS_OFF=seedbump ./web_jobs_test "$B" 0 0 2>/dev/null > web_jobs_seedbump.txt || { tail -5 web_jobs_seedbump.txt; return 1; }
    MALUM_SYNC_COMMIT=1 WEB_JOBS_OFF=none ./web_jobs_test "$B" 60 150 2>/dev/null > web_jobs_sync.txt || { tail -3 web_jobs_sync.txt; return 1; }
    echo "sync:   $(tail -1 web_jobs_sync.txt)"
    WEB_JOBS_OFF=none ./web_jobs_test "$B" 60 150 2>/dev/null > web_jobs_async1.txt || { tail -3 web_jobs_async1.txt; return 1; }
    echo "async1: $(tail -1 web_jobs_async1.txt)"
    WEB_JOBS_OFF=none ./web_jobs_test "$B" 60 150 2>/dev/null > web_jobs_async2.txt || { tail -3 web_jobs_async2.txt; return 1; }
    echo "async2: $(tail -1 web_jobs_async2.txt)"
    cmp <(grep ^pixels web_jobs_async1.txt) <(grep ^pixels web_jobs_async2.txt) || { echo "FAIL async non-determinism (async1 != async2)"; return 1; }
    cmp <(grep ^pixels web_jobs_sync.txt) <(grep ^pixels web_jobs_async1.txt) || { echo "FAIL async vs sync pixel mismatch"; return 1; }
    echo PASSED
}
web_jobs_merge_equiv() { # diagnostics-only: pass-merge toggles must actually alter job count and match pixels
    local w
    for w in passmerge mergestore asyncpass none; do
        WEB_JOBS_OFF=$w ./web_jobs_test "$B" 60 150 2>/dev/null > "web_jobs_$w.txt" || { tail -3 "web_jobs_$w.txt"; return 1; }
        echo "$w: $(tail -1 "web_jobs_$w.txt")"
    done
    for w in mergestore asyncpass none; do
        cmp <(grep ^pixels web_jobs_passmerge.txt) <(grep ^pixels "web_jobs_$w.txt") || { echo "FAIL passmerge vs $w pixel mismatch"; return 1; }
    done
    if [ "$(grep -o '^total: [0-9]* jobs' web_jobs_passmerge.txt)" = "$(grep -o '^total: [0-9]* jobs' web_jobs_none.txt)" ]; then
        echo "FAIL passmerge toggle had no effect (jobs equal to none)"
        return 1
    fi
    echo PASSED
}
cp caps_host_test caps/WindowServer; cp caps_host_test caps/iconservicesagent
mkdir -p p4; cp p4_host_test p4/WindowServer
mkdir -p ycc2p; cp ycc2p_ivars ycc2p/WindowServer
mkdir -p surface; cp surface_size_test surface/WindowServer
SIMHOST="caps/SimMetalHost (Malum Test: render-server)" # CoreSimulator's service name pattern
cp sim_host_test "$SIMHOST"
failed=0
run() {
    local name="$1" log
    shift
    log="$name.log"
    if "$@" > "$log" 2>&1 && grep -q PASSED "$log"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        tail -10 "$log"
        failed=1
    fi
}
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test ms_host_test lay_host_test blitall_host_test smp_host_test vis_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test sim_host_test surface_size_test lifetime_host_test; do run $t ./$t "$B"; done
run await ./await_test "$B" "$principal"
run surfuse_app ./surfuse_host_test "$B" app
run surfuse_ws ./surfuse/WindowServer "$B" ws
run p4_ws ./p4/WindowServer "$B" ws
run ycc2p_ivars_ws ./ycc2p/WindowServer "$B"
run surface_size_ws ./surface/WindowServer "$B"
run caps_app ./caps_host_test "$B"
run caps_ws ./caps/WindowServer "$B"
run caps_isa ./caps/iconservicesagent "$B"
run sim_metal_host "./$SIMHOST" "$B"
run webgl ./webgl_host_test "$B"
run web_jobs_async_vs_sync web_jobs_async_vs_sync
if [[ "${MALUM_GRAPHICS_DIAGNOSTICS:-0}" == "1" ]]; then
    run web_jobs_merge_equiv web_jobs_merge_equiv
else
    echo "SKIP web_jobs_merge_equiv: MALUM_GRAPHICS_DIAGNOSTICS=0 (malum_off compiled out; no pass-merge toggle to compare)"
fi
run two_targets ./targets/WindowServer "$B"
run ycbcr_targets ./ycbcr/WindowServer "$B" "$ROOT/drivers/v3d71/air2v3d/runtime/mfcs_ycbcr.metal"
run cache cache
run minecraft ./minecraft_host_test "$B"
run spritekit ./spritekit_host_test "$B"
run heap_alias ./heap_alias_host_test "$B"
run root ./root_host_test "$B"
run surface_seed ./surface_seed_test "$B"
run buffer_owner ./buffer_owner_test "$B"
run buffer_owner_ws ./owner/WindowServer "$B"
run queue_order ./queue_order_test "$B"
run queue_order_sync env MALUM_SYNC_COMMIT=1 ./queue_order_test "$B"
run clip_distances bash -c './clip_distances "$1" && echo PASSED' clip "$B"
run stage_values bash -c './stage_values "$1" && echo PASSED' values "$B"
run reflection ./reflection_host_test "$B" "$ROOT"/drivers/v3d71/air2v3d/runtime/*.metal "$ROOT"/tests/graphics/*/*.metal "$ROOT"/tests/pi/*.metal
run stencil_access ./stencil_access_test "$B"
stitch_input="$INPUTS/tests/fisheye_coreimage.ci.metal"
if [[ -f "$stitch_input" ]]; then
    run stitch ./stitch_refl_test "$B" "$stitch_input"
else
    echo "SKIP stitch: no $stitch_input. It is a Core Image stitchable shader you provide (drivers/v3d71/metal/README.md)"
fi
exit "$failed"
