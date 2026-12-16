#!/bin/bash
# The iOS player as an IPA with no game in it (tools/ios/README.md): acnh.app with MoltenVK in its Frameworks, signed
# ad hoc with tools/ios/acnh.entitlements (the sideloading tool signs it again with the player's Apple ID and keeps the
# entitlement). The game library is added on the player's computer (tools/ios/add_game.py).
#
# Runs on macOS with Xcode (the iOS SDK), cmake, ninja and curl: tools/ios/package_ipa.sh [version]
# Out: private/release/ACNHRecomp-<version>-iOS.ipa
set -euo pipefail
cd "$(dirname "$0")/../.."
VER=${1:-dev}
SDL3=${SDL3:-3.4.16}           # as tools/setup_acnh.py
VK_HEADERS=${VK_HEADERS:-1.4.357}
MVK=${MVK:-v1.4.2}             # MoltenVK, as the macOS package's
IOS_MIN=26.0                   # nxnative's Metal layer (Metal 4: MTL4Compiler), the Metal backend
W=$PWD/private/ios
OUT=$PWD/private/release
mkdir -p "$W" "$OUT"
IOS=(-DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$IOS_MIN
     -DCMAKE_BUILD_TYPE=Release -G Ninja)

echo "== SDL3 $SDL3 for iOS (static)"
if [ ! -f "$W/sdl/lib/cmake/SDL3/SDL3Config.cmake" ]; then
  curl -fsSL "https://github.com/libsdl-org/SDL/releases/download/release-$SDL3/SDL3-$SDL3.tar.gz" | tar -xz -C "$W"
  cmake -S "$W/SDL3-$SDL3" -B "$W/sdl-build" "${IOS[@]}" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF \
        -DSDL_EXAMPLES=OFF -DCMAKE_INSTALL_PREFIX="$W/sdl" >/dev/null
  cmake --build "$W/sdl-build" --target install >/dev/null
fi

echo "== Vulkan headers $VK_HEADERS"
VKH=$W/Vulkan-Headers-$VK_HEADERS
[ -f "$VKH/include/vulkan/vulkan.h" ] ||
  curl -fsSL "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v$VK_HEADERS.tar.gz" | tar -xz -C "$W"

echo "== MoltenVK $MVK (iOS)"
if [ ! -d "$W/mvk" ]; then
  mkdir -p "$W/mvk"
  curl -fsSL "https://github.com/KhronosGroup/MoltenVK/releases/download/$MVK/MoltenVK-ios.tar" | tar -x -C "$W/mvk"
fi
# The device (not simulator) slice of the dynamic xcframework: a framework, or a plain dylib in newer releases.
MVK_LIB=$(find "$W/mvk" -path '*dynamic*' -path '*ios-arm64/*' ! -path '*simulator*' \
               \( -name 'MoltenVK.framework' -o -name 'libMoltenVK.dylib' \) | head -n 1)
[ -n "$MVK_LIB" ] || { echo "MoltenVK's iOS device library not found in $W/mvk"; find "$W/mvk" -maxdepth 6; exit 1; }
echo "MoltenVK: $MVK_LIB"

# Dear ImGui (the settings screen), as tools/setup_acnh.py and the macOS package fetch it.
IMGUI=private/third_party/imgui
[ -f "$IMGUI/imgui.cpp" ] || { mkdir -p "$IMGUI" && curl -fsSL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9.tar.gz |
                               tar -xz --strip-components=1 -C "$IMGUI"; }

echo "== player"
B=$W/build
# Rust off: rust/rust.cmake has no iOS target (on Apple it builds aarch64-apple-darwin); every Rust function has
# its C++ twin, which the player uses then
cmake -S . -B "$B" "${IOS[@]}" -DNX_RUST=OFF -DNX_GAME=acnh -DNX_GEN_DIR="$B/no-gen" -DSDL3_DIR="$W/sdl/lib/cmake/SDL3" \
      -DNX_VULKAN_INCLUDE="$VKH/include" -DNX_IOS_VERSION="$(echo "$VER" | sed -E 's/^v//; s/[^0-9.].*$//; s/^$/0.0.0/')"
cmake --build "$B" --target acnh

echo "== IPA"
APP=$(find "$B" -maxdepth 2 -name 'acnh.app' -type d | head -n 1)
[ -n "$APP" ] || { echo "acnh.app not built"; exit 1; }
P=$W/Payload
rm -rf "$P" && mkdir -p "$P"
cp -R "$APP" "$P/"
mkdir -p "$P/acnh.app/Frameworks"
cp -R "$MVK_LIB" "$P/acnh.app/Frameworks/"
cp LICENSE "$P/acnh.app/LICENSE.txt" 2>/dev/null || true
# A test library linked by Apple's tools: the player loads every nxtest_*.framework and logs whether iOS accepted it
# (game_folder.cpp), to tell a library iOS refuses for how zig laid it out from one refused for its signing.
T=$P/acnh.app/Frameworks/nxtest_apple.framework
mkdir -p "$T"
echo 'extern "C" __attribute__((visibility("default"))) int nxtest() { return 42; }' > "$W/nxtest.cpp"
xcrun -sdk iphoneos clang++ -arch arm64 -miphoneos-version-min=$IOS_MIN -dynamiclib \
      -install_name @rpath/nxtest_apple.framework/nxtest_apple "$W/nxtest.cpp" -o "$T/nxtest_apple"
sed -e 's/acnh_game/nxtest_apple/g' -e 's/ios\.game/ios.nxtest-apple/' tools/ios/framework.plist > "$T/Info.plist"
# Ad hoc signatures: the libraries first, then the app with its entitlement. A sideloading tool signs it all again.
for f in "$P/acnh.app/Frameworks/"*; do codesign --force --sign - "$f"; done
codesign --force --sign - --entitlements tools/ios/acnh.entitlements "$P/acnh.app"
codesign -d --entitlements - "$P/acnh.app" | grep -q increased-memory-limit || { echo "entitlement missing"; exit 1; }
IPA=$OUT/ACNHRecomp-$VER-iOS.ipa
rm -f "$IPA"
(cd "$W" && zip -qry "$IPA" Payload)
ls -l "$IPA"
