#!/bin/bash
# Pack gl1084: Route B (Native Metal via open-mapple/mapple_gpu_mali + Mesa 26.2.6 Gallium Panfrost + vgpu_hakios)
# Zero Vulkan, zero metal2vulkan, zero libLLVM, zero kernel changes (reuses gl1077 kernel + fb_zc=1).
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
SRC=$ROOT/src/scion-kernel
OUT=$BUILD/xnu-deps/build/mapple-mali/out/ios
SCRIPTS=$SRC/scripts

echo "=== Step 0: rebuild HakiosMetal native bundle ==="
sed -i 's/\r$//' "$SRC/tools/mapple-mali/mk-mapple-metal.sh"
bash "$SRC/tools/mapple-mali/mk-mapple-metal.sh"

[ -f "$OUT/HakiosMetal" ] || { echo "pack-gl1084.sh: missing $OUT/HakiosMetal" >&2; exit 1; }

echo "=== Step 0.5: inspect Mach-O dylib dependencies ==="
llvm-objdump --macho --dylibs-used "$OUT/HakiosMetal"

echo "=== Step 1: repack gl1083-base -> gl1084-base (install native HakiosMetal, zero unused Route A libs) ==="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
: > "$TMP/empty"

ALLOW_RAMDISK_GROW=1 bash "$SCRIPTS/repack-ramdisk-file.sh" \
	/lib/HakiosMetal.bundle/HakiosMetal "$OUT/HakiosMetal" \
	boot-beyond1lte-batt-c8-gpu-gl1084-base \
	"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1083-base.tar" \
	/lib/HakiosMetal.bundle/HakiosMetalVK.dylib "$TMP/empty" \
	/lib/libmetal2vulkan.dylib "$TMP/empty" \
	/lib/libvulkan_panfrost.dylib "$TMP/empty"

echo "=== Step 2: reuse gl1083 cmdline (fb_zc=1, metal=4, camtl=1) & gl1077 kernel -> gl1084 ==="
CMDLINE_1084=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1083.tar" "$TMP/gl1083-kernel" <<'PY'
import struct, sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
blob = d[0x800:0x800 + ks]
pos = 176 + 0x200000 + 8
cmd = None
while True:
    name = blob[pos:pos + 16].split(b'\0')[0]
    if not name:
        break
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    if name == b'kernel':
        open(sys.argv[2], 'wb').write(blob[pos + 24:pos + 24 + size])
    elif name == b'cmdline':
        cmd = blob[pos + 24:pos + 24 + size].rstrip(b'\0').decode()
    pos += 24 + ((size + 15) & ~15)
assert cmd is not None
print(cmd)
PY
)

CMDLINE_OVERRIDE="$CMDLINE_1084" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1084-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1083-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1084 \
		2>&1 | tee "$ROOT/logs/build-gl1084.log"

echo "=== Step 3: verify gl1084 ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1084.tar" "$BUILD/tools/apfs" \
	"$OUT/HakiosMetal" <<'PY'
import hashlib, os, struct, sys, tarfile
tar_path, apfs_dir, local_bin = sys.argv[1:4]
sys.path.insert(0, apfs_dir)
import apfs

tar_sha = hashlib.sha256(open(tar_path, 'rb').read()).hexdigest()
print(f'IMAGE: {tar_path} ({os.path.getsize(tar_path)} bytes) sha256={tar_sha}')
with tarfile.open(tar_path) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
print(f'boot.img kernel_size={ks} ({ks/1048576:.2f} MiB <= 64 MiB)')
assert ks <= 64 * 1024 * 1024
blob = d[0x800:0x800 + ks]
pos = 176 + 0x200000 + 8
entries = {}
while True:
    name = blob[pos:pos + 16].split(b'\0')[0]
    if not name:
        break
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    entries[name.decode()] = blob[pos + 24:pos + 24 + size]
    pos += 24 + ((size + 15) & ~15)
cmd = entries['cmdline']
cmd_s = cmd.rstrip(b'\0').decode()
assert len(cmd) <= 528 and cmd_s.count('cp=6') == 1 and 'gl=0' in cmd_s and 'metal=4' in cmd_s and 'fb_zc=1' in cmd_s
print(f'cmdline ({len(cmd)}B): {cmd_s}')
print(f'kernel sha256={hashlib.sha256(entries["kernel"]).hexdigest()}')
open('/tmp/verify_rd_1084.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1084.bin')
v = apfs.pick_volume(c, None)
assert v.lookup('/sbin/launchd') and v.lookup('/flash') and v.lookup('/redwood') and v.lookup('/tmp')
got = hashlib.sha256(v.inode(v.lookup('/lib/HakiosMetal.bundle/HakiosMetal')[0]).contents()).hexdigest()
want = hashlib.sha256(open(local_bin, 'rb').read()).hexdigest()
assert got == want, (got, want)
print(f'OK /lib/HakiosMetal.bundle/HakiosMetal sha256={got}')
print('=== ALL GL1084 CHECKS PASSED ===')
PY
