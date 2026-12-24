#!/bin/bash
# Build libmetal2vulkan.dylib aligned with Dracen-W/MaliMetal (Bifrost v7 verified):
# steelbrain/metal2vulkan@46e7cc96 + patch 0063 + 0001-ios-disable-host-shadow-splice + copied.rs fallback
# + AdrenoMetal@cc0a4e8e bridge + Scion icd.rs/coherence.rs.
set -e

M2V_REV=46e7cc96a284150bdf19b4a6a7890b0a8bc0ef71
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=$ROOT/xnu-deps/build/m2v-mm
RUST=${HAKIOS_RUST:-$ROOT/xnu-deps/rust}
HOSTBIN=$ROOT/xnu-deps/host/bin
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk

mkdir -p "$B/out/include" "$B/air"
cd "$B"

if [ ! -d src/.git ] || [ "$(git -C src rev-parse HEAD 2>/dev/null)" != "$M2V_REV" ]; then
	if [ ! -d src/.git ]; then
		git clone --filter=blob:none --no-checkout https://github.com/steelbrain/metal2vulkan.git src
	fi
	git -C src sparse-checkout init --cone
	git -C src sparse-checkout set crates/metal2vulkan crates/metal2vulkan-air crates/metal2vulkan-runtime
	git -C src cat-file -e "$M2V_REV^{commit}" 2>/dev/null || git -C src fetch origin "$M2V_REV"
	git -C src checkout -f --detach "$M2V_REV"
fi

# Apply MaliMetal patches idempotently
if [ -z "$(git -C src status --porcelain)" ]; then
	echo "mk-m2v-mm.sh: applying 0063 + 0001-ios-disable-host-shadow-splice + copied.rs iOS fallback..."
	git -C src apply \
		--include='crates/metal2vulkan/*' \
		--include='crates/metal2vulkan-air/*' \
		--include='crates/metal2vulkan-runtime/*' \
		"$ROOT/tools/m2v-mm/patches/0063-main-optimizations-on-development-46e7cc96.patch"
	git -C src apply "$ROOT/tools/m2v-mm/patches/0001-ios-disable-host-shadow-splice.patch"
	COPIED_RS="$B/src/crates/metal2vulkan-runtime/src/copied.rs"
	if ! grep -q 'not(any(target_os = "linux", target_os = "macos"))' "$COPIED_RS"; then
		cat >> "$COPIED_RS" <<'RS_EOF'

#[cfg(not(any(target_os = "linux", target_os = "macos")))]
pub(crate) fn read_pages(_pages: NonNull<u8>, _into: &mut [u8]) -> bool {
    false
}
RS_EOF
	fi
fi

LLVM_AS=$(command -v llvm-as-21 || command -v llvm-as)
"$LLVM_AS" -o "$B/air/scanout_convert.air" "$ROOT/tools/m2v-mm/shaders/scanout_convert.ll"

rm -rf "$B/bridge"
cp -R "$ROOT/tools/m2v-mm/bridge" "$B/bridge"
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

export M2V_RUNTIME_ID="m2v-mm-${M2V_REV:0:12}"
export M2V_SCANOUT_AIR="$B/air/scanout_convert.air"
export M2V_INSTALL_NAME=/redwood/lib/libmetal2vulkan.dylib
export IPHONEOS_DEPLOYMENT_TARGET=16.0
export SDKROOT="$SDK"
export CC_aarch64_apple_ios="$HOSTBIN/xnu-clang"
export CFLAGS_aarch64_apple_ios="-arch arm64 -isysroot $SDK"
export AR_aarch64_apple_ios=$(command -v llvm-ar-21 || command -v llvm-ar)
export CARGO_TARGET_AARCH64_APPLE_IOS_LINKER="$HOSTBIN/xnu-clang"
export CARGO_TARGET_AARCH64_APPLE_IOS_RUSTFLAGS="-C link-arg=-isysroot -C link-arg=$SDK"

echo "mk-m2v-mm.sh: building libmetal2vulkan.dylib (aarch64-apple-ios)..."
(cd "$B/bridge" && CARGO_TARGET_DIR="$B/target-ios" "$CARGO" build --offline --release --target aarch64-apple-ios)

"$HOSTBIN/strip" -x -o "$B/out/libmetal2vulkan.dylib" "$B/target-ios/aarch64-apple-ios/release/libmetal2vulkan_bridge.dylib"
install_name_tool -id /redwood/lib/libmetal2vulkan.dylib "$B/out/libmetal2vulkan.dylib" 2>/dev/null || true

echo "mk-m2v-mm.sh: built $B/out/libmetal2vulkan.dylib ($(stat -c %s "$B/out/libmetal2vulkan.dylib") bytes)"
sha256sum "$B/out/libmetal2vulkan.dylib"
