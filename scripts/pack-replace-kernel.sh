#!/bin/bash
# pack-replace-kernel.sh <内核文件> <镜像版本名> [基底 tar]
#
# 以 gl587 的 boot.img 为基底，只替换 XNUP payload 里的 kernel 条目，
# 其余字节（BootShim、UEFI FD、loader.efi、ramdisk、cmdline、kernel.ver、DTB、image_size）全部保持
# gl587 原样。kernel 变大时重排 payload 内的条目并更新 boot shim 的 image_size。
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
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${ROOT:-/mnt/d/project/hakios}
BUILD=${BUILD:-/root/hakios-build/scion-kernel}

# 基底镜像：第三个参数 > BASE 环境变量（build.sh 传入）> dist/base-image.txt。
# 不再默认 gl587：它的 ramdisk 是旧 root.apfs（gnssd 无 -n sysctl 启动参数），会把后续版本打回不能搜星。
BASE=${3:-${BASE:-}}
if [ -z "$BASE" ] && [ -s "$ROOT/dist/base-image.txt" ]; then
	BASE="$ROOT/dist/$(head -n 1 "$ROOT/dist/base-image.txt" | tr -d '\r\n')"
fi
[ -n "$BASE" ] || { echo "没有基底镜像：在 $ROOT/dist/base-image.txt 写入当前基底镜像文件名，或用第三个参数/BASE= 指定" >&2; exit 1; }
echo "基底镜像：$BASE"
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
MAGIC = 0x50554E58
pos = SHIM + FD
magic, psize = struct.unpack('<II', blob[pos:pos + 8])
if magic != MAGIC:
    sys.exit('基底 payload 不是 XNUP（magic %08x）' % magic)

entries = []
p = pos + 8
while True:
    name = bytes(blob[p:p + 16]).split(b'\0')[0]
    if not name:
        break
    size = struct.unpack('<I', blob[p + 16:p + 20])[0]
    entries.append((name, bytes(blob[p + 24:p + 24 + size])))
    p += 24 + ((size + 15) & ~15)

new = open(kernel, 'rb').read()
found = False
rebuilt = []
shub = __import__('os').environ.get('SHUB', '').strip()
extra_cmd = __import__('os').environ.get('EXTRA_CMDLINE', '').strip()
override_cmd = __import__('os').environ.get('CMDLINE_OVERRIDE', '').strip()
loader_path = __import__('os').environ.get('LOADER', '').strip()
new_loader = open(loader_path, 'rb').read() if loader_path else None
for name, data in entries:
    if name == b'kernel':
        data = new
        found = True
    if name == b'loader.efi' and new_loader is not None:
        if len(new_loader) != len(data):
            sys.exit('新 loader.efi %d 字节，与基底条目 %d 字节不同：偏移会移动，拒绝打包' % (len(new_loader), len(data)))
        data = new_loader
        print('loader.efi: 替换为 %s（%d 字节，与原条目等长）' % (loader_path, len(data)))
    if name == b'cmdline' and override_cmd:
        orig_len = len(data)
        if len(override_cmd) > 527:
            sys.exit('CMDLINE_OVERRIDE exceeds 527 characters (607 boot line less the loader prefix): %d' % len(override_cmd))
        data = override_cmd.encode('ascii') + b'\0'
        print('cmdline: override (%d chars)' % len(override_cmd))
    elif name == b'cmdline':
        orig_len = len(data)
        if b'autounlock=' in data:
            toks = [t for t in data.rstrip(b'\0').decode('ascii').split() if not t.startswith('autounlock=')]
            data = ' '.join(toks).encode('ascii') + b'\0'
            print('cmdline: 去掉 autounlock=（不再开机自动解锁）')
        # gl1043: 去掉冗余/默认项 ax_rt=0/ax_rm=0；
        # gl1484: 恢复 torch=3（loader 依赖 cmdline 里的 torch=3 往设备树注入 /product/camera flash 属性，
        #         缺失会导致锁屏界面与控制中心的手电筒按钮全部消失）。
        drop = {b'ax_rt=0', b'ax_rm=0'}
        toks = data.rstrip(b'\0').split()
        kept = [t for t in toks if t not in drop]
        if not any(t.startswith(b'torch=') for t in kept):
            kept.append(b'torch=3')
            print('cmdline: 补回 torch=3（恢复锁屏与控制中心手电筒）')
        if kept != toks:
            s = b' '.join(kept)
            if len(s) > 527:
                sys.exit('cmdline exceeds 527 characters after updating tokens: %d' % len(s))
            data = s + b'\0'
        # gl1046: keep metal=1 in the cmdline; the window server is the only daemon
        # shown NativeMetal, through HakiosMetal.clients beside the bundle (backboardd
        # and metal_test), so every other process keeps its previous renderer.
        if shub:
            # 运行时的 boot-arg：payload 的 cmdline 条目（loader 读它）
            data = data.rstrip(b'\0') + b' shub=' + shub.encode() + b'\0'
            print('cmdline: + shub=%s' % shub)
        if b'backlight=' not in data:
            # iOS 原生 CoreBrightness 背光（AppleARMBacklight）与原生自动亮度。
            # 注意：loader 会在 payload cmdline 前加 ~80 字符（debug/rd/hakios_kver），
            # boot_args.CommandLine 共 608 字节，payload cmdline 必须 <= 527 字符，否则尾部会被截掉。
            # 用 backlight=2 替换原来的 brightness_bridge=1（SpringBoard 桥接已由原生背光取代）。
            toks = data.rstrip(b'\0').decode('ascii').split()
            had_torch = any(t.startswith('torch=') for t in toks)
            kept = []
            replaced = False
            for t in toks:
                if t.startswith('brightness_bridge='):
                    if not replaced:
                        kept.append('backlight=2')
                        replaced = True
                    continue
                kept.append(t)
            if not replaced:
                kept.append('backlight=2')
            if not had_torch:
                kept.append('torch=3')
            s = ' '.join(kept)
            if len(s) > 527:
                sys.exit('cmdline exceeds 527 characters (607 boot line less the loader prefix): %d' % len(s))
            data = s.encode('ascii') + b'\0'
            print('cmdline: brightness_bridge=1 -> backlight=2 (%d chars)' % len(s))
        if extra_cmd:
            s = ' '.join(data.rstrip(b'\0').decode('ascii').split()) + ' ' + extra_cmd
            if len(s) > 527:
                sys.exit('cmdline exceeds 527 characters (607 boot line less the loader prefix): %d' % len(s))
            data = s.encode('ascii') + b'\0'
            print('cmdline: + %s (%d chars)' % (extra_cmd, len(s)))
        # Keep the payload entry at 528 bytes (527 chars + NUL, within 608-byte boot_args limit).
        target_len = max(orig_len, 528)
        if len(data) < target_len:
            data = data + b'\0' * (target_len - len(data))
        elif len(data) > target_len:
            sys.exit('cmdline entry grew beyond %d bytes: %d' % (target_len, len(data)))
    rebuilt.append((name, data))
if not found:
    sys.exit('基底 payload 里没有 kernel 条目')

body = b''.join(struct.pack('<16sII', name, len(data), 0) + data + b'\0' * (-len(data) % 16)
                for name, data in rebuilt) + b'\0' * 24
payload = struct.pack('<II', MAGIC, len(body)) + body
blob = bytearray(bytes(blob[:SHIM + FD]) + payload)
blob += b'\0' * (-len(blob) % 16)
# the shim's arm64 header, image_size: the whole, rounded to 64 KiB (mkxnuimg.py writes it the same way)
struct.pack_into('<Q', blob, 16, (len(blob) + 0xFFFF) & ~0xFFFF)

open(out, 'wb').write(blob)
print('基底 kernel 条目：%d 字节；新内核：%d 字节；payload 条目重排后 kernel 段：%d 字节' %
      (ks, len(new), len(blob)))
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
