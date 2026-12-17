# Galaxy S10 (beyond1lte / Exynos 9820) 相机与手电筒开发笔记

> 当前固化基线：**`bootable-gl806`**（主仓库 `9817f86` / XNU 仓库 `2251eba`，镜像 `boot-beyond1lte-batt-c8-gpu-gl806.tar`）。

## 已完成功能
1. **手电筒 / 闪光灯（`S2MPB02`，`bootable-gl789`）**
   - `hakios.s2mpb02_torch.c` 控制 `S2MPB02 @ 0x59`（`hsi2c_38`），控制中心手电筒开关与 4 档亮度调节正常。
   - 对外暴露 `hakios_s2mpb02_reg_get()` / `hakios_s2mpb02_reg_put_bits()` 供相机驱动安全共用 `BUCK1/2`、`LDO10/14`。
2. **后置主摄 `S5K2L4` 原生 12MP 预览与拍照（`bootable-gl806`）**
   - 硬件链路：`S2MPB03 @ 0x56` (`hsi2c_42`) + `S2MPB02` 供电、`CIS_CLK0` 26 MHz、`gpg2-6` 复位、`S5K2L4 @ 0x10` (`hsi2c_0`, `model_id=0x20c4, rev=0xa102`) → `dphy_m4s4_csis0` (4-lane, 2054 Mbps, 8nm-lpp `settle=10`, skew cal) → `CSIS0` (`0x17030000`, `PIXEL_MODE=1` DUAL, `DEBUG_OPTION_SUITE 0x0500 = 0x1` 像素对齐) → `WDMA0` (`0x170A0000`, `DMA0_FCNTSEQ=0xFFFFFFFF`) → `/dev/hakios-camera`。
   - 时钟：`CLKCMU_ISPPRE_BUS` 提升至 `PLL_SHARED0_DIV4` (~533 MHz, `MUX=1, DIV=0`)，彻底消除 FIFO overflow（0 overflow）。
   - 分辨率与画质：使用三星原厂 `Reset_TnP` (2007 ops) + `Global` (472 ops) + `4032x3024_30fps` (294 ops)，显式写入 `0x021E = 0x0000` 关闭单帧交错 WDR 消除地板砖与竖条纹，`0x0100 = 0x0103`（180° 翻转，`GRBG`），色彩、方向、12MP 原生清晰度正常。
   - 性能与内存：低 4 GB 双槽 24 MB cached 映射（Slot 0 `0xD8000000..0xD9800000`，Slot 1 `0xDC000000..0xDD800000`）+ `dc ivac` 失效 + 64-bit 一次打包 4 像素 + 每 16 行批量 `uiomove`。
   - `mediaserverd` 稳定性：在 `userland/src/inject_media.c` 中对 `BWMultiFilterThumbnailNode` 的 `prepareForCurrentConfigurationToBecomeLive` 与 `renderSampleBuffer:forInput:` 加空指针防卫 hook，0 崩溃。
3. **自动对焦马达与点测联动（`AK7374 @ 0x0C` on `hsi2c_3`）**
   - `hakios.s10_camera.c` 接入 `hsi2c_3` (`0x10890000`, `gpc0-6/7`) 上的 `AK7374` (`product=0x0E`)，仅写安全的位置/模式寄存器 (`0x00`/`0x01`/`0x02`)，关相机自动切 Sleep。
   - `userland/src/camera_device.c` / `camera_isp.c`：
     - 修复 AE 钳位死锁（等待回执 6 帧超时解锁 + `longest <= frame_lines_max` + 内核最小曝光行对齐为 4）。
     - 声明并解析 `AEWindowParams`（`CFDictionary`）、`RegionOfInterestForCameraControls`、`AEMeteringMode`、`ExposureBias`，支持多次点击屏幕实时点测光 + 联动对焦 + 拍完/全图恢复全局测光。

## 后续待办（暂缓）
1. **对焦速度与对焦框状态**：目前 12MP 下点按对比度对焦（CDAF）仍偏慢，且黄框在部分场景仍会闪烁（可考虑利用 S5K2L4 的 2PD 相位信息或进一步缩小 CDAF 扫程/加快 `isp_sharpness` 采样步长，并深入反汇编 `CMCapture` `FigImageControl_Focus` 确认黄框停闪条件）。
2. **多摄支持（其余 3 颗摄像头）**：
   - 前置 `S5K3J1` (`@0x10`, CSIS1, MCLK1, `position=1`)
   - 后置长焦 `S5K3M3` (`@0x2D`, CSIS2, MCLK0, `position=2`, AF `ak737x@0x0F`)
   - 后置超广角 `S5K3P9` (`@0x2D`, CSIS4, MCLK3, `position=4`)
3. **锁屏手电筒短按**：锁屏界面长按可开关手电筒，短按无响应（待后续查 SpringBoard 手电筒手势逻辑）。
4. **S5K2L4 专属色彩矩阵（CCM）与镜头阴影校正（LSC）**：可从三星固件提取 `camera-s5k2l4.isp` 进一步提升色彩与暗角表现。
