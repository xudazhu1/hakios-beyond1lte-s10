#!/bin/bash
# Pack gl1083: gl1081 + fb_zc=1 zero-copy DPU scanout + big-core binding (cpu 6) for encode thread only
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
SRC=$ROOT/src/scion-kernel
M2V=$BUILD/xnu-deps/build/m2v-mm/out
SCRIPTS=$SRC/scripts

echo "=== Step 0: sync metalvk26 frontend and rebuild HakiosMetalVK.dylib ==="
rm -rf "$BUILD/userland/src/metalvk26"
cp -r "$SRC/userland/src/metalvk26" "$BUILD/userland/src/metalvk26"
cp "$SRC/tools/mk-metalvk26.sh" "$BUILD/tools/"
sed -i 's/\r$//' "$BUILD/tools/mk-metalvk26.sh"
chmod +x "$BUILD/tools/mk-metalvk26.sh"

bash "$BUILD/tools/mk-metalvk26.sh"

for f in "$M2V/HakiosMetal" "$M2V/HakiosMetalVK.dylib"; do
	[ -f "$f" ] || { echo "pack-gl1083.sh: missing $f" >&2; exit 1; }
done

echo "=== Step 1: repack gl1081-base -> gl1083-base (replace HakiosMetalVK.dylib) ==="
ALLOW_RAMDISK_GROW=1 bash "$SCRIPTS/repack-ramdisk-file.sh" \
	/lib/HakiosMetal.bundle/HakiosMetalVK.dylib "$M2V/HakiosMetalVK.dylib" \
	boot-beyond1lte-batt-c8-gpu-gl1083-base \
	"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1081-base.tar"

echo "=== Step 2: update cmdline (metal_profile=1 -> fb_zc=1) & reuse gl1077 kernel -> gl1083 ==="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

CMDLINE_1083=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1081.tar" "$TMP/gl1081-kernel" <<'PY'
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
assert 'metal_profile=1' in cmd
new_cmd = cmd.replace('metal_profile=1', 'fb_zc=1')
assert len(new_cmd) <= 527, len(new_cmd)
print(new_cmd)
PY
)

CMDLINE_OVERRIDE="$CMDLINE_1083" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1083-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1081-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1083 \
		2>&1 | tee "$ROOT/logs/build-gl1083.log"

echo "=== Step 3: verify gl1083 ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1083.tar" "$BUILD/tools/apfs" \
	"$M2V/HakiosMetalVK.dylib" <<'PY'
import hashlib, os, struct, sys, tarfile
tar_path, apfs_dir = sys.argv[1:3]
checks = {
    '/lib/HakiosMetal.bundle/HakiosMetalVK.dylib': sys.argv[3],
}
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
open('/tmp/verify_rd_1083.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1083.bin')
v = apfs.pick_volume(c, None)
assert v.lookup('/sbin/launchd') and v.lookup('/flash') and v.lookup('/redwood') and v.lookup('/tmp')
for rel, local in checks.items():
    got = hashlib.sha256(v.inode(v.lookup(rel)[0]).contents()).hexdigest()
    want = hashlib.sha256(open(local, 'rb').read()).hexdigest()
    assert got == want, (rel, got, want)
    print(f'OK {rel} sha256={got}')
print('=== ALL GL1083 CHECKS PASSED ===')
PY
