#!/bin/bash
# Build native Metal bundle (HakiosMetal) from open-mapple/mapple_gpu_mali
# + vgpu_hakios.c + Mesa 26.2.6 Gallium Panfrost (no LLVM, no Vulkan, no metal2vulkan).
set -euo pipefail

ROOT=${ROOT:-/root/hakios-build/scion-kernel}
REF=${REF:-/mnt/d/project/hakios/refs/mapple_gpu_mali}
TOOLS=${TOOLS:-/mnt/d/project/hakios/src/scion-kernel/tools/mapple-mali}
WORK=$ROOT/xnu-deps/build/mapple-mali
OUT=$WORK/out/ios
OBJ=$OUT/obj
SDK=${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk
CC=$ROOT/xnu-deps/host/bin/xnu-clang
STRIP=$ROOT/xnu-deps/host/bin/strip
TARGET="-arch arm64 -isysroot $SDK -mios-version-min=16.0"

[ -f "$OUT/lib/mesa-libs.txt" ] || { echo "Run mk-mesa262.sh first" >&2; exit 1; }
[ -f "$OUT/cflags.txt" ] || { echo "Missing $OUT/cflags.txt" >&2; exit 1; }

rm -rf "$OBJ" "$WORK/src_mapple"
mkdir -p "$OBJ" "$WORK/src_mapple"
cp -r "$REF/driver" "$REF/vgpu" "$REF/uapi" "$REF/libdrm-xnu" "$WORK/src_mapple/"
cp "$TOOLS/vgpu_hakios.c" "$WORK/src_mapple/vgpu/vgpu_hakios.c"
cp "$TOOLS/HakiosMetalMapple.m" "$WORK/src_mapple/driver/metal/HakiosMetalMapple.m"

GPU="$WORK/src_mapple"
CF="$(tr '\n' ' ' < "$OUT/cflags.txt")"

echo "=== [1/4] Compile libdrm-xnu + vgpu + vgpu_hakios ==="
for f in "$GPU/libdrm-xnu/src/xf86drm_xnu.c" \
         "$GPU/vgpu/vgpu.c" \
         "$GPU/vgpu/vgpu_mock.c" \
         "$GPU/vgpu/vgpu_hakios.c"; do
	o="$OBJ/$(basename "${f%.c}").o"
	echo "  cc $(basename "$f")"
	"$CC" $TARGET -O2 -g0 -Wall -Wno-unused-function -Wno-four-char-constants \
		-DVGPU_DEFAULT_IOKIT=1 \
		-I"$GPU/libdrm-xnu/include" -I"$GPU/libdrm-xnu/include/libdrm" \
		-I"$GPU/vgpu" -I"$GPU/uapi" \
		-c "$f" -o "$o"
done

echo "=== [2/4] Compile vmg core + isa ==="
for f in vmg_air vmg_screen vmg_exec vmg_bounds vmg_fold; do
	echo "  cc $f.c"
	"$CC" $TARGET -std=gnu11 -O2 -g0 -DVMG_HAVE_LLVMPIPE=0 -include mach/vm_page_size.h $CF \
		-I"$GPU/driver" -I"$GPU/driver/isa" -I"$GPU/vgpu" -I"$GPU/uapi" \
		-I"$GPU/libdrm-xnu/include" -I"$GPU/libdrm-xnu/include/libdrm" \
		-c "$GPU/driver/$f.c" -o "$OBJ/$f.o"
done

for f in "$GPU"/driver/isa/*.c; do
	n="isa_$(basename "${f%.c}")"
	echo "  cc isa/$(basename "$f")"
	"$CC" $TARGET -std=gnu11 -O2 -g0 -DVMG_HAVE_LLVMPIPE=0 $CF \
		-I"$GPU/driver" -I"$GPU/driver/isa" -I"$GPU/vgpu" -I"$GPU/uapi" \
		-c "$f" -o "$OBJ/$n.o"
done

echo "  cc vmg_formats.m"
"$CC" $TARGET -fobjc-arc -O2 -g0 -DVMG_HAVE_LLVMPIPE=0 $CF \
	-I"$GPU/driver" -I"$GPU/vgpu" -I"$GPU/uapi" \
	-c "$GPU/driver/vmg_formats.m" -o "$OBJ/vmg_formats.o"

echo "=== [3/4] Compile Metal Objective-C frontend + link HakiosMetal bundle ==="
MESA_LIBS=()
while IFS= read -r l; do
	[ -n "$l" ] && MESA_LIBS+=("$l")
done < "$OUT/lib/mesa-libs.txt"

"$CC" $TARGET -fobjc-arc -O2 -g0 -bundle -Wno-deprecated-declarations \
	-DMTLBindingAccess=MTLArgumentAccess \
	-DMTLBindingAccessReadOnly=MTLArgumentAccessReadOnly \
	-I"$GPU/driver/metal" -I"$GPU/driver" -I"$GPU/vgpu" -I"$GPU/uapi" \
	"$GPU"/driver/metal/*.m "$OBJ"/*.o "${MESA_LIBS[@]}" \
	-lz -lc++ -lobjc \
	-framework Foundation -framework Metal -framework IOSurface \
	-framework IOKit -framework QuartzCore -framework CoreGraphics \
	-o "$OUT/HakiosMetal"

cp "$OUT/HakiosMetal" "$OUT/HakiosMetal.unstripped"
"$STRIP" -x "$OUT/HakiosMetal"

echo "=== [4/4] Verify HakiosMetal bundle ==="
ls -lh "$OUT/HakiosMetal"
sha256sum "$OUT/HakiosMetal"
