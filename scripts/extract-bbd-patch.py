#!/usr/bin/env python3
"""Turn Samsung's r_os/bbd_patch_file_beyond.h into the kernel's GNSS patch header.

The file is an array of C string literals; the blob is the hex after <Blob=, one record per write:
[f1][u16 length][u32 address][data] (the same layout the S9's SSP driver loads, shub_patch_next()).
Without arguments it reads the GPL tree at /root/exynos9820-src and writes
drivers/gnss/bcm4775_patch.bin and drivers/gnss/hakios.bcm_gps_patch.h next to this repository.

  scripts/extract-bbd-patch.py [SOURCE.h] [OUT-DIR]
"""
import os
import re
import sys

SOURCE = '/root/exynos9820-src/drivers/sensorhub/brcm/bbdpl/r_os/bbd_patch_file_beyond.h'
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, 'drivers/gnss')

def main():
    source = sys.argv[1] if len(sys.argv) > 1 else SOURCE
    out = sys.argv[2] if len(sys.argv) > 2 else OUT
    text = open(source, 'rb').read().decode('ascii', 'replace')
    i = text.index('<Blob=')
    j = text.index('>', i)
    hexs = ''.join(c for c in text[i + 6:j] if c in '0123456789abcdefABCDEF')
    blob = bytes.fromhex(hexs)

    at, records, lo, hi = 0, 0, 1 << 32, 0
    while at < len(blob):
        if at + 3 > len(blob) or blob[at] != 0xF1:
            sys.exit('not a write record at %d' % at)
        rl = blob[at + 1] | blob[at + 2] << 8
        if rl < 5 or rl > 1000 or at + 3 + rl > len(blob):
            sys.exit('bad record at %d (length %d)' % (at, rl))
        addr = int.from_bytes(blob[at + 3:at + 7], 'little')
        lo, hi = min(lo, addr), max(hi, addr + rl - 4)
        at += 3 + rl
        records += 1
    entry = re.search(r'<PatchAddress=0x([0-9A-Fa-f]+)>', text).group(1)

    os.makedirs(out, exist_ok=True)
    open(os.path.join(out, 'bcm4775_patch.bin'), 'wb').write(blob)
    lines = [
        '/* bcm_sensorhub_a1, the <Blob> of Samsung\'s r_os/bbd_patch_file_beyond.h (GPL): %d write records,' % records,
        ' * %d bytes from 0x%08x to 0x%08x, entry 0x%s. Written to the BCM4775\'s ROM as RPC 0x05' % (len(blob), lo, hi, entry),
        ' * records (the same [f1][u16 len][u32 addr][data] layout the S9\'s SSP driver loads), then RPC 0x2E starts it. */',
        'static const uint8_t bcm4775_patch[] = {',
    ]
    for k in range(0, len(blob), 16):
        lines.append('\t' + ', '.join('0x%02x' % b for b in blob[k:k + 16]) + ',')
    lines += ['};', '#define BCM4775_PATCH_SIZE %du' % len(blob)]
    open(os.path.join(out, 'hakios.bcm_gps_patch.h'), 'w').write('\n'.join(lines) + '\n')
    print('%s: %d records, %d bytes, 0x%08x-0x%08x, entry 0x%s' % (source, records, len(blob), lo, hi, entry))

if __name__ == '__main__':
    main()
