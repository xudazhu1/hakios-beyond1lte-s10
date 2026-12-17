# Galaxy S10 (`beyond1lte`) 重力感应与陀螺仪（BCM4775 SSP + LSM6DSO）打通笔记

## 结论与可用里程碑
- **可用里程碑**：`bootable-gl787`
  - 镜像：`D:\project\hakios\dist\boot-beyond1lte-batt-c8-gpu-gl787.tar`
  - SHA-256：`f944c8861da83eacf1b1da48a43e0629fb592303f72e06834f535f04bb8f1f51`
  - 主仓库 (`scion-kernel`)：`7f1a715`（tag `bootable-gl787`）
  - XNU 仓库 (`xnu-8796.121.2`)：`1718d50`（tag `bootable-gl787`）
- **实机验证**：开机即用，自动旋屏（竖屏 / 左横屏 / 右横屏 / 水平平放）、陀螺仪（水平仪 / 200 Hz 动态切频）及自动亮度长期稳定，不再断流。

---

## 硬件与协议确认（对照三星 `exynos9820-src`）
- **Sensor Hub**：BCM4775 B0（SPI USI16 `spi@10970000`），与 GNSS、环境光（TCS3407）共用同一条 Broadcom TL/SSP 通道。
- **6 轴 IMU**：STMicro `LSM6DSO`（挂在 BCM4775 后端）：
  - `ACCELEROMETER_SENSOR = 0`（bit 0 = 1），样本 6 字节（`int16_t x, y, z`，默认满量程 `±8g`，`4096 LSB/g`）；
  - `GYROSCOPE_SENSOR = 1`（bit 1 = 1），样本 12 字节（`int32_t x, y, z`）。
- **主板贴片方向**（`exynos9820-beyond1lte_kor_26.dts` L7809）：
  - `ssp-acc-position = <0x4>`，`ssp-mag-position = <0x7>`；
  - 初始化发送 `SSP_SENSOR_FORMATION (0xF1)` `[4, 4, 7]`，由 BCM4775 固件旋转到标准 Android 坐标系，再由 `backboardd` 注入库 [inject.c](file:///D:/project/hakios/src/scion-kernel/userland/src/inject.c) 转为 iOS 坐标系并驱动 `CMDeviceOrientationManager` 与 `IOHIDEvent`。

---

## 迭代与踩坑记录（`gl785` → `gl787`）

### 1. `gl785`（`bootable-gl785` = `27779a7` / `6f8d613`）：首次接通通路
- 在 [hakios.bcm_gps.c](file:///D:/project/hakios/src/scion-kernel/drivers/gnss/hakios.bcm_gps.c) 中增加 `0xF1` 方向矩阵、`0xE1` 加速度计量程查询、`s10_sensors_write()` 接收 `struct hakios_sensor_rate`、主循环 `ssp_apply_rates()` 动态启停（`0xA1`/`0xA4`/`0xA2`）及 `SSP_ACCEL`/`SSP_GYRO` 样本解析。
- 在 [hakios.sensors.h](file:///D:/project/hakios/src/scion-kernel/xnu-src/xnu-8796.121.2/bsd/sys/hakios.sensors.h) 补齐内核侧 `struct hakios_sensor_rate` 定义。
- **暴露问题**：
  1. `rom_gnss_start()` 阻塞 ~18 秒下载 GNSS 固件期间未开启加速度计，开机前 18 秒无旋屏；
  2. `ssp_wait_answer(500)` 用循环次数 `i < ms / 10`（50 次）而非真实时间计时，开启 5 ms（200 Hz）陀螺仪后 50 次 SPI 读在 <5 ms 内跑完并提前判超时，导致后续 SSP 命令 `no answer`。

### 2. `gl786`（`bootable-gl786` = `2e8fe59` / `4954524`）：真实墙钟超时 + 开机即开加速度计
- `ssp_wait_answer()` 改为基于 `mach_absolute_time()` 的真实墙钟超时；
- `ssp_als_init()` 阶段直接开启 40 ms 加速度计，无需等待 GNSS 初始化。
- **暴露问题（`usb-console-bl786.txt` L9010）**：连续 6 次陀螺仪 5ms/1000ms/off 切频均成功，但随后在 `cmd 0x91`（面板亮度补偿）时，整颗芯片（含 GNSS hub log、ALS、ACCEL、GYRO）永久断流。

### 3. `gl787`（`bootable-gl787` = `7f1a715` / `1718d50`）：根治 SSI FIFO 永久堵死
- **根因**：`ssi_stream_read_cmd()`（[hakios.bcm_gps.c](file:///D:/project/hakios/src/scion-kernel/drivers/gnss/hakios.bcm_gps.c#L474)）在芯片 TX FIFO 积压长度 `len > max`（例如 `mcu_ready()` 传入 `256`、`ssp_wait_answer()` 传入 `2048`）时直接 `return 0` 拒绝读取，导致高频传感器叠加 GNSS 日志时 FIFO 超过上限后永远无人排空、整颗芯片 SPI TX 永久锁死。
- **修复**：
  1. `ssi_stream_read_cmd()` 遇到 `len > max` 或 `len + 3 > sizeof(ssi_rxbuf)` 时改为 clamp 到缓冲区上限分块读出（TL 为流式字节协议，天然支持任意分块）；
  2. `mcu_ready()` 优先检查 `MCU_RESP` 引脚为高直接返回，仅在低电平时用 2048 字节缓冲排空并补发 `tl_pay_ack()`；
  3. `ssp_wait_answer()` 缓冲扩至 4096 字节，`0x91` 增加 500 ms 节流与 800 ms 超时。
