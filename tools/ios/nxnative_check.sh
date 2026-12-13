#!/bin/bash
# Compile check of nxnative's NVN -> Metal layer (third_party/nxnative, MIT) for iOS, before it is wired into the
# runtime (docs/NATIVE_METAL.md, iPhone step 2). Every source is compiled on its own and the run goes on past
# failures, so one CI run lists every error. Output: private/ios/nxnative_check.log (the summary at the end).
# Runs on macOS with Xcode 26 or later (Metal 4: MTL4Compiler).
set -u
N=third_party/nxnative
W=$PWD/private/ios/nxnative
LOG=$PWD/private/ios/nxnative_check.log
IOS_MIN=26.0
mkdir -p "$W/obj" "$W/msl"
: > "$LOG"
# The newest Xcode on the runner: nvn_mtl.m uses MetalFX API from the newest SDK (MTL4FXTemporalScaler content offsets).
ls -d /Applications/Xcode*.app | tee -a "$LOG"
NEWEST=$(ls -d /Applications/Xcode_*.app 2>/dev/null | sort -V | tail -1)
[ -n "$NEWEST" ] && sudo xcode-select -s "$NEWEST"
xcodebuild -version | tee -a "$LOG"
SDK=$(xcrun -sdk iphoneos --show-sdk-path)
# The host's own Metal shaders, compiled into a header (as nxnative's Makefile does for MSL_SDK=iphoneos).
python3 "$N/dm/gfx/tools/host_msl.py" --sdk iphoneos --min "$IOS_MIN" "$W/msl/host_msl_gen.h" "$N"/dm/gfx/msl/*.metal \
    >>"$LOG" 2>&1 || echo "host_msl.py failed" | tee -a "$LOG"
FLAGS=(-target "arm64-apple-ios$IOS_MIN" -isysroot "$SDK" -O1 -g0 -Wall -Wno-unused-function -fobjc-arc
       -I"$N/dm/gfx/nvn/include" -I"$N/gen" -I"$W/msl" -ferror-limit=50)
ok=0
bad=()
for f in "$N"/dm/gfx/nvn/*.c "$N"/dm/gfx/nvn/*.m "$N"/dm/gfx/nvn/*.S "$N"/dm/gfx/tex/*.c "$N"/dm/gfx/tex/*.m; do
    o="$W/obj/$(basename "$f").o"
    echo "=== $f" >>"$LOG"
    if xcrun -sdk iphoneos clang "${FLAGS[@]}" -c "$f" -o "$o" >>"$LOG" 2>&1; then
        ok=$((ok + 1))
    else
        bad+=("$f")
    fi
done
{
    echo "=== summary: $ok compiled, ${#bad[@]} failed"
    for f in "${bad[@]}"; do echo "failed: $f"; done
    echo "=== undefined symbols the layer needs from its host (nm of what compiled)"
    nm -u "$W"/obj/*.o 2>/dev/null | grep -E '^\s*_dm_|^\s*_g_' | sort -u
} | tee -a "$LOG"
exit 0
