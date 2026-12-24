#!/bin/bash
# Pack gl1078: Route A (Mesa 26.3.1 DRM-free PanVK Bifrost v7 + UniXNU/AdrenoMetal@bfb49d4e + metal2vulkan v2)
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
PANVK=$BUILD/xnu-deps/build/panvk26/out
M2V=$BUILD/xnu-deps/build/m2v-v2/out
SCRIPTS=$ROOT/src/scion-kernel/scripts

for f in "$M2V/HakiosMetal" "$M2V/HakiosMetalVK.dylib" "$M2V/libmetal2vulkan.dylib" "$PANVK/libvulkan_panfrost.dylib" "$PANVK/vk_smoke"; do
	[ -f "$f" ] || { echo "pack-gl1078.sh: missing artifact $f" >&2; exit 1; }
done

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

printf '%s\n' '/redwood/lib/libvulkan_panfrost.dylib' > "$TMP/HakiosMetal.icd"
printf '%s\n%s\n' '# gl1078: PanVK 26.3.1 + AdrenoMetal@bfb49d4e + metal2vulkan v2' '*' > "$TMP/HakiosMetal.clients"

echo "=== Step 1: repack gl1077-base -> gl1078-base ==="
ALLOW_RAMDISK_GROW=1 DELETE_PATHS="/lib/libhakiosair.dylib" \
	bash "$SCRIPTS/repack-ramdisk-file.sh" \
		/lib/HakiosMetal.bundle/HakiosMetal "$M2V/HakiosMetal" \
		boot-beyond1lte-batt-c8-gpu-gl1078-base \
		"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1077-base.tar" \
		/lib/HakiosMetal.bundle/HakiosMetalVK.dylib "$M2V/HakiosMetalVK.dylib" \
		/lib/libmetal2vulkan.dylib "$M2V/libmetal2vulkan.dylib" \
		/lib/libvulkan_panfrost.dylib "$PANVK/libvulkan_panfrost.dylib" \
		/lib/HakiosMetal.icd "$TMP/HakiosMetal.icd" \
		/extensions/HakiosMetal.icd "$TMP/HakiosMetal.icd" \
		/lib/HakiosMetal.clients "$TMP/HakiosMetal.clients" \
		/extensions/HakiosMetal.clients "$TMP/HakiosMetal.clients" \
		/bin/vk_smoke "$PANVK/vk_smoke"

echo "=== Step 2: compute gl1078 cmdline from gl1077 (metal=1 -> metal=4) ==="
CMDLINE_1078=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1077.tar" <<'PY'
import struct, sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
blob = d[0x800:0x800 + ks]
pos = 176 + 0x200000 + 8
while True:
    name = blob[pos:pos + 16].split(b'\0')[0]
    if not name:
        sys.exit('no cmdline in gl1077')
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    if name == b'cmdline':
        s = blob[pos + 24:pos + 24 + size].rstrip(b'\0').decode()
        assert 'metal=1' in s and 'gl=0' in s, s
        s2 = s.replace('metal=1', 'metal=4', 1)
        assert len(s2) == len(s) and len(s2) <= 527, (len(s2), len(s))
        print(s2)
        break
    pos += 24 + ((size + 15) & ~15)
PY
)
echo "CMDLINE_1078 (${#CMDLINE_1078} chars): $CMDLINE_1078"

echo "=== Step 3: extract verified gl1077 kernel and pack gl1078 final image ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1077.tar" "$TMP/gl1077-kernel" <<'PY'
import struct, sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
blob = d[0x800:0x800 + ks]
pos = 176 + 0x200000 + 8
while True:
    name = blob[pos:pos + 16].split(b'\0')[0]
    if not name:
        sys.exit('no kernel in gl1077')
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    if name == b'kernel':
        open(sys.argv[2], 'wb').write(blob[pos + 24:pos + 24 + size])
        break
    pos += 24 + ((size + 15) & ~15)
PY
CMDLINE_OVERRIDE="$CMDLINE_1078" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1078-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1077-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1078 \
		2>&1 | tee "$ROOT/logs/build-gl1078.log"

echo "=== Step 4: verify gl1078 image ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1078.tar" "$BUILD/tools/apfs" \
	"$M2V/HakiosMetal" "$M2V/HakiosMetalVK.dylib" "$M2V/libmetal2vulkan.dylib" \
	"$PANVK/libvulkan_panfrost.dylib" "$PANVK/vk_smoke" <<'PY'
import hashlib, os, struct, sys, tarfile
tar_path, apfs_dir = sys.argv[1:3]
expected_files = {
    '/lib/HakiosMetal.bundle/HakiosMetal': sys.argv[3],
    '/lib/HakiosMetal.bundle/HakiosMetalVK.dylib': sys.argv[4],
    '/lib/libmetal2vulkan.dylib': sys.argv[5],
    '/lib/libvulkan_panfrost.dylib': sys.argv[6],
    '/bin/vk_smoke': sys.argv[7],
}
sys.path.insert(0, apfs_dir)
import apfs

tar_sha = hashlib.sha256(open(tar_path, 'rb').read()).hexdigest()
print(f'IMAGE: {tar_path} ({os.path.getsize(tar_path)} bytes) sha256={tar_sha}')
with tarfile.open(tar_path) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
print(f'boot.img kernel_size={ks} bytes ({ks/1048576:.2f} MiB, limit 64 MiB)')
assert ks <= 64 * 1024 * 1024, f'payload exceeds 64 MiB: {ks}'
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
for k, v in entries.items():
    print(f'  XNUP {k}: {len(v)} bytes sha256={hashlib.sha256(v).hexdigest()[:16]}...')
cmd = entries['cmdline']
cmd_s = cmd.rstrip(b'\0').decode()
assert len(cmd) == 528, f'cmdline len={len(cmd)}'
assert cmd_s.count('cp=6') == 1, cmd_s
assert 'gl=0' in cmd_s and 'gl=1' not in cmd_s, cmd_s
assert cmd_s.count('metal=4') == 1 and 'camtl=1' in cmd_s and 'metal_profile=1' in cmd_s, cmd_s
print('CMDLINE OK (528 bytes)')

open('/tmp/verify_rd_1078.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1078.bin')
v = apfs.pick_volume(c, None)
hit = v.lookup('/')
all_items = list(apfs.walk(v, hit[0], ''))
print(f'RAMDISK entries: {len(all_items)}')
assert v.lookup('/sbin/launchd') is not None
assert v.lookup('/flash') is not None
assert v.lookup('/redwood') is not None
assert v.lookup('/tmp') is not None
assert v.lookup('/lib/libhakiosair.dylib') is None, 'old libhakiosair.dylib still present!'
for rel, local in expected_files.items():
    h = v.lookup(rel)
    assert h is not None, f'missing {rel}'
    got = hashlib.sha256(v.inode(h[0]).contents()).hexdigest()
    want = hashlib.sha256(open(local, 'rb').read()).hexdigest()
    assert got == want, f'sha mismatch for {rel}: {got} != {want}'
    print(f'  OK {rel} ({len(v.inode(h[0]).contents())} B) sha256={got[:16]}...')
for icd in ['/lib/HakiosMetal.icd', '/extensions/HakiosMetal.icd']:
    txt = v.inode(v.lookup(icd)[0]).contents().decode().strip()
    assert txt == '/redwood/lib/libvulkan_panfrost.dylib', (icd, txt)
for cl in ['/lib/HakiosMetal.clients', '/extensions/HakiosMetal.clients']:
    txt = v.inode(v.lookup(cl)[0]).contents().decode()
    assert '\n*\n' in txt or txt.endswith('\n*'), (cl, txt)
print('VERIFY gl1078 ALL PASS')
PY
