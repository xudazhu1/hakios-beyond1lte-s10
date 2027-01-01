#!/bin/bash
# repack-ramdisk-file.sh <容器内路径> <本地新文件> <新基底版本名> [原基底 tar] [<容器内路径> <本地新文件> ...]
#
# 从已验证可开机的基底 tar 的 XNUP ramdisk 无损提取全部文件/目录/软链，
# 替换（或新增：容器内不存在的路径以 0755、root:root 加入）给定的一个或多个文件，
# 再按与原 ramdisk 相同的块数重封并逐条目 SHA-256 校验，
# 最后调用 pack-replace-ramdisk.sh 生成新基底镜像并更新 dist/base-image.txt。
#
# DELETE_PATHS="/fw/network ..." 环境变量：额外删除这些容器内普通文件（校验只少了它们）。
#
# 例（单文件，原用法不变）：
#   repack-ramdisk-file.sh lib/libhakios.sb.dylib obj/libhakios.sb.dylib boot-beyond1lte-batt-c8-gpu-gl781-base
# 例（多文件 + 新增文件；多文件时必须显式给出原基底 tar）：
#   repack-ramdisk-file.sh /bin/telephonyd obj/telephonyd boot-...-gl944-base dist/boot-...-gl943.tar \
#       /etc/inject.conf /tmp/inject.conf /lib/libhakios.im.dylib obj/libhakios.im.dylib
set -euo pipefail

REL=${1:?需要容器内相对路径，如 lib/libhakios.sb.dylib}
NEW_FILE=${2:?需要替换用的本地文件路径}
IMAGE=${3:?需要新基底镜像名，如 boot-beyond1lte-batt-c8-gpu-gl781-base}
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${ROOT:-/mnt/d/project/hakios}
BUILD=${BUILD:-/root/hakios-build/scion-kernel}

if [ $# -ge 4 ]; then
	BASE=$4
	shift 4
else
	BASE=
	shift 3
fi
EXTRA=()
if [ $# -gt 0 ]; then
	[ $(( $# % 2 )) -eq 0 ] || { echo "额外的 <容器内路径> <本地文件> 必须成对出现" >&2; exit 1; }
	EXTRA=("$@")
fi
if [ -z "$BASE" ] && [ -s "$ROOT/dist/base-image.txt" ]; then
	BASE="$ROOT/dist/$(head -n 1 "$ROOT/dist/base-image.txt" | tr -d '\r\n')"
fi
[ -n "$BASE" ] || { echo "没有基底镜像：在 $ROOT/dist/base-image.txt 写入当前基底镜像文件名，或用第 4 个参数/BASE= 指定" >&2; exit 1; }
[ -f "$BASE" ] || { echo "找不到基底镜像：$BASE" >&2; exit 1; }
[ -f "$NEW_FILE" ] || { echo "找不到新文件：$NEW_FILE" >&2; exit 1; }
for ((i = 1; i < ${#EXTRA[@]}; i += 2)); do
	[ -f "${EXTRA[$i]}" ] || { echo "找不到新文件：${EXTRA[$i]}" >&2; exit 1; }
done

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

python3 - "$BASE" "$TMP/orig_rd.bin" "$TMP/extracted" "$TMP/new_rd.apfs" "$BUILD/tools/apfs" \
	"$REL" "$NEW_FILE" "${EXTRA[@]}" <<'PY'
import hashlib, os, shutil, struct, subprocess, sys, tarfile

base_tar, orig_rd, out_dir, new_rd, apfs_dir = sys.argv[1:6]
rest = sys.argv[6:]
if len(rest) % 2 != 0:
    sys.exit('内部错误：文件参数不成对')
pairs = []
for i in range(0, len(rest), 2):
    rel = rest[i].lstrip('/')
    if rel == '' or rel.startswith('/') or '..' in rel.split('/'):
        sys.exit(f'非法容器内路径：{rest[i]}')
    pairs.append((rel, rest[i + 1]))
rels = [r for r, _ in pairs]
if len(set(rels)) != len(rels):
    sys.exit('同一个容器内路径给了多次')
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
# ALLOW_RAMDISK_GROW=1: 允许新 root.apfs 超过基底 ramdisk 条目大小（最多多 16 MiB）；
# pack-replace-ramdisk.sh 会重排 XNUP payload 并更新 boot shim image_size（gl956 callservicesd）。
allow_grow = os.environ.get('ALLOW_RAMDISK_GROW') == '1'
if allow_grow:
    max_bytes = len(rd_data) + 16 * 1024 * 1024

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

replaced, added, added_dirs = {}, {}, set()
for rel_path, new_file in pairs:
    target_dst = os.path.join(out_dir, rel_path)
    new_h = hashlib.sha256(open(new_file, 'rb').read()).hexdigest()
    if os.path.lexists(target_dst):
        if os.path.islink(target_dst) or not os.path.isfile(target_dst):
            sys.exit(f'/{rel_path} 不是普通文件，不能替换')
        st = os.stat(target_dst)
        shutil.copyfile(new_file, target_dst)
        os.chmod(target_dst, st.st_mode & 0o7777)
        os.chown(target_dst, st.st_uid, st.st_gid)
        replaced[rel_path] = new_h
    else:
        parts = rel_path.split('/')[:-1]
        cur = out_dir
        cur_rel = ''
        for part in parts:
            cur = os.path.join(cur, part)
            cur_rel = f'{cur_rel}/{part}' if cur_rel else part
            if not os.path.lexists(cur):
                os.mkdir(cur, 0o755)
                os.chown(cur, 0, 0)
                added_dirs.add(cur_rel)
            elif not os.path.isdir(cur):
                sys.exit(f'新增 /{rel_path} 的父路径不是目录：{cur}')
        shutil.copyfile(new_file, target_dst)
        os.chmod(target_dst, 0o755)
        os.chown(target_dst, 0, 0)
        added[rel_path] = new_h

deleted = []
for raw in os.environ.get('DELETE_PATHS', '').split():
    rel_path = raw.lstrip('/')
    if rel_path == '' or rel_path.startswith('/') or '..' in rel_path.split('/'):
        sys.exit(f'非法删除路径：{raw}')
    if rel_path in rels:
        sys.exit(f'/{rel_path} 同时给了替换和删除')
    if rel_path in deleted:
        sys.exit(f'/{rel_path} 给了两次删除')
    target_dst = os.path.join(out_dir, rel_path)
    if not os.path.isfile(target_dst) or os.path.islink(target_dst):
        sys.exit(f'要删除的 /{rel_path} 不是普通文件或不存在')
    os.remove(target_dst)
    deleted.append(rel_path)

# 尝试从 256 递减 slack，保证新 APFS <= 原 ramdisk 大小
mkapfs = os.path.join(apfs_dir, 'mkapfs.py')
for slack in (256, 255, 254, 250, 240, 200, 128, 64):
    subprocess.run(['python3', mkapfs, '-z', '--plain', 'fw', '--slack', str(slack),
                    '-o', new_rd, f'redwood={out_dir}'], check=True)
    if os.path.getsize(new_rd) <= max_bytes:
        print(f'repack-ramdisk-file: slack={slack}, new={os.path.getsize(new_rd)} <= limit={max_bytes}'
              f'{"" if not allow_grow else " (grow allowed)"}')
        break
else:
    sys.exit(f'重封后仍超过 ramdisk 大小上限 {max_bytes}')

a = snap(orig_rd)
b = snap(new_rd)
removed = set(a) - set(b)
unexpected_new = set(b) - set(a) - {'/' + r for r in added} - {'/' + d for d in added_dirs}
unexpected_removed = removed - {'/' + r for r in deleted}
if unexpected_new or unexpected_removed:
    sys.exit(f'条目集合不一致：多出于新镜像 {sorted(unexpected_new)}，意外丢失 {sorted(unexpected_removed)}')
for d in added_dirs:
    k = '/' + d
    if k in a or b.get(k) != ('D', 0o755):
        sys.exit(f'新增目录校验失败：{k}')
diffs = [k for k in a if b.get(k) != a[k]]
allowed_diffs = {'/' + r for r in replaced} | {'/' + r for r in deleted}
if set(diffs) - allowed_diffs:
    sys.exit(f'意外的差异条目：{sorted(set(diffs) - allowed_diffs)}')
for r in deleted:
    k = '/' + r
    if a[k][0] != 'F' or k in b:
        sys.exit(f'删除条目不对：{k}')
for r, h in replaced.items():
    k = '/' + r
    if a[k][0] != 'F' or b.get(k, (None,))[0] != 'F':
        sys.exit(f'替换条目类型不对：{k}')
    if a[k][1] != b[k][1]:
        sys.exit(f'替换改变了权限：{k}')
    if b[k][2] != h:
        sys.exit(f'目标文件 SHA-256 校验失败：{k}')
for r, h in added.items():
    k = '/' + r
    if k in a:
        sys.exit(f'新增条目其实已存在：{k}')
    e = b.get(k)
    if e is None or e[0] != 'F' or e[1] != 0o755 or e[2] != h:
        sys.exit(f'新增文件校验失败：{k}')
print(f'校验通过：原 {len(a)} 个条目，替换 {sorted(replaced)}，新增 {sorted(added)}，删除 {sorted(deleted)}，'
      f'其余 {len(a) - len(diffs)} 个逐字节一致（新镜像共 {len(b)} 个条目）')
PY

bash "$ROOT/src/scion-kernel/scripts/pack-replace-ramdisk.sh" "$TMP/new_rd.apfs" "$IMAGE" "$BASE"
