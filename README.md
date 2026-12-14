# HakiOS — Galaxy S10（beyond1lte / Exynos 9820）

把 Apple 的 Darwin（iOS 内核与用户态）跑到 **三星 Galaxy S10（SM-G973N，Exynos 9820）** 上的移植工程。基于 [Scion](https://github.com/Scion-Project) 的上游树，逐步补上这颗 SoC 的驱动，并把每一步的验证记录留在仓库里。

> 开发阶段：目标是把源码基线做干净、一次只验证一个改动，而不是让手机现在"好用"。

## 当前状态

| 子系统 | 状态 | 说明 |
|---|---|---|
| 开机 | ✅ | Odin 刷 AP（`boot-*.tar`），能进 SpringBoard |
| 显示 / GPU | ✅ | DPU + Mali（panfrost/metal），硬件合成 |
| UFS / 根卷 | ✅ | `ufs_native=4/5`，split 布局（system APFS + data HFS） |
| 触摸 | ✅ | S6SY761（`s6sy761=1`，构建时内建） |
| 扬声器 | ✅ | ABOX UAIF1 → RDMA0 → 两颗 CS35L40 |
| 麦克风 | ✅ | CS47L93 的 DMIC（IN3L）→ ABOX UAIF0 → WDMA1 → `/dev/hakios-mic` |
| Wi-Fi | ✅ | BCM4375（PCIe） |
| GPS | 🚧 | BCM4773/BCM47765 on spi@10970000：ROM 已通，`bcm_sensorhub_a1` 应用固件已下载并运行（gl689，`MCU_RESP` 变 1，RPC 0x21 有启动日志），下一步 SSP/GNSS，见 [`docs/GNSS-S10.zh.md`](docs/GNSS-S10.zh.md) |
| 蓝牙 | ❌ | BCM4375，固件/配对未完成 |
| 蜂窝 | ❌ | 无通话/SMS |
| 摄像头 | ❌ | 未开始 |
| 背光 | ❌ | 未开始（面板驱动未做） |
| 重力感应 | ❌ | 未开始（SSP 传感器未接） |

详细的验证记录见 [`docs/`](docs/)，麦克风见 [`docs/AUDIO-S10.zh.md`](docs/AUDIO-S10.zh.md)。

## 仓库布局

```
src/scion-kernel/                 主仓库（内核驱动、userland、loader、工具、文档）
    ├─ drivers/                   每个驱动一个文件 + 所在子系统目录的 conf
    ├─ socs/exynos9820/           9820 的地址与配置
    ├─ devices/beyond1lte/        S10 的设备配置（defconfig、UEFI）
    ├─ userland/                  Darwin 用户态补丁与插件
    ├─ scripts/                   构建、打包、抓串口（随版本提交）
    ├─ tools/                     hakios-config.py 等
    ├─ docs/                      设计与验证文档（中文 .zh.md）
    └─ xnu-src/xnu-8796.121.2/    XNU 源码（独立 git 仓库，见下）
dist/                             每一版镜像（每版新文件名，不覆盖）
logs/                             串口日志
archive/                          截图、历史命令等
```

`xnu-src/xnu-8796.121.2` 是**独立的 git 仓库**（XNU 源码与 HakiOS 的内核补丁），以 **git submodule** 引用：

```bash
git clone --recurse-submodules https://github.com/xudazhu1/hakios-beyond1lte-s10.git
```

已经 clone 过主仓库的话：

```bash
git submodule update --init --recursive
```

## 构建

环境：WSL2 Ubuntu（源码放 D 盘，WSL 只做临时构建副本）。

```bash
# 从 src/scion-kernel 构建内核并打包到 dist/
wsl -d Ubuntu -- bash -lc "bash /mnt/d/project/hakios/scripts/build.sh boot-beyond1lte-batt-c8-gpu-glNNN"
```

产物：`dist/boot-beyond1lte-batt-c8-gpu-glNNN.tar`（Odin 的 AP 槽）。

构建要点：

- 配置在 `src/scion-kernel/.config`（入库）；
- `HAKIOS_BUILTIN_ARGS` 由 `.config` + `configs/symbols.tsv` 生成，**触摸等只给内核读的参数必须真的编进内核**（`scripts/build.sh` 会强制重编平台文件）；
- 内核条目上限 16,092,536 字节（`scripts/pack-replace-kernel.sh` 会补零）。

## 刷机

**前置：解锁 Bootloader**（设置 → 开发者选项 → OEM 解锁，然后按三星的解锁流程走；会清空数据）。BL 未解锁时，Odin 会拒绝第三方 boot 和 vbmeta。

1. 手机进 Download 模式（关机后按住 Bixby + 音量下 + 电源）；
2. Odin 勾 **AP**，选 `dist/boot-*.tar`；
3. 勾 **USERDATA**，刷 `dist/vbmeta-disabled-v1.tar`（关掉 AVB 校验；没有它第三方 boot 过不了校验）；
4. 需要重建 USERDATA 时，勾 **USERDATA**，刷 `dist/userdata-split4.tar`（iOS 的系统盘，生成方法见下）；
5. 开始，重启进系统。

### USERDATA（iOS 系统镜像）怎么生成

`userdata-split4.tar` 不是内核，是 **iOS 的系统盘**；需要你自己的 IPSW：

1. 准备 IPSW（iPhone10,3 / iOS 16.5 / 20F66），解开系统卷：

   ```bash
   make unpack IPSW=/path/to/iPhone10,3_16.5_20F66.ipsw
   ```

   得到 `sysimage/rootfs`（完整的 Darwin 根文件系统）。
2. 用它构建 Darwin 系统镜像：

   ```bash
   make images
   ```

   生成 `userland/system.apfs`（APFS 容器，`tools/apfs/mkapfs.py`）。
3. 打包成 Odin 的 USERDATA：

   ```bash
   scripts/make-userdata.sh
   ```

   它把 `system.apfs` 放在 split 的前 8 GiB，后面建 journaled HFS+ 的 `/private/var`，拼成 Samsung sparse 镜像并 lz4 压缩，输出 `dist/userdata-split4.tar`。

## 串口日志

USB 串口（COM6，115200），抓取要机主在旁边操作：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File D:\project\hakios\scripts\capture-live.ps1 -Out D:\project\hakios\logs\usb-console-NNN.txt -Seconds 40
```

## 来源与许可

- 基于 [Scion-Project](https://github.com/Scion-Project) 的上游树（详见 `README.scion.md`）。
- 驱动事实来自三星 GPL 内核（Exynos 9820/9810）、Cirrus/Madera 与 ABOX 的上游源码，以及设备自己的 `/vendor/etc/mixer_paths.xml`；只读事实，不复制代码。
- 自己的代码与文档沿用上游的许可（见 `LICENSE`）。

## 文档

- [交接说明](docs/AUDIO-S10.zh.md)（S10 麦克风）
- [构建与踩坑](docs/) 
- [驱动配置](docs/drivers-config.md)
- [启动参数](docs/boot-args.md)
