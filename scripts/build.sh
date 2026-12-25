#!/bin/bash
# build.sh <镜像版本名>：从 D 盘的源码树构建内核并打包到 dist/
#
#   D:\project\hakios\src\scion-kernel       源码（两个 git 仓库都在这里，改代码只改这里）
#        └─ xnu-src/xnu-8796.121.2           XNU 源码（独立仓库）
#   /root/hakios-build/scion-kernel          WSL 里的临时构建副本（可随时重建，不放重要文件）
#   D:\project\hakios\dist\<版本名>.tar      产物
#
# 用法：wsl -d Ubuntu -- bash -lc "bash /mnt/d/project/hakios/scripts/build.sh boot-beyond1lte-batt-c8-gpu-gl669"
# 基底镜像默认读 dist/base-image.txt（不再默认 gl587）；临时更换：BASE=/mnt/d/project/hakios/dist/<基底>.tar bash ...
set -euo pipefail

ROOT=/mnt/d/project/hakios
SRC=$ROOT/src/scion-kernel
BUILD=/root/hakios-build/scion-kernel
IMAGE=${1:?需要镜像版本名，例如 boot-beyond1lte-batt-c8-gpu-gl669}
# HakiOS: image version glNNNN -> kernel fps_log prefix fps(NNNN): (for capture tools)
HAKIOS_GL_VERSION=$(printf '%s\n' "$IMAGE" | sed -n 's/.*-gl\([0-9][0-9]*\).*/\1/p')
export HAKIOS_GL_VERSION
echo "HAKIOS_GL_VERSION=${HAKIOS_GL_VERSION:-<none>}"


[ -d "$SRC/.git" ] || { echo "找不到源码：$SRC" >&2; exit 1; }

mkdir -p /root/hakios-build
# xnu 现在是 submodule：它的 .git 是指针文件，构建副本里若是旧目录要先删掉
rm -rf "$BUILD/xnu-src/xnu-8796.121.2/.git"
# 源码（不含 .git 和 BUILD）同步到 WSL 的构建副本；BUILD 保留，增量编译
# 只同步源码；BUILD、xnu-deps、out、hakios-kernel 都是构建产物，不能删（删了就要全量重建）
# .git 也同步：hakios-config.py 的 boot-args 扫描依赖 git ls-files（否则 HAKIOS_BUILTIN_ARGS 为空，
# 触摸等只在内核里读的参数就丢了）
rsync -a --exclude BUILD --exclude xnu-deps --exclude out --exclude hakios-kernel \
      "$SRC/" "$BUILD/"
rsync -a --exclude BUILD --exclude xnu-deps "$SRC/xnu-src/xnu-8796.121.2/" "$BUILD/xnu-src/xnu-8796.121.2/"

cd "$BUILD"
bash xnu/sync-drivers.sh
# drivers.h 由 hakios-config.py 生成，Makefile 不跟踪这个依赖：先 touch 平台文件，保证内建参数（触摸等）真的编进内核
touch xnu-src/xnu-8796.121.2/bsd/dev/hakios.platform.c
# fps_log 前缀带版本号：强制重编 frame buffer，让每次换 glNNNN 都重新编译 HAKIOS_GL_VERSION
touch xnu-src/xnu-8796.121.2/iokit/Kernel/MiniIOMobileFramebuffer.cpp
make kernel JOBS=${JOBS:-16}

# BASE=<镜像.tar> keeps that image's payload (ramdisk/root.apfs/loader) and swaps only the kernel.
# Without it the default gl587 base is used, whose ramdisk has the old gnssd launch arguments.
ROOT="$ROOT" BUILD="$BUILD" bash "$ROOT/scripts/pack-replace-kernel.sh" "$BUILD/hakios-kernel" "$IMAGE" "${BASE:-}"
echo "产物：$ROOT/dist/$IMAGE.tar"
