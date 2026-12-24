#!/bin/bash
# Build libmetal2vulkan.dylib (runtime v2) from UniXNU/metal2vulkan@87a869f7fc4b
# + UniXNU/AdrenoMetal@bfb49d4e bridge + Scion ICD shim (icd.rs/coherence.rs).
set -e

M2V_REV=87a869f7fc4b73265d4812c40d8cccb6a83c7b17
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=$ROOT/xnu-deps/build/m2v-v2
RUST=${HAKIOS_RUST:-$ROOT/xnu-deps/rust}
HOSTBIN=$ROOT/xnu-deps/host/bin
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk

mkdir -p "$B/out/include" "$B/air"
cd "$B"

if [ ! -d src/.git ] || [ "$(git -C src rev-parse HEAD 2>/dev/null)" != "$M2V_REV" ]; then
	if [ ! -d src/.git ]; then
		git clone --filter=blob:none --no-checkout https://github.com/UniXNU/metal2vulkan.git src
	fi
	git -C src sparse-checkout init --cone
	git -C src sparse-checkout set crates/metal2vulkan crates/metal2vulkan-air crates/metal2vulkan-runtime
	git -C src cat-file -e "$M2V_REV^{commit}" 2>/dev/null || git -C src fetch origin "$M2V_REV"
	git -C src checkout -f --detach "$M2V_REV"
fi

LLVM_AS=$(command -v llvm-as-21 || command -v llvm-as)
"$LLVM_AS" -o "$B/air/scanout_convert.air" "$ROOT/tools/m2v-v2/shaders/scanout_convert.ll"
"$LLVM_AS" -o "$B/air/ycbcr_convert.air" "$ROOT/tools/m2v-v2/shaders/ycbcr_convert.ll"

rm -rf "$B/bridge"
cp -R "$ROOT/tools/m2v-v2/bridge" "$B/bridge"
cp "$B/bridge/NativeMetalObjects.h" "$B/bridge/NativeMetalBridge.h" "$B/out/include/"

export RUSTUP_HOME=$RUST/rustup
export CARGO_HOME=$RUST/cargo
HOST_CARGO=$(ls /root/.rustup/toolchains/*/bin/cargo 2>/dev/null | head -n 1 || true)
if [ -x "$HOST_CARGO" ]; then
	CARGO="$HOST_CARGO"
	TOOLCHAIN_DIR=$(ls -d "$RUSTUP_HOME"/toolchains/* | head -n 1)
	export RUSTC="$TOOLCHAIN_DIR/bin/rustc"
else
	CARGO=$CARGO_HOME/bin/cargo
fi

export M2V_RUNTIME_ID="m2v-v2-${M2V_REV:0:12}"
export M2V_SCANOUT_AIR="$B/air/scanout_convert.air"
export M2V_YCBCR_AIR="$B/air/ycbcr_convert.air"
export M2V_INSTALL_NAME=/redwood/lib/libmetal2vulkan.dylib
export IPHONEOS_DEPLOYMENT_TARGET=16.0
export SDKROOT="$SDK"
export CC_aarch64_apple_ios="$HOSTBIN/xnu-clang"
export CFLAGS_aarch64_apple_ios="-arch arm64 -isysroot $SDK"
export AR_aarch64_apple_ios=$(command -v llvm-ar-21 || command -v llvm-ar)
export CARGO_TARGET_AARCH64_APPLE_IOS_LINKER="$HOSTBIN/xnu-clang"
export CARGO_TARGET_AARCH64_APPLE_IOS_RUSTFLAGS="-C link-arg=-isysroot -C link-arg=$SDK"

echo "mk-m2v-v2.sh: building libmetal2vulkan.dylib (aarch64-apple-ios)..."
if [ ! -f "$B/bridge/Cargo.lock" ] && [ -f "$ROOT/xnu-deps/build/metal2vulkan/bridge/Cargo.lock" ]; then
	cp "$ROOT/xnu-deps/build/metal2vulkan/bridge/Cargo.lock" "$B/bridge/Cargo.lock"
fi
(cd "$B/bridge" && CARGO_TARGET_DIR="$B/target-ios" "$CARGO" build --offline --release --target aarch64-apple-ios)

"$HOSTBIN/strip" -x -o "$B/out/libmetal2vulkan.dylib" "$B/target-ios/aarch64-apple-ios/release/libmetal2vulkan_bridge.dylib"
install_name_tool -id /redwood/lib/libmetal2vulkan.dylib "$B/out/libmetal2vulkan.dylib" 2>/dev/null || true

echo "mk-m2v-v2.sh: built $B/out/libmetal2vulkan.dylib ($(stat -c %s "$B/out/libmetal2vulkan.dylib") bytes)"
sha256sum "$B/out/libmetal2vulkan.dylib"
