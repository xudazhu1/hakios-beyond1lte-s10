#!/bin/bash
# pack-replace-kernel.sh <内核文件> <镜像版本名> [基底 tar]
#
# 从 gl612 起的打包方式：以 gl587 的 boot.img 为基底，只替换 XNUP payload 里的 kernel 条目，
# 其余字节（BootShim、UEFI FD、loader.efi、ramdisk、cmdline、kernel.ver、DTB、image_size）全部保持
# gl587 原样。新 kernel 不足基底 kernel 大小时补零，保证所有偏移不变。
#
# 为什么要这样做：gl610/611 用 build-image.sh 从头打的包，和 587 逐段对比后只有 kernel 和 kernel.ver
# 不同，UFS 就报 `loader published no page`；而所有 587 原样的包都能开机。这个脚本把“除 kernel 外
# 全部与 587 一致”变成默认行为，一次只动一个变量。
#
# 用法：
#   scripts/pack-replace-kernel.sh /root/hakios/deps/scion-kernel/hakios-kernel boot-beyond1lte-batt-c8-gpu-gl613
#
# 基底默认是 /mnt/d/project/hakios/dist/boot-beyond1lte-batt-c8-gpu-gl587.tar，可用第三个参数换。
# 内核来自 WSL 里由 scripts/build.sh 同步出来的构建副本（默认 /root/hakios-build/scion-kernel）。
set -euo pipefail

K=${1:?需要内核文件}
IMAGE=${2:?需要镜像版本名，例如 boot-beyond1lte-batt-c8-gpu-gl613}
BASE=${3:-/mnt/d/project/hakios/dist/boot-beyond1lte-batt-c8-gpu-gl587.tar}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${ROOT:-/mnt/d/project/hakios}
BUILD=${BUILD:-/root/hakios-build/scion-kernel}

[ -f "$K" ] || { echo "找不到内核文件：$K" >&2; exit 1; }
[ -f "$BASE" ] || { echo "找不到基底镜像：$BASE" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

tar -xOf "$BASE" boot.img > "$TMP/base.img"

python3 - "$TMP/base.img" "$K" "$TMP/blob.bin" <<'PY'
import struct, sys

base, kernel, out = sys.argv[1:4]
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
    if name == b'kernel':
        found = (data_off, size)
    pos = data_off + ((size + 15) & ~15)

if found is None:
    sys.exit('基底 payload 里没有 kernel 条目')
off, size = found
new = open(kernel, 'rb').read()
if len(new) > size:
    sys.exit('新内核 %d 字节，比基底 kernel 条目（%d 字节）大，偏移会移动，拒绝打包' % (len(new), size))
blob[off:off + len(new)] = new
blob[off + len(new):off + size] = b'\0' * (size - len(new))

# 去掉手动限频，让 governor 自动决定（cpufreq_gov=1 保留：它就是自动调频）
limit = b'cpufreq_gov=1 cpufreq_gov_big_max=2400000 cpufreq_gov_big_unlock=1'
keep = b'cpufreq_gov=1'
if limit in blob:
    i = blob.index(limit)
    blob[i:i + len(limit)] = keep + b' ' * (len(limit) - len(keep))
    print('cmdline: 去掉手动限频，保留 cpufreq_gov=1')
else:
    print('cmdline: 没有找到手动限频参数（基底可能不同）')

open(out, 'wb').write(blob)
print('基底 kernel 条目：%d 字节；新内核：%d 字节，补零 %d 字节' % (size, len(new), size - len(new)))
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

sha256sum "$ROOT/dist/$IMAGE.tar"
python3 tools/bootimg.py "out/$IMAGE.img" | sed -n '1,16p'
