#!/bin/bash
# Build HakiosMetal.bundle/HakiosMetal and HakiosMetalVK.dylib using
# UniXNU/AdrenoMetal@bfb49d4e frontend over libmetal2vulkan.dylib (runtime v2).
set -e

ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk
OUT=$ROOT/xnu-deps/build/m2v-v2/out
CC=$ROOT/xnu-deps/host/bin/xnu-clang
CXX=$ROOT/xnu-deps/host/bin/xnu-clang++

[ -f "$OUT/libmetal2vulkan.dylib" ] || {
	echo "mk-metalvk26.sh: missing $OUT/libmetal2vulkan.dylib (run tools/mk-m2v-v2.sh first)" >&2
	exit 1
}

"$CC" -arch arm64 -isysroot "$SDK" -O2 -c -o "$OUT/hakios_metal_shown.o" \
	"$ROOT/userland/src/hakios_metal_shown.c"

MVKXX=("$CXX" -arch arm64 -isysroot "$SDK" -O2 -fuse-cxa-atexit -std=c++17 -stdlib=libc++)

"${MVKXX[@]}" -fno-objc-arc -bundle \
	-framework Foundation -framework Metal -framework IOKit -framework CoreFoundation -lobjc \
	-o "$OUT/HakiosMetal" \
	"$ROOT/userland/src/metalvk26/HakiosMetalVK.mm" "$OUT/hakios_metal_shown.o"

"${MVKXX[@]}" -fobjc-arc -Wno-deprecated-declarations \
	-include "$ROOT/tools/m2v/ios16-compat.h" \
	-I"$ROOT/tools/m2v-v2" -I"$ROOT/userland/src/metalvk26" \
	-dynamiclib -install_name /redwood/lib/HakiosMetal.bundle/HakiosMetalVK.dylib \
	-framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -lobjc \
	-o "$OUT/HakiosMetalVK.dylib" \
	"$ROOT/userland/src/metalvk26/HakiosMetalVKOpen.mm" \
	"$ROOT/userland/src/metalvk26/NativeBridgeMetalFrontend.mm" \
	"$OUT/hakios_metal_shown.o" "$OUT/libmetal2vulkan.dylib"

"$ROOT/xnu-deps/host/bin/strip" -x "$OUT/HakiosMetal" "$OUT/HakiosMetalVK.dylib"
ls -la "$OUT/HakiosMetal" "$OUT/HakiosMetalVK.dylib" "$OUT/libmetal2vulkan.dylib"
sha256sum "$OUT/HakiosMetal" "$OUT/HakiosMetalVK.dylib" "$OUT/libmetal2vulkan.dylib"
