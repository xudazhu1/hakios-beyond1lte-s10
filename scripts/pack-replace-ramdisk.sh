#!/bin/bash
# pack-replace-ramdisk.sh <root.apfs> <镜像版本名> [基底 tar]
#
# 以现有 boot tar（默认 gl735）为基底，只替换 XNUP payload 里的 ramdisk 条目（root.apfs，挂在 /redwood），
# 其余字节（loader.efi、kernel、cmdline、kernel.ver、全部偏移）保持原样。新 ramdisk 不足原大小时补零；
# 变大就拒绝，因为后面的偏移会移动（和 pack-replace-kernel.sh 的约束一样）。
#
# 用法：
#   scripts/pack-replace-ramdisk.sh /root/hakios-build/scion-kernel/userland/root.apfs \
#       boot-beyond1lte-batt-c8-gpu-gl736
set -euo pipefail

RD=${1:?需要 root.apfs}
IMAGE=${2:?需要镜像版本名，例如 boot-beyond1lte-batt-c8-gpu-gl736}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${ROOT:-/mnt/d/project/hakios}
BUILD=${BUILD:-/root/hakios-build/scion-kernel}

# 基底镜像：第三个参数 > BASE 环境变量 > dist/base-image.txt（不再默认 gl735）。
BASE=${3:-${BASE:-}}
if [ -z "$BASE" ] && [ -s "$ROOT/dist/base-image.txt" ]; then
	BASE="$ROOT/dist/$(head -n 1 "$ROOT/dist/base-image.txt" | tr -d '\r\n')"
fi
[ -n "$BASE" ] || { echo "没有基底镜像：在 $ROOT/dist/base-image.txt 写入当前基底镜像文件名，或用第三个参数/BASE= 指定" >&2; exit 1; }
[ -f "$RD" ] || { echo "找不到 root.apfs：$RD" >&2; exit 1; }
[ -f "$BASE" ] || { echo "找不到基底镜像：$BASE" >&2; exit 1; }
echo "基底镜像：$BASE"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

tar -xOf "$BASE" boot.img > "$TMP/base.img"

python3 - "$TMP/base.img" "$RD" "$TMP/blob.bin" <<'PY'
import struct, sys

base, rd, out = sys.argv[1:4]
d = open(base, 'rb').read()
ks = struct.unpack('<I', d[8:12])[0]
blob = bytearray(d[0x800:0x800 + ks])

SHIM, FD = 176, 0x200000
pos = SHIM + FD + 8
found = None
while True:
    name = bytes(blob[pos:pos + 16]).split(b'\0')[0]
    if not name:
        break
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    data_off = pos + 24
    if name == b'ramdisk':
        found = (data_off, size)
    pos = data_off + ((size + 15) & ~15)

if found is None:
    sys.exit('基底 payload 里没有 ramdisk 条目')
off, size = found
new = open(rd, 'rb').read()
if len(new) > size:
    sys.exit('新 root.apfs %d 字节，比基底 ramdisk 条目（%d 字节）大，偏移会移动，拒绝打包' % (len(new), size))
blob[off:off + len(new)] = new
blob[off + len(new):off + size] = b'\0' * (size - len(new))

open(out, 'wb').write(blob)
print('基底 ramdisk 条目：%d 字节；新 root.apfs：%d 字节，补零 %d 字节' % (size, len(new), size - len(new)))
PY

cd "$BUILD"
mkdir -p out
python3 "$HERE/../tools/mu-silicium/Scripts/mkbootimg.py" --header_version 1 \
	--kernel "$TMP/blob.bin" --ramdisk "$HERE/../tools/mu-silicium/ramdisk" \
	-o "out/$IMAGE.img"
rm -rf out/odin && mkdir out/odin
cp "out/$IMAGE.img" out/odin/boot.img
tar -C out/odin -cf "out/$IMAGE.tar" boot.img
cp -f "out/$IMAGE.tar" "$ROOT/dist/$IMAGE.tar"
# 新镜像带着最新的 root.apfs：设为后续 build.sh 的默认基底。
printf '%s\n' "$IMAGE.tar" > "$ROOT/dist/base-image.txt"
echo "已把基底镜像更新为：$IMAGE.tar（$ROOT/dist/base-image.txt）"

sha256sum "$ROOT/dist/$IMAGE.tar"
python3 "$HERE/../tools/bootimg.py" "out/$IMAGE.img" | sed -n '1,16p'
