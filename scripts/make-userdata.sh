#!/bin/bash
# make-userdata.sh：生成 Odin 的 USERDATA（userdata-split4.tar）
#
# 输入：userland/system.apfs（make images 生成，见 README 的“USERDATA 怎么生成”）
# 输出：dist/userdata-split4.tar（Android sparse 镜像 + lz4；Odin 的 USERDATA 槽）
#
# split 布局：前 8 GiB 为 iOS 的 system APFS（system_apfs=ufs_userdata_system），
# 之后为 journaled HFS+ 的 /private/var（var_hfs=ufs_userdata_data）。
set -euo pipefail
ROOT=${ROOT:-/mnt/d/project/hakios}
SRC=${SRC:-$ROOT/src/scion-kernel}
HERE=$(cd "$(dirname "$0")" && pwd)
SZ=119692853248
SPLIT=$((8 * 1024 * 1024 * 1024))
SYS=${SYS:-$SRC/userland/system.apfs}
W=/root/userdata-split
D=$ROOT/udsplit4
OUT=$ROOT/dist/userdata-split4.tar

[ -f "$SYS" ] || { echo "没有系统镜像：$SYS（先 make unpack / make images）" >&2; exit 1; }
mkdir -p "$W" "$D" "$ROOT/dist"
rm -f "$W/data.raw" "$W/combined.img.ext4" "$D/userdata.img.lz4" "$OUT"
truncate -s $((SZ - SPLIT)) "$W/data.raw"
mkfs.hfsplus -U 0 -G 0 -M 0755 -v USERDATA -J -b 4096 "$W/data.raw"
python3 "$HERE/mk-sparse-split.py" "$SYS" "$W/data.raw" "$SPLIT" "$SZ" "$W/combined.img.ext4"
lz4 -B6 --content-size -9 -f "$W/combined.img.ext4" "$D/userdata.img.lz4"
lz4 -t "$D/userdata.img.lz4"
tar -C "$D" -cf "$OUT" userdata.img.lz4
ls -l "$OUT"
sha256sum "$OUT"
