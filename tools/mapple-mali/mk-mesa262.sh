#!/bin/bash
# Cross-compile Mesa 26.2.6 Gallium Panfrost (Bifrost v7 / Valhall, no LLVM, no Vulkan)
# for iOS 16.5 arm64 using open-mapple/mapple_gpu_mali patches (0001..0014).
set -euo pipefail

ROOT=${ROOT:-/root/hakios-build/scion-kernel}
REF=${REF:-/mnt/d/project/hakios/refs/mapple_gpu_mali}
WORK=$ROOT/xnu-deps/build/mapple-mali
SRC=$WORK/mesa-26.2.6
HOST_BUILD=$WORK/mesa-host
IOS_BUILD=$WORK/mesa-ios
OUT=$WORK/out/ios
LIBDRM=$WORK/libdrm-xnu
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk
HOST_BIN=$ROOT/xnu-deps/host/bin
JOBS=${JOBS:-$(nproc)}

mkdir -p "$WORK" "$OUT/lib"

echo "=== [1/4] Prepare libdrm-xnu headers & pkgconfig ==="
rm -rf "$LIBDRM"
cp -r "$REF/libdrm-xnu" "$LIBDRM"
sed -i 's/\r$//' "$LIBDRM/pkgconfig/"*.pc 2>/dev/null || true
for pc in "$LIBDRM/pkgconfig/"*.pc; do
	sed -i "s|^prefix=.*|prefix=$LIBDRM|g; s|@GPU@|$WORK|g" "$pc"
done
# Ensure a valid libdrm.pc exists for meson
cat > "$LIBDRM/pkgconfig/libdrm.pc" <<EOF
prefix=$LIBDRM
includedir=\${prefix}/include
Name: libdrm
Description: Userspace interface to kernel DRM services (XNU shim)
Version: 2.4.124
Cflags: -I\${includedir} -I\${includedir}/libdrm
EOF

echo "=== [2/4] Fetch mesa-26.2.6 and apply mapple_gpu_mali 14 patches ==="
if [ ! -d "$SRC/.git" ]; then
	git clone --depth 1 --branch mesa-26.2.6 https://gitlab.freedesktop.org/mesa/mesa.git "$SRC"
fi
if [ ! -f "$SRC/.mapple_patched" ]; then
	for p in "$REF"/mesa/patches/*.patch; do
		[ -e "$p" ] || continue
		tmp_p="/tmp/$(basename "$p")"
		tr -d '\r' < "$p" > "$tmp_p"
		if git -C "$SRC" apply --check "$tmp_p" 2>/dev/null; then
			echo "  applying $(basename "$p")"
			git -C "$SRC" apply "$tmp_p"
		elif git -C "$SRC" apply --check -R "$tmp_p" 2>/dev/null; then
			echo "  already applied $(basename "$p")"
		else
			echo "ERROR: patch $(basename "$p") failed to apply" >&2
			exit 1
		fi
	done
	touch "$SRC/.mapple_patched"
else
	echo "  patches already applied (.mapple_patched)"
fi
LOCAL_PATCH=/mnt/d/project/hakios/src/scion-kernel/tools/mapple-mali/0015-panfrost-bifrost-minmax-before-batch.patch
if [ -f "$LOCAL_PATCH" ]; then
	tr -d '\r' < "$LOCAL_PATCH" > /tmp/0015-panfrost-bifrost-minmax-before-batch.patch
	if git -C "$SRC" apply --check /tmp/0015-panfrost-bifrost-minmax-before-batch.patch 2>/dev/null; then
		echo "  applying 0015-panfrost-bifrost-minmax-before-batch.patch"
		git -C "$SRC" apply /tmp/0015-panfrost-bifrost-minmax-before-batch.patch
	elif git -C "$SRC" apply --check -R /tmp/0015-panfrost-bifrost-minmax-before-batch.patch 2>/dev/null; then
		echo "  already applied 0015-panfrost-bifrost-minmax-before-batch.patch"
	else
		echo "ERROR: patch 0015 failed to apply" >&2
		exit 1
	fi
fi

echo "=== [3/4] Build host tools (mesa_clc, vtn_bindgen2, panfrost_compile) for mesa-26.2.6 ==="
if [ ! -x "$HOST_BUILD/src/panfrost/clc/panfrost_compile" ] || [ ! -x "$HOST_BUILD/src/compiler/clc/mesa_clc" ]; then
	export PATH="/usr/lib/llvm-21/bin:$PATH"
	if [ ! -f "$HOST_BUILD/build.ninja" ]; then
		meson setup "$HOST_BUILD" "$SRC" \
			--buildtype=release \
			-Dplatforms= -Dgallium-drivers=panfrost -Dvulkan-drivers= \
			-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled \
			-Dglx=disabled -Dgbm=disabled \
			-Dllvm=enabled -Dshared-llvm=enabled \
			-Dmesa-clc=enabled -Dinstall-mesa-clc=true \
			-Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true \
			-Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled \
			-Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dtools= \
			-Dvideo-codecs= -Dgallium-va=disabled -Dperfetto=false -Dhtml-docs=disabled \
			-Dzstd=disabled -Dshader-cache=disabled
	fi
	ninja -C "$HOST_BUILD" -j"$JOBS" \
		src/compiler/clc/mesa_clc \
		src/compiler/spirv/vtn_bindgen2 \
		src/panfrost/clc/panfrost_compile
fi

echo "=== [4/4] Cross-compile Mesa 26.2.6 Gallium Panfrost for iOS 16.5 arm64 ==="
cat > "$WORK/ios-arm64.ini" <<EOF
[binaries]
c = '$HOST_BIN/xnu-clang'
cpp = '$HOST_BIN/xnu-clang++'
objc = '$HOST_BIN/xnu-clang'
ar = 'llvm-ar'
strip = '$HOST_BIN/strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-arch', 'arm64', '-isysroot', '$SDK', '-mios-version-min=16.0', '-g0', '-O2', '-D_DARWIN_C_SOURCE']
cpp_args = ['-arch', 'arm64', '-isysroot', '$SDK', '-mios-version-min=16.0', '-g0', '-O2', '-D_DARWIN_C_SOURCE']
c_link_args = ['-arch', 'arm64', '-isysroot', '$SDK', '-mios-version-min=16.0']
cpp_link_args = ['-arch', 'arm64', '-isysroot', '$SDK', '-mios-version-min=16.0']
default_library = 'static'
buildtype = 'release'

[properties]
pkg_config_libdir = ['$LIBDRM/pkgconfig']
needs_exe_wrapper = true

[host_machine]
system = 'darwin'
subsystem = 'ios'
kernel = 'xnu'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
EOF

export PATH="$HOST_BUILD/src/compiler/clc:$HOST_BUILD/src/compiler/spirv:$HOST_BUILD/src/panfrost/clc:$PATH"
if [ ! -f "$IOS_BUILD/build.ninja" ]; then
	meson setup "$IOS_BUILD" "$SRC" --cross-file "$WORK/ios-arm64.ini" \
		--buildtype=release -Ddefault_library=static -Db_ndebug=true \
		-Dplatforms= -Dgallium-drivers=panfrost -Dvulkan-drivers= \
		-Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled \
		-Dglx=disabled -Dgbm=disabled \
		-Dllvm=disabled -Ddraw-use-llvm=false \
		-Dmesa-clc=system -Dprecomp-compiler=system \
		-Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled \
		-Dlibunwind=disabled -Dlmsensors=disabled -Dbuild-tests=false -Dtools= \
		-Dvideo-codecs= -Dgallium-va=disabled -Dperfetto=false -Dhtml-docs=disabled \
		-Dzstd=disabled -Dzlib=enabled -Dshader-cache=disabled
fi

LIBS=(
	src/c11/impl/libmesa_util_c11.a
	src/util/libmesa_util.a
	src/util/libmesa_util_simd.a
	src/util/blake3/libblake3.a
	src/util/libxmlconfig.a
	src/util/libparson.a
	src/compiler/libcompiler.a
	src/compiler/nir/libnir.a
	src/compiler/spirv/libvtn.a
	src/compiler/isaspec/libisaspec.a
	src/gallium/auxiliary/libgallium.a
	src/panfrost/shared/libpanfrost_shared.a
	src/panfrost/model/libpanfrost_model_lib.a
	src/panfrost/compiler/libpanfrost_compiler.a
	src/panfrost/compiler/bifrost/libpanfrost_bifrost.a
	src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a
	src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a
	src/panfrost/compiler/midgard/libpanfrost_midgard.a
	src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a
	src/panfrost/genxml/libpanfrost_decode.a
	src/panfrost/lib/libpanfrost_lib.a
	src/panfrost/lib/kmod/libpankmod_lib.a
	src/panfrost/perf/libpanfrost_perf.a
	src/gallium/winsys/panfrost/drm/libpanfrostwinsys.a
	src/gallium/drivers/panfrost/libpanfrost.a
)
for v in 4 5 6 7 9 10 12 13 14; do
	LIBS+=("src/panfrost/genxml/libpandecode-arch-v$v.a")
	LIBS+=("src/panfrost/lib/libpan-arch-v$v.a")
	[ "$v" = 4 ] || LIBS+=("src/panfrost/lib/libpan-format-v$v.a")
	LIBS+=("src/gallium/drivers/panfrost/libpanfrost-v$v.a")
done

ninja -C "$IOS_BUILD" -j"$JOBS" "${LIBS[@]}"

printf '%s\n' "${LIBS[@]/#/$IOS_BUILD/}" > "$OUT/lib/mesa-libs.txt"

# Extract exact Mesa -D defines from pan_shader.c compile command
python3 - "$IOS_BUILD/compile_commands.json" "$SRC" "$IOS_BUILD" "$OUT/cflags.txt" <<'PY'
import json, sys
cc_path, src, build, out_path = sys.argv[1:5]
skip = {'-DBUILDING_MESA', '-DGALLIUM_PANFROST', '-DVK_ENABLE_BETA_EXTENSIONS'}
defs = ''
for c in json.load(open(cc_path)):
    if c['file'].endswith('drivers/panfrost/pan_shader.c'):
        defs = ' '.join(a for a in c['command'].split() if a.startswith('-D') and a not in skip)
        break
assert defs, 'pan_shader.c not found in compile_commands.json'
inc = [
    f'-I{src}/include',
    f'-I{src}/src',
    f'-I{build}/src',
    f'-I{src}/src/gallium/include',
    f'-I{src}/src/gallium/auxiliary',
    f'-I{build}/src/gallium/auxiliary',
    f'-I{src}/src/gallium/drivers',
    f'-I{src}/src/gallium/winsys',
    f'-I{src}/src/compiler',
    f'-I{build}/src/compiler',
    f'-I{src}/src/compiler/nir',
    f'-I{build}/src/compiler/nir',
    f'-I{src}/src/panfrost',
    f'-I{build}/src/panfrost',
    f'-I{src}/src/panfrost/compiler',
    f'-I{build}/src/panfrost/compiler',
    f'-I{src}/src/panfrost/compiler/bifrost',
    f'-I{build}/src/panfrost/compiler/bifrost',
    f'-I{src}/src/panfrost/lib',
    f'-I{build}/src/panfrost/lib',
    f'-I{src}/src/panfrost/shared',
    f'-I{src}/src/panfrost/model',
    f'-I{src}/src/panfrost/genxml',
    f'-I{build}/src/panfrost/genxml',
]
open(out_path, 'w').write(defs + '\n' + '\n'.join(inc) + '\n')
print(f'Wrote {out_path} ({len(inc)} includes)')
PY

echo "=== Mesa 26.2.6 Gallium Panfrost iOS build COMPLETE ==="
ls -lh "$IOS_BUILD/src/gallium/drivers/panfrost/libpanfrost.a" "$IOS_BUILD/src/compiler/nir/libnir.a"
