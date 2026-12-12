#!/usr/bin/env python3
"""Print (and optionally unpack) an Android boot image, header v0-v4.

Only the fields a Samsung/HakiOS boot image uses are decoded; the point is to check the image our build makes
without trusting the packer.  `unpack DIR` writes header, kernel, ramdisk, second, dtb and recovery_dtbo.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MAGIC = b"ANDROID!"
PAGE = 2048


def align(n: int, page: int) -> int:
    return (n + page - 1) // page * page


def parse(blob: bytes):
    if blob[:8] != MAGIC:
        raise ValueError("not an Android boot image (no ANDROID! magic)")
    v = struct.unpack_from("<I", blob, 40)[0]
    if v in (3, 4):
        kernel_size, ramdisk_size, osv, hdr_size = struct.unpack_from("<IIII", blob, 8)
        return {
            "header_version": v,
            "kernel_size": kernel_size,
            "ramdisk_size": ramdisk_size,
            "os_version": osv,
            "header_size": hdr_size,
            "page_size": 4096,
            "cmdline": blob[44:44 + 1536].split(b"\0", 1)[0].decode("utf-8", "replace"),
            "sections": [("kernel", 4096, kernel_size), ("ramdisk", 4096 + align(kernel_size, 4096), ramdisk_size)],
        }
    (kernel_size, kernel_addr, ramdisk_size, ramdisk_addr, second_size, second_addr,
     tags_addr, page_size, hdr_version, os_version) = struct.unpack_from("<10I", blob, 8)
    name = blob[48:64].split(b"\0", 1)[0].decode("utf-8", "replace")
    cmdline = blob[64:64 + 512].split(b"\0", 1)[0].decode("utf-8", "replace")
    extra = blob[608:608 + 1024].split(b"\0", 1)[0].decode("utf-8", "replace")
    if hdr_version >= 1:
        hdr_size = struct.unpack_from("<I", blob, 1648)[0]
        dtb_size = struct.unpack_from("<I", blob, 1652)[0]
    else:
        hdr_size, dtb_size = 0, 0
    off = page_size
    sections = []
    for nm, size in (("kernel", kernel_size), ("ramdisk", ramdisk_size), ("second", second_size)):
        if size:
            sections.append((nm, off, size))
        off += align(size, page_size)
    if dtb_size:
        sections.append(("dtb", off, dtb_size))
        off += align(dtb_size, page_size)
    return {
        "header_version": hdr_version,
        "kernel_size": kernel_size,
        "kernel_addr": kernel_addr,
        "ramdisk_size": ramdisk_size,
        "ramdisk_addr": ramdisk_addr,
        "second_size": second_size,
        "tags_addr": tags_addr,
        "page_size": page_size,
        "os_version": os_version,
        "name": name,
        "cmdline": cmdline,
        "extra_cmdline": extra,
        "header_size": hdr_size,
        "dtb_size": dtb_size,
        "sections": sections,
        "total": len(blob),
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image")
    ap.add_argument("unpack", nargs="?")
    args = ap.parse_args(argv)
    blob = Path(args.image).read_bytes()
    info = parse(blob)
    for k, v in info.items():
        if k == "sections":
            continue
        if isinstance(v, int) and k not in ("header_version", "page_size", "os_version"):
            print(f"{k:16} {v} ({v:#x})")
        else:
            print(f"{k:16} {v}")
    print("sections:")
    for name, off, size in info["sections"]:
        print(f"  {name:10} off={off:#x} size={size} ({size:#x})")
    if args.unpack:
        out = Path(args.unpack)
        out.mkdir(parents=True, exist_ok=True)
        for name, off, size in info["sections"]:
            (out / name).write_bytes(blob[off:off + size])
            print(f"wrote {out / name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
