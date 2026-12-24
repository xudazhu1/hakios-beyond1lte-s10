#!/bin/bash
# Pack gl1079: fix MESA_VK_VERSION_OVERRIDE 1.2 -> 1.3 for metal2vulkan runtime v2 floo
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
M2V=$BUILD/xnu-deps/build/m2v-v2/out
SCRIPTS=$ROOT/src/scion-kernel/scripts

# Rebuild HakiosMetalVK.dylib with updated HakiosMetalVKOpen.mm
cp "$ROOT/src/scion-kernel/userland/src/metalvk26/HakiosMetalVKOpen.mm" "$BUILD/userland/src/metalvk26/HakiosMetalVKOpen.mm"
bash "$BUILD/tools/mk-metalvk26.sh"

echo "=== Step 1: repack gl1078-base -> gl1079-base (replace HakiosMetalVK.dylib only) ==="
bash "$SCRIPTS/repack-ramdisk-file.sh" \
	/lib/HakiosMetal.bundle/HakiosMetalVK.dylib "$M2V/HakiosMetalVK.dylib" \
	boot-beyond1lte-batt-c8-gpu-gl1079-base \
	"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1078-base.tar"

echo "=== Step 2: reuse gl1078 cmdline & gl1077 kernel -> gl1079 ==="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

CMDLINE_1079=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1078.tar" "$TMP/gl1078-kernel" <<'PY'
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

CMDLINE_OVERRIDE="$CMDLINE_1079" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1079-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1078-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1079 \
		2>&1 | tee "$ROOT/logs/build-gl1079.log"

echo "=== Step 3: verify gl1079 ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1079.tar" "$BUILD/tools/apfs" "$M2V/HakiosMetalVK.dylib" <<'PY'
import hashlib, os, struct, sys, tarfile
tar_path, apfs_dir, vk_dylib = sys.argv[1:4]
sys.path.insert(0, apfs_dir)
import apfs

tar_sha = hashlib.sha256(open(tar_path, 'rb').read()).hexdigest()
print(f'IMAGE: {tar_path} ({os.path.getsize(tar_path)} bytes) sha256={tar_sha}')
with tarfile.open(tar_path) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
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
assert len(cmd) == 528 and cmd_s.count('cp=6') == 1 and 'gl=0' in cmd_s and 'metal=4' in cmd_s
open('/tmp/verify_rd_1079.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1079.bin')
v = apfs.pick_volume(c, None)
assert v.lookup('/sbin/launchd') and v.lookup('/flash') and v.lookup('/redwood') and v.lookup('/tmp')
got = hashlib.sha256(v.inode(v.lookup('/lib/HakiosMetal.bundle/HakiosMetalVK.dylib')[0]).contents()).hexdigest()
want = hashlib.sha256(open(vk_dylib, 'rb').read()).hexdigest()
assert got == want, (got, want)
assert b'1.3' in v.inode(v.lookup('/lib/HakiosMetal.bundle/HakiosMetalVK.dylib')[0]).contents()
print(f'OK HakiosMetalVK.dylib sha256={got}')
print('VERIFY gl1079 ALL PASS')
PY
