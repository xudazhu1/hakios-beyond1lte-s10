#!/bin/bash
# 整理 D:\project\hakios 根目录：镜像 -> dist/，串口日志 -> logs/，其余杂项 -> archive/
# 只移动，不删除；同名已存在时保留原文件（mv -n）。
set -e
cd /mnt/d/project/hakios
mkdir -p dist logs archive/screenshots archive/cmds archive/images archive/misc

shopt -s nullglob
# 每一版镜像（tar/img）进 dist
for f in boot-*.tar boot-*.img userdata-*.tar userdata-*.img system-*.tar system-*.img \
         ufsprobe-*.tar ufsprobe-*.img ufstest-*.tar ufstest-*.img \
         vbmeta-*.tar vbmeta*.img root-gl.apfs; do
    [ -e "$f" ] && mv -n "$f" dist/
done

# 串口日志进 logs
for f in usb-console-*.txt; do
    [ -e "$f" ] && mv -n "$f" logs/
done

# 截图/帧进 archive/screenshots
for f in shot*.png shot*.raw crop-*.png frame-*.png line-probe*.png probe-*.png \
         render depth; do
    [ -e "$f" ] && mv -n "$f" archive/screenshots/
done

# 控制台命令与临时文本进 archive/cmds
for f in cmd-*.txt cmds-*.txt; do
    [ -e "$f" ] && mv -n "$f" archive/cmds/
done

# 其他零散文件进 archive/misc
for f in commit-msg*.txt e2fsck.log gitlog-*.txt info.stage mic-single.diff \
         sboot.bin.lz4 system.img.lz4 vendor.img.lz4 ubuntu-*.tar.gz; do
    [ -e "$f" ] && mv -n "$f" archive/misc/
done

echo "done"
