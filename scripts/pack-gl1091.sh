#!/bin/bash
# Pack gl1091: Switch back to local AIR + native Metal (gl1077 base) + panfrost-ssbo-readonly.patch + fb_zc=1
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
SRC=$ROOT/src/scion-kernel
SCRIPTS=$SRC/scripts

echo "=== Step 0: sync tools/mesa to WSL build tree & rebuild libhakiosair.dylib (AIR=1) ==="
mkdir -p "$BUILD/tools/mesa"
cp -f "$SRC/tools/mesa/"*.patch "$BUILD/tools/mesa/"
cp -rf "$SRC/tools/mesa/air" "$BUILD/tools/mesa/"
cp -rf "$SRC/tools/mesa/hakios-drm" "$BUILD/tools/mesa/"
cp -f "$SRC/tools/mk-mesa.sh" "$BUILD/tools/mk-mesa.sh"
sed -i 's/\r$//' "$BUILD/tools/mk-mesa.sh" "$BUILD/tools/mesa/"*.patch

AIR=1 DRIVERS=softpipe,freedreno,panfrost bash "$BUILD/tools/mk-mesa.sh" \
	2>&1 | tee "$ROOT/logs/build-gl1091-air-mesa.log"

AIR_DYLIB="$BUILD/xnu-deps/build/mesa/out/libhakiosair.dylib"
[ -f "$AIR_DYLIB" ] || { echo "pack-gl1091.sh: missing $AIR_DYLIB" >&2; exit 1; }
ls -lh "$AIR_DYLIB"
sha256sum "$AIR_DYLIB"

echo "=== Step 1: repack gl1077-base -> gl1091-base (replace /lib/libhakiosair.dylib) ==="
ALLOW_RAMDISK_GROW=1 bash "$SCRIPTS/repack-ramdisk-file.sh" \
	/lib/libhakiosair.dylib "$AIR_DYLIB" \
	boot-beyond1lte-batt-c8-gpu-gl1091-base \
	"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1077-base.tar"

echo "=== Step 2: reuse gl1077 kernel, enable fb_zc=1 in cmdline -> gl1091 ==="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

CMDLINE_1091=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1077.tar" "$TMP/gl1077-kernel" <<'PY'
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
# Replace metal_profile=1 with fb_zc=1 to stay well within 527 chars while enabling zero-copy scan-out pool
cmd = cmd.replace('metal_profile=1', 'fb_zc=1')
assert 'metal=1' in cmd and 'camtl=1' in cmd and 'fb_zc=1' in cmd and cmd.count('cp=6') == 1 and len(cmd) <= 527
print(cmd)
PY
)

CMDLINE_OVERRIDE="$CMDLINE_1091" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1091-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1077-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1091 \
		2>&1 | tee "$ROOT/logs/build-gl1091.log"

echo "=== Step 3: verify gl1091 ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1091.tar" "$BUILD/tools/apfs" \
	"$AIR_DYLIB" <<'PY'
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
assert len(cmd) <= 528 and cmd_s.count('cp=6') == 1 and 'gl=0' in cmd_s and 'metal=1' in cmd_s and 'camtl=1' in cmd_s and 'fb_zc=1' in cmd_s
print(f'cmdline ({len(cmd)}B): {cmd_s}')
print(f'kernel sha256={hashlib.sha256(entries["kernel"]).hexdigest()}')
open('/tmp/verify_rd_1091.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1091.bin')
v = apfs.pick_volume(c, None)
assert v.lookup('/sbin/launchd') and v.lookup('/flash') and v.lookup('/redwood') and v.lookup('/tmp')
got = hashlib.sha256(v.inode(v.lookup('/lib/libhakiosair.dylib')[0]).contents()).hexdigest()
want = hashlib.sha256(open(local_bin, 'rb').read()).hexdigest()
assert got == want, (got, want)
print(f'OK /lib/libhakiosair.dylib sha256={got}')
print('=== ALL GL1091 CHECKS PASSED ===')
PY
