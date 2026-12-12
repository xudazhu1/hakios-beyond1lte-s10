#!/usr/bin/env python3
"""Build the Android sparse image of the whole USERDATA partition for the split layout, sequentially (the sparse
format has no explicit output offsets: every chunk follows the previous one, so the gaps between the HFS+ data extents
must be skip chunks). usage: mk-sparse-split.py SYSTEM_APFS DATA_HFS SPLIT_BYTES TOTAL_BYTES OUT_SPARSE"""
import os, struct, sys

BLK = 4096
RAW, SKIP = 0xCAC1, 0xCAC3
MAX_CHUNK_BLOCKS = 1024          # 4 MiB a chunk

def copy_range(src, off, blocks, dst):
    left = blocks * BLK
    src.seek(off)
    while left > 0:
        chunk = src.read(min(left, 1 << 20))
        if not chunk:
            raise SystemExit('short read')
        dst.write(chunk)
        left -= len(chunk)

def main():
    sys_path, data_path, split, total, out_path = sys.argv[1:6]
    split, total = int(split), int(total)
    total_blocks = total // BLK
    split_blocks = split // BLK
    sys_size = os.path.getsize(sys_path)
    sys_blocks = (sys_size + BLK - 1) // BLK

    plan = []                    # (kind, blocks, source offset)
    out = 0
    b = 0
    while b < sys_blocks:        # the system image, from block 0
        n = min(MAX_CHUNK_BLOCKS, sys_blocks - b)
        plan.append(('sys', n, b * BLK))
        b += n
        out += n
    if split_blocks > out:       # zero padding to the split
        plan.append(('skip', split_blocks - out, 0))
        out = split_blocks

    fd = os.open(data_path, os.O_RDONLY)
    size = os.path.getsize(data_path)
    pos = 0
    while pos < size:            # the HFS+ volume's data extents, with the holes between them as skip chunks
        try:
            start = os.lseek(fd, pos, os.SEEK_DATA)
        except OSError:
            break
        end = os.lseek(fd, start, os.SEEK_HOLE)
        s = start - (start % BLK)
        e = min(size, end + ((BLK - (end % BLK)) % BLK))
        ob = split_blocks + s // BLK
        if ob > out:
            plan.append(('skip', ob - out, 0))
            out = ob
        nb = (e - s) // BLK
        while nb > 0:
            n = min(MAX_CHUNK_BLOCKS, nb)
            plan.append(('data', n, s))
            s += n * BLK
            nb -= n
            out += n
        pos = e
    os.close(fd)
    if out < total_blocks:       # the zeroes after the last extent
        plan.append(('skip', total_blocks - out, 0))
        out = total_blocks
    if out != total_blocks:
        raise SystemExit(f'plan covers {out} blocks, not {total_blocks}')
    print(f'plan: {len(plan)} chunks, system {sys_blocks} blocks, split {split_blocks}, total {total_blocks}')

    sysf = open(sys_path, 'rb')
    dataf = open(data_path, 'rb')
    with open(out_path, 'wb') as o:
        o.write(struct.pack('<IHHHHIIII', 0xed26ff3a, 1, 0, 28, 12, BLK, total_blocks, len(plan), 0))
        for kind, nb, off in plan:
            if kind == 'skip':
                o.write(struct.pack('<HHII', SKIP, 0, nb, 12))
            else:
                o.write(struct.pack('<HHII', RAW, 0, nb, 12 + nb * BLK))
                copy_range(sysf if kind == 'sys' else dataf, off, nb, o)
    sysf.close()
    dataf.close()
    print('wrote', out_path, os.path.getsize(out_path), 'bytes')

if __name__ == '__main__':
    main()
