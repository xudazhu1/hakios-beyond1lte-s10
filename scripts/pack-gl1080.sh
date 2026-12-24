#!/bin/bash
# Pack gl1080: Mesa 26.3.1 PanVK (Bifrost v7) + MaliMetal-aligned metal2vulkan@46e7cc96 + MaliMetal frontend
set -euo pipefail

ROOT=/mnt/d/project/hakios
BUILD=/root/hakios-build/scion-kernel
SRC=$ROOT/src/scion-kernel
M2V=$BUILD/xnu-deps/build/m2v-mm/out
SCRIPTS=$SRC/scripts

echo "=== Step 0: sync sources and build libmetal2vulkan.dylib (46e7cc96) + HakiosMetalVK.dylib ==="
rm -rf "$BUILD/tools/m2v-mm" "$BUILD/userland/src/metalvk26"
cp -r "$SRC/tools/m2v-mm" "$BUILD/tools/m2v-mm"
cp -r "$SRC/userland/src/metalvk26" "$BUILD/userland/src/metalvk26"
cp "$SRC/tools/mk-m2v-mm.sh" "$SRC/tools/mk-metalvk26.sh" "$BUILD/tools/"
sed -i 's/\r$//' "$BUILD/tools/mk-m2v-mm.sh" "$BUILD/tools/mk-metalvk26.sh" "$BUILD/tools/m2v-mm/patches/"*.patch
chmod +x "$BUILD/tools/mk-m2v-mm.sh" "$BUILD/tools/mk-metalvk26.sh"

export CARGO_HOME="$BUILD/xnu-deps/rust/cargo"
export RUSTC="$(ls -d "$BUILD/xnu-deps/rust/rustup/toolchains/"* | head -n 1)/bin/rustc"
HOST_CARGO=$(ls /root/.rustup/toolchains/*/bin/cargo | head -n 1)
mkdir -p "$BUILD/xnu-deps/build/m2v-mm/bridge"
cp -r "$BUILD/tools/m2v-mm/bridge/"* "$BUILD/xnu-deps/build/m2v-mm/bridge/"
if [ ! -f "$BUILD/xnu-deps/build/m2v-mm/bridge/Cargo.lock" ]; then
	"$HOST_CARGO" fetch --manifest-path "$BUILD/xnu-deps/build/m2v-mm/bridge/Cargo.toml" --target aarch64-apple-ios
else
	"$HOST_CARGO" fetch --manifest-path "$BUILD/xnu-deps/build/m2v-mm/bridge/Cargo.toml" --target aarch64-apple-ios >/dev/null 2>&1 || true
fi
cp "$BUILD/xnu-deps/build/m2v-mm/bridge/Cargo.lock" "$BUILD/tools/m2v-mm/bridge/Cargo.lock"

bash "$BUILD/tools/mk-m2v-mm.sh"
bash "$BUILD/tools/mk-metalvk26.sh"

for f in "$M2V/HakiosMetal" "$M2V/HakiosMetalVK.dylib" "$M2V/libmetal2vulkan.dylib"; do
	[ -f "$f" ] || { echo "pack-gl1080.sh: missing $f" >&2; exit 1; }
done

echo "=== Step 1: repack gl1079-base -> gl1080-base (replace libmetal2vulkan.dylib & HakiosMetalVK.dylib & HakiosMetal) ==="
ALLOW_RAMDISK_GROW=1 bash "$SCRIPTS/repack-ramdisk-file.sh" \
	/lib/libmetal2vulkan.dylib "$M2V/libmetal2vulkan.dylib" \
	boot-beyond1lte-batt-c8-gpu-gl1080-base \
	"$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1079-base.tar" \
	/lib/HakiosMetal.bundle/HakiosMetalVK.dylib "$M2V/HakiosMetalVK.dylib" \
	/lib/HakiosMetal.bundle/HakiosMetal "$M2V/HakiosMetal"

echo "=== Step 2: reuse gl1079 cmdline & gl1077 kernel -> gl1080 ==="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

CMDLINE_1080=$(python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1079.tar" "$TMP/gl1079-kernel" <<'PY'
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

CMDLINE_OVERRIDE="$CMDLINE_1080" \
	BASE="$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1080-base.tar" \
	bash "$SCRIPTS/pack-replace-kernel.sh" \
		"$TMP/gl1079-kernel" \
		boot-beyond1lte-batt-c8-gpu-gl1080 \
		2>&1 | tee "$ROOT/logs/build-gl1080.log"

echo "=== Step 3: verify gl1080 ==="
python3 - "$ROOT/dist/boot-beyond1lte-batt-c8-gpu-gl1080.tar" "$BUILD/tools/apfs" \
	"$M2V/libmetal2vulkan.dylib" "$M2V/HakiosMetalVK.dylib" "$M2V/HakiosMetal" <<'PY'
import hashlib, os, struct, sys, tarfile
tar_path, apfs_dir = sys.argv[1:3]
checks = {
    '/lib/libmetal2vulkan.dylib': sys.argv[3],
    '/lib/HakiosMetal.bundle/HakiosMetalVK.dylib': sys.argv[4],
    '/lib/HakiosMetal.bundle/HakiosMetal': sys.argv[5],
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
assert len(cmd) == 528 and cmd_s.count('cp=6') == 1 and 'gl=0' in cmd_s and 'metal=4' in cmd_s
open('/tmp/verify_rd_1080.bin', 'wb').write(entries['ramdisk'])
c = apfs.Container('/tmp/verify_rd_1080.bin')
v = apfs.pick_volume(c, None)
assert v.lookup('/sbin/launchd') and v.lookup('/flash') and v.lookup('/redwood') and v.lookup('/tmp')
for rel, local in checks.items():
    got = hashlib.sha256(v.inode(v.lookup(rel)[0]).contents()).hexdigest()
    want = hashlib.sha256(open(local, 'rb').read()).hexdigest()
    assert got == want, (rel, got, want)
    print(f'  OK {rel} ({len(v.inode(v.lookup(rel)[0]).contents())} B) sha256={got[:16]}...')
print('VERIFY gl1080 ALL PASS')
PY
