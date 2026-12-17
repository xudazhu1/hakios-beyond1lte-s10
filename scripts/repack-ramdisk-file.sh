#!/bin/bash
# repack-ramdisk-file.sh <容器内路径，如 lib/libhakios.sb.dylib> <本地新文件> <新基底版本名> [原基底 tar]
#
# 从已验证可开机的基底 tar 的 XNUP ramdisk 无损提取全部文件/目录/软链，
# 仅替换指定的单个文件，再按与原 ramdisk 相同的块数重封并逐条目 SHA-256 校验，
# 最后调用 pack-replace-ramdisk.sh 生成新基底镜像并更新 dist/base-image.txt。
set -euo pipefail

REL=${1:?需要容器内相对路径，如 lib/libhakios.sb.dylib}
NEW_FILE=${2:?需要替换用的本地文件路径}
IMAGE=${3:?需要新基底镜像名，如 boot-beyond1lte-batt-c8-gpu-gl781-base}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${ROOT:-/mnt/d/project/hakios}
BUILD=${BUILD:-/root/hakios-build/scion-kernel}

BASE=${4:-${BASE:-}}
if [ -z "$BASE" ] && [ -s "$ROOT/dist/base-image.txt" ]; then
	BASE="$ROOT/dist/$(head -n 1 "$ROOT/dist/base-image.txt" | tr -d '\r\n')"
fi
[ -f "$BASE" ] || { echo "找不到基底镜像：$BASE" >&2; exit 1; }
[ -f "$NEW_FILE" ] || { echo "找不到新文件：$NEW_FILE" >&2; exit 1; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

python3 - "$BASE" "$TMP/orig_rd.bin" "$TMP/extracted" "$REL" "$NEW_FILE" "$TMP/new_rd.apfs" "$BUILD/tools/apfs" <<'PY'
import hashlib, os, shutil, struct, subprocess, sys, tarfile

base_tar, orig_rd, out_dir, rel_path, new_file, new_rd, apfs_dir = sys.argv[1:8]
rel_path = rel_path.lstrip('/')
sys.path.insert(0, apfs_dir)
import apfs

with tarfile.open(base_tar) as t:
    d = t.extractfile('boot.img').read()
ks = struct.unpack('<I', d[8:12])[0]
blob = d[0x800:0x800 + ks]
pos = 176 + 0x200000 + 8
rd_data = None
while True:
    name = blob[pos:pos + 16].split(b'\0')[0]
    if not name:
        break
    size = struct.unpack('<I', blob[pos + 16:pos + 20])[0]
    if name == b'ramdisk':
        rd_data = blob[pos + 24:pos + 24 + size]
        break
    pos += 24 + ((size + 15) & ~15)
if rd_data is None:
    sys.exit('基底镜像中没有 ramdisk 条目')
open(orig_rd, 'wb').write(rd_data)
max_bytes = len(rd_data)

def snap(path):
    c = apfs.Container(path)
    v = apfs.pick_volume(c, None)
    hit = v.lookup('/')
    out = {}
    for p, name, fid, dt in apfs.walk(v, hit[0], ''):
        ino = v.inode(fid)
        if dt == 8:
            out[p] = ('F', ino.mode & 0o7777, hashlib.sha256(ino.contents()).hexdigest())
        elif dt == 10:
            out[p] = ('L', ino.symlink_target_bytes().decode())
        elif dt == 4:
            out[p] = ('D', ino.mode & 0o7777)
    c.close()
    return out

os.makedirs(out_dir, exist_ok=True)
c = apfs.Container(orig_rd)
v = apfs.pick_volume(c, None)
hit = v.lookup('/')
dirs_meta = []
for p, name, fid, dt in apfs.walk(v, hit[0], ''):
    rel = p.lstrip('/')
    dst = os.path.join(out_dir, rel)
    ino = v.inode(fid)
    if dt == 4:
        os.makedirs(dst, exist_ok=True)
        dirs_meta.append((dst, ino.mode & 0o7777, ino.owner, ino.group))
    elif dt == 10:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.symlink(ino.symlink_target_bytes().decode('utf-8'), dst)
        os.lchown(dst, ino.owner, ino.group)
    elif dt == 8:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        open(dst, 'wb').write(ino.contents())
        os.chmod(dst, ino.mode & 0o7777)
        os.chown(dst, ino.owner, ino.group)
for dst, mode, uid, gid in reversed(dirs_meta):
    os.chmod(dst, mode)
    os.chown(dst, uid, gid)
c.close()

target_dst = os.path.join(out_dir, rel_path)
if not os.path.exists(target_dst):
    sys.exit(f'原 ramdisk 中不存在 /{rel_path}')
st = os.stat(target_dst)
shutil.copyfile(new_file, target_dst)
os.chmod(target_dst, st.st_mode & 0o7777)
os.chown(target_dst, st.st_uid, st.st_gid)

# 尝试从 256 递减 slack，保证新 APFS <= 原 ramdisk 大小
mkapfs = os.path.join(apfs_dir, 'mkapfs.py')
for slack in (256, 255, 254, 250, 240, 200, 128, 64):
    subprocess.run(['python3', mkapfs, '-z', '--plain', 'fw', '--slack', str(slack),
                    '-o', new_rd, f'redwood={out_dir}'], check=True)
    if os.path.getsize(new_rd) <= max_bytes:
        print(f'repack-ramdisk-file: slack={slack}, new={os.path.getsize(new_rd)} <= orig={max_bytes}')
        break
else:
    sys.exit(f'重封后仍超过原 ramdisk 大小 {max_bytes}')

a = snap(orig_rd)
b = snap(new_rd)
if set(a.keys()) != set(b.keys()):
    sys.exit(f'条目集合不一致：{set(a) ^ set(b)}')
diffs = [k for k in a if a[k] != b[k]]
want = '/' + rel_path
if diffs not in ([want], []):
    sys.exit(f'意外的差异条目：{diffs}')
new_h = hashlib.sha256(open(new_file, 'rb').read()).hexdigest()
if b[want][2] != new_h:
    sys.exit('目标文件 SHA-256 校验失败')
print(f'校验通过：{len(a)} 个条目中仅 {diffs} 更新，其余 {len(a)-len(diffs)} 个逐字节一致')
PY

bash "$ROOT/src/scion-kernel/scripts/pack-replace-ramdisk.sh" "$TMP/new_rd.apfs" "$IMAGE" "$BASE"
