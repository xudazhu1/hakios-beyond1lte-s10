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
| 蓝牙 | ⚠️ 部分 | BCM4375，固件/配对仍在完善 |
| 蜂窝 | ⚠️ 部分 | 无通话/SMS |
| 摄像头 | ❌ | 未开始 |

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

1. 手机进 Download 模式（关机后按住 Bixby + 音量下 + 电源）；
2. Odin 勾 **AP**，选 `dist/boot-*.tar`；
3. 需要重建 USERDATA 时用 `userdata-split4.tar`。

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
