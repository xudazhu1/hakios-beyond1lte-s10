#!/bin/bash
# Build Mesa 26.3.1 DRM-free PanVK (Bifrost v7) for HakiOS S10 (Exynos 9820 / Mali-G76).
# Uses Dracen-W/MaliMetal's 18 native-only patches + HakiOS patch 0025 (is_fragment flag),
# linked against tools/panvk26/native_mali_kmod_hakios.c (HakiosMali IOUserClient).
set -e
shopt -s nullglob

VERSION=26.3.1
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
source "$ROOT/xnu-env.sh"

B=$ROOT/xnu-deps/build/panvk26
SDK=$THEOS/sdks/iPhoneOS16.5.sdk
CC=$ROOT/xnu-deps/host/bin/xnu-clang
KMOD_DIR=$ROOT/tools/panvk26

mkdir -p "$B/out" "$B/mesa-host/bin"
cd "$B"

PATCHLIST=("$KMOD_DIR"/patches/*.patch)
PATCHES=$(cat "${PATCHLIST[@]}" | sha256sum | cut -d' ' -f1)

if [ ! -d "mesa-$VERSION" ] || [ "$(cat "mesa-$VERSION/.hakios-patches" 2>/dev/null)" != "$PATCHES" ]; then
	if [ ! -f "mesa-$VERSION.tar.xz" ]; then
		echo "mk-panvk26.sh: downloading mesa-$VERSION.tar.xz (with resume)..."
		curl -fL -C - --retry 15 --retry-delay 2 --retry-all-errors \
			-o "mesa-$VERSION.tar.xz.part" "https://archive.mesa3d.org/mesa-$VERSION.tar.xz"
		mv "mesa-$VERSION.tar.xz.part" "mesa-$VERSION.tar.xz"
	fi
	rm -rf "mesa-$VERSION" build build-host
	tar xJf "mesa-$VERSION.tar.xz"
	for p in "${PATCHLIST[@]}"; do
		echo "mk-panvk26.sh: applying $(basename "$p")"
		patch -s --no-backup-if-mismatch -d "mesa-$VERSION" -p1 < "$p"
	done
	echo "$PATCHES" > "mesa-$VERSION/.hakios-patches"
fi

if [ ! -x venv/bin/python3 ]; then
	if [ -x "$ROOT/xnu-deps/build/panvk/venv/bin/python3" ]; then
		ln -sfn "$ROOT/xnu-deps/build/panvk/venv" venv
	else
		python3 -m venv venv
		venv/bin/pip -q install mako pyyaml packaging
	fi
fi
export PATH=$B/venv/bin:$B/mesa-host/bin:$PATH

# Step 1: Build host mesa_clc, vtn_bindgen2, panfrost_compile (needed by Mesa 26.3.1 PanVK cross-build)
if [ ! -x "$B/mesa-host/bin/mesa_clc" ] || [ ! -x "$B/mesa-host/bin/vtn_bindgen2" ] || [ ! -x "$B/mesa-host/bin/panfrost_compile" ]; then
	echo "mk-panvk26.sh: building host mesa_clc / vtn_bindgen2 / panfrost_compile..."
	if [ ! -f build-host/build.ninja ]; then
		CC=cc CXX=c++ meson setup build-host "mesa-$VERSION" --prefix="$B/mesa-host" \
			-Dvulkan-drivers=panfrost -Dgallium-drivers= \
			-Dglx=disabled -Degl=disabled -Dgbm=disabled -Dplatforms= \
			-Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled \
			-Dshader-cache=disabled -Dbuild-tests=false \
			-Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
			-Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
			-Dpanfrost-native-only=true \
			-Dc_args="-I$KMOD_DIR" -Dcpp_args="-I$KMOD_DIR" > meson-host.log 2>&1 || {
			tail -n 60 meson-host.log >&2
			exit 1
		}
	fi
	ninja -j "${JOBS:-8}" -C build-host \
		src/compiler/clc/mesa_clc \
		src/compiler/spirv/vtn_bindgen2 \
		src/panfrost/clc/panfrost_compile > ninja-host.log 2>&1 || {
		tail -n 60 ninja-host.log >&2
		exit 1
	}
	cp build-host/src/compiler/clc/mesa_clc "$B/mesa-host/bin/"
	cp build-host/src/compiler/spirv/vtn_bindgen2 "$B/mesa-host/bin/"
	cp build-host/src/panfrost/clc/panfrost_compile "$B/mesa-host/bin/"
fi

# Step 2: Compile HakiosMali native_mali_kmod facade (strong symbols overriding weak declarations in Mesa)
"$CC" -arch arm64 -isysroot "$SDK" -O2 -Wall -Wextra -fPIC \
	-I"$KMOD_DIR" -c "$KMOD_DIR/native_mali_kmod_hakios.c" -o "$B/native_mali_kmod_hakios.o"

cat > cross.ini <<INI
[binaries]
c = ['$CC', '-arch', 'arm64', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-Dsecure_getenv=getenv', '-I$KMOD_DIR']
cpp = ['$CC++', '-arch', 'arm64', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-Dsecure_getenv=getenv', '-fuse-cxa-atexit', '-stdlib=libc++', '-I$KMOD_DIR']
objc = ['$CC', '-arch', 'arm64', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-I$KMOD_DIR']
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI

OPTIONS=(
	--wrap-mode=nofallback
	--prefix=/redwood
	--libdir=lib
	--buildtype=release
	-Db_ndebug=true
	-Dpanfrost-native-only=true
	-Dplatforms=
	-Dgallium-drivers=
	-Dvulkan-drivers=panfrost
	-Dglx=disabled
	-Degl=disabled
	-Dgbm=disabled
	-Dllvm=disabled
	-Dmesa-clc=system
	-Dprecomp-compiler=system
	-Dzlib=disabled
	-Dgles1=disabled
	-Dgles2=disabled
	-Dopengl=false
	-Dzstd=disabled
	-Dxmlconfig=disabled
	-Dexpat=disabled
	-Dshader-cache=disabled
	-Dvalgrind=disabled
	-Dlibunwind=disabled
	-Dglvnd=disabled
	-Dvideo-codecs=
	-Dtools=
	-Dgallium-va=disabled
	-Dbuild-tests=false
	-Dvulkan-layers=
	-Dperfetto=false
	-Dc_link_args="['$B/native_mali_kmod_hakios.o', '-framework', 'IOKit']"
	-Dcpp_link_args="['$B/native_mali_kmod_hakios.o', '-framework', 'IOKit']"
)

if [ ! -f build/build.ninja ]; then
	echo "mk-panvk26.sh: configuring Mesa $VERSION PanVK for iOS arm64..."
	meson setup build "mesa-$VERSION" --cross-file cross.ini "${OPTIONS[@]}" > meson-setup.log 2>&1 || {
		tail -n 60 meson-setup.log >&2
		exit 1
	}
fi

echo "mk-panvk26.sh: building libvulkan_panfrost.dylib..."
CCC_OVERRIDE_OPTIONS='# +-Wl,-undefined,dynamic_lookup' \
	ninja -j "${JOBS:-8}" -C build src/panfrost/vulkan/libvulkan_panfrost.dylib > ninja-ios.log 2>&1 || {
	tail -n 80 ninja-ios.log >&2
	exit 1
}

llvm-strip -x -o out/libvulkan_panfrost.dylib build/src/panfrost/vulkan/libvulkan_panfrost.dylib
install_name_tool -id /redwood/lib/libvulkan_panfrost.dylib out/libvulkan_panfrost.dylib 2>/dev/null || true

nm -gU out/libvulkan_panfrost.dylib | awk '{ print substr($3, 2) }' | sort > out/exported.txt
nm -m out/libvulkan_panfrost.dylib | grep 'dynamically looked up' | grep -v 'weak external' \
	| sed 's/.*external _//; s/ .*//' > out/missing.txt || true
if [ -s out/missing.txt ]; then
	echo "mk-panvk26.sh: unresolved non-weak symbols: $(tr '\n' ' ' < out/missing.txt)" >&2
	exit 1
fi
nm -m out/libvulkan_panfrost.dylib | grep -c 'dynamically looked up' > out/weak-entrypoints.txt || true

"$CC" -arch arm64 -isysroot "$SDK" -O2 -Wall -I"mesa-$VERSION/include" \
	-o out/vk_smoke "$ROOT/tools/vk/vk_smoke.c" out/libvulkan_panfrost.dylib -Wl,-rpath,@executable_path

echo "mk-panvk26.sh: Mesa $VERSION PanVK (ios): $B/out/libvulkan_panfrost.dylib ($(stat -c %s out/libvulkan_panfrost.dylib) bytes), $(grep -c '^vk_icd' out/exported.txt) vk_icd* exports, $(cat out/weak-entrypoints.txt) weak entrypoints"
