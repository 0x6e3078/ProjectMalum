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
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test caps_host_test ms_host_test lay_host_test stitch_refl_test blitall_host_test smp_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test sim_host_test; do
  xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -I"$ROOT/malum-air2v3d/runtime" -I"$ROOT/malum-metal/v3d" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface -framework CoreVideo -framework QuartzCore "$ROOT/tests/metal/$t.m" -o "$t"
done
cp caps_host_test caps/WindowServer; cp caps_host_test caps/iconservicesagent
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
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test ms_host_test lay_host_test blitall_host_test smp_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test sim_host_test; do run $t ./$t "$B"; done
run caps_app ./caps_host_test "$B"
run caps_ws ./caps/WindowServer "$B"
run caps_isa ./caps/iconservicesagent "$B"
run sim_metal_host "./$SIMHOST" "$B"
run stitch ./stitch_refl_test "$B" "$INPUTS/tests/fisheye_coreimage.ci.metal"
exit "$failed"
