#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""mk-air-blob.py IN.bin OUT.inc SYMBOL : write a C byte array embedding a metallib.

Used by userland/build.sh (METAL=native) to embed the small hand-written AIR test
metallibs in the probe, so the probe can call -newLibraryWithData: without adding
files to the ramdisk.
"""
import sys

if len(sys.argv) != 4:
    sys.exit("usage: mk-air-blob.py IN.bin OUT.inc SYMBOL")
src, dst, sym = sys.argv[1:4]
data = open(src, 'rb').read()
with open(dst, 'w') as f:
    f.write('/* generated from %s by tools/metal/mk-air-blob.py; do not edit */\n' % src)
    f.write('static const unsigned char %s[] = {\n' % sym)
    for i in range(0, len(data), 16):
        f.write('    ' + ','.join('0x%02x' % b for b in data[i:i + 16]) + ',\n')
    f.write('};\n')
    f.write('static const unsigned long %sSize = %dUL;\n' % (sym, len(data)))
