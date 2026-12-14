# Galaxy S10（beyond1lte）GNSS 移植

这份文档是 GPS 功能从头开始的依据：硬件来自原厂固件（AP 里的 `dt.img` / `dtbo.img`）与三星 GPL 内核源码，
软件路径来自原厂 `vendor` 分区里的 GPS 用户态。**不沿用任何旧的 GPS 结论。**

## 1. 芯片与总线

- 芯片：Broadcom BCM4773/BCM47765 一体的 **GNSS + 传感器 hub**。设备树节点：
  `BCM4773@0`，`compatible = "ssp,BCM4773"`，在 `spi@10970000` 下，`reg = <0>`（片选 0）。
- 设备树来源：`dtbo.img` 的 overlay 0（`dtbo-hw_rev = 0x11`，`compatible = "samsung,BEYOND1LTE KOR SINGLE 17"`，
  正是 SM-G973N），`fragment@2` 的 target 在 `__fixups__` 里是 `spi_17`；base `dt.img` 的 `__symbols__`
  里 `spi_17 = "/spi@10970000"`。
- SPI：`spi@10970000`（PERIC1 的 USI16），FIFO 64 字节，模式 3（`spi-cpol` + `spi-cpha`），设备树允许
  25 MHz。USI 模式字在 `usi@10821028`（写 2 = SPI）。
- 引脚（overlay 的 pinctrl）：`gph0-0/1/2` 为 CLK/MISO/MOSI，`gph0-3` 为 nSS，function 2；
  PERIC1 的 GPIO 块 `0x10830000`，`gph0` 在 `+0x0e0`。
- CMU（Samsung `cmucal-sfr.c`，CMU_PERIC1 `0x10800000`）：
  - `RSTNSYNC_CLK_PERIC1_USI16_USI` = `0x2080`
  - USI16 IPCLK / PCLK = `0x2108` / `0x210c`
  - `QCH_CON_USI16_USI_QCH` = `0x3070`
  - `DIV_CLK_PERIC1_USI16_USI` = `0x1830`
  - `PLL_CON0_MUX_CLKCMU_PERIC1_USI16_USI_USER` = `0x2a0`

## 2. 芯片的握手脚与电源

| 信号 | 引脚（overlay） | 方向 | 说明 |
|---|---|---|---|
| `ssp-gps-pwr-en` | `gpg0-2` | 输出 | GPS 半边的电源使能，复位时为低 |
| `ssp-mcu-req` | `gpg4-1` | 输出 | AP 告诉芯片"我起来了" |
| `ssp-mcu-resp` | `gpg4-2` | 输入 | 芯片回答"我起来了" |
| `ssp-host-req` | `gpa1-7` | 输入（EINT） | 芯片给 AP 的中断 |
| `ssp-batch-wake-irq` | `gpa0-5` | 输出 | AP 醒着的时候为高 |
| `ssp-shub-int` | `gpa4-0` | 输入（EINT） | hub 的中断 |

GPIO 块（Samsung `pinctrl-exynos-arm64.c` 的 `exynos9820_pin_banks*`）：

- ALIVE `0x15850000`：`gpa0` `+0x000`，`gpa1` `+0x020`，`gpa4` `+0x080`
- PERIC0 `0x10430000`：`gpg0` `+0x080`，`gpg4` `+0x0e0`
- PERIC1 `0x10830000`：`gph0` `+0x0e0`

每个 bank：CON `+0`（每脚 4 bit），DAT `+4`，PUD `+8`（每脚 2 bit），DRV `+0xc`（每脚 2 bit）。

电源：`ssp-vdd-mcu-1p8 = "vdd_mcu_1p8"`，在 overlay 里是 S2MPS19 的 `LDO21M`，1.8 V，
`regulator-always-on`、`regulator-initial-mode = <3>`。也就是说 hub 的 1.8 V 常开，真正控制 GPS 半边的是
`GPS_PWR_EN`（`gpg0-2`）。三星电机文档里的 S2MPS19 LDO 寄存器：LDO17 = `0x56`，所以 LDO21 = `0x5a`；
电压字段 `0x2c` = 1.8 V（0.7 V + 25 mV × 44），使能位 `0xc0`。

## 3. 原厂 Android 软件栈（vendor 分区）

AP 固件（G973NKSU7HXJ2，Android 12）的 `vendor.img` 里：

- `/vendor/bin/hw/gps.sh`：读 `/vendor/etc/gnss/gps.xml`，`exec /vendor/bin/hw/gpsd -c ...`
- `/vendor/bin/hw/gpsd`：Broadcom GLGPS 守护进程（8.3 MB），内部叫 `BrcmGpsLhdHal`，通过管道
  `/data/vendor/gps/.pipe.gpsd_to_lhd` 与 `lhd` 通信。
- `/vendor/etc/gnss/gps.xml`：`PortName="lhd"`，`RfType="GL_RF_4755_BRCM_EXT_LNA"`，
  `FrqPlan="FRQ_PLAN_26MHZ_2PPM_49_152MHZ_300PPB"`（26 MHz 参考时钟）。
- `/vendor/bin/hw/vendor.samsung.hardware.gnss@2.0-service`、`/vendor/lib64/hw/gps.default.so`：
  Android GNSS HAL。
- 传感器用户态是 `/vendor/lib64/sensors.sensorhub.so` + `android.hardware.sensors@2.0-service.multihal`；
  它打开 `/dev/ssp_sensorhub` 与 `/dev/iio:device*`。

内核侧（三星 GPL 源码里 `drivers/sensorhub/brcm/`）：

- `bbdpl/bcm_gps_spi.c`：SPI 驱动，`compatible = "ssp,BCM4773"`，misc 设备 **`/dev/ttyBCM`**；
  读 `ssp-gps-pwr-en` / `ssp-host-req` / `ssp-mcu-req` / `ssp-mcu-resp`，把 `host_req` 当高电平中断。
- `bbdpl/bbd.c`：Broadcom Bridge Driver，创建 `/dev/bbd_*`（`bbd_shmd` / `bbd_sensor` /
  `bbd_control` / `bbd_patch` / `bbd_urgent_patch`），`lhd` 通过它上下载数据。
- `bbdpl/p_os|q_os|r_os/bbd_patch_file_beyond.h`：**GPS 固件补丁**（“beyond”就是 S10），约 1 MB 的
  C 数组，按 AP 版本选择；`bbd_patch_read()` 把它交给用户态。
- `bbdpl/bcm_gps_regs.c`：SSI 调试模式的寄存器读写协议（见下）。
- `ssp_bbd.c`：传感器侧走 BBD 通道的 SSP 实现；`GPSD:CORE_ON` 等控制串由它转发。
- `ssp_dev.c`：另一条 SSP 路径（给 `ssp_dev.c` 编译的板子），S10 不用它做 GPS。

GPS 上电/握手（`bcm_gps_spi.c`）：

1. `GPS_PWR_EN` 为低（probe 时设为输出 0）。
2. 打开 `/dev/ttyBCM` 时使能中断，之后每次事务前 `bcm477x_hello()`：`MCU_REQ` 高，轮询
   `MCU_RESP` 高（最多 100 ms，20 ms 一次翻转重试）。
3. 事务：先读（`HOST_REQ` 高时收 SSI 帧），再写（把 SSI 帧发出去）。
4. 事务结束 `bcm477x_bye()`：`MCU_REQ` 低，芯片睡眠。

## 4. SSI 帧

`bcm_gps_spi.h`（Broadcom SPI Streaming）：

- 半双工调试模式命令字节：`0x80` = write，`0xa0` = read，`0x24` = 寄存器文件 FIFO 偏移。
- 帧 = 命令字节 + 长度（1 或 2 字节）+ 数据。
- 32 位寄存器读（`bcm_gps_regs.c: bcm_reg32Iread()`）：
  1. 发 8 字节：`80 24 05 <addr 小端 4B> 02`（`02` = AHB read）
  2. 发 12 字节：`a0` + 11 个 0
  3. 回包：`rx[0]` 状态，`rx[1..4]` 地址回显，`rx[5..8]` 寄存器值（小端）

原厂驱动在打开 `/dev/ttyBCM` 时会读 `HSI_CTRL (0x40104090)`、`RNGDMA_RX_BASE (0x40104040)` 等寄存器。

## 5. HakiOS 的实现路线

目标不是搬运 Android 的 `lhd`/`gpsd`（它们是 Android HIDL 程序），而是在 XNU 里按同样的事实重写：

1. **第 1 步（gl676）硬件探测**：`drivers/gnss/hakios.bcm_gps.c`，boot 参数 `gps=N`：
   - `gps=1`：只读。打印 SPI/USI/CMU 配置、六个握手脚、S2MPS19 LDO21M。
   - `gps=2`：开 SPI 时钟、USI 设为 SPI、引脚按设备树配置；`GPS_PWR_EN` 低 20 ms 再高 20 ms
     （冷启动）；`MCU_REQ` 高并等 `MCU_RESP`（最多 100 ms）。
   - `gps=3`：握手成功后按第 4 节的 SSI 协议读 `HSI_CTRL` 和 `RNGDMA_RX_BASE`，校验地址回显。
   - `gps_keep=0` 让步骤结束后把芯片放回睡眠（默认 `1` 保持上电）。
2. **第 2 步**：ROM 版本/芯片型号确认（读芯片 ID），然后把 `r_os/bbd_patch_file_beyond.h` 的固件补丁
   按 SSI 协议下载到芯片 RAM，启动 GPS OS。
3. **第 3 步**：实现 GPS 的 RPC/NMEA 通道（BBD 帧、`bbd_rpc_lh.c` 的协议），把定位数据交给
   Darwin 用户态（`/dev/hakios-gnss`），再接入 CoreLocation 需要的接口。
4. 传感器 hub（加速度计等）复用同一驱动，后续单独做。

## 6. gl676 怎么验证

刷机后串口日志里找 `gps:` 开头的行：

- 期望看到六个引脚的 CON/DAT/PUD/DRV、`vdd_mcu_1p8 (LDO21M)` 的读值。
- `gps: 2: MCU_REQ high, MCU_RESP answered ...`：芯片活了。
- `gps: 3: HSI_CTRL ...` 与 `RNGDMA_RX_BASE ...`：SPI 通信成功（值不是全 0/全 F）。

如果 `MCU_RESP did NOT answer`，按顺序检查：LDO21M 是否真的开着、`GPS_PWR_EN` 电平、SPI 的 USI
模式字与时钟门控、`MCU_REQ/RESP` 方向。此时不要继续往下改协议，先解决上电与握手。

## 7. 事实来源

- 原厂 AP：`d:\adb\s10\AP_G973NKSU7HXJ2_...tar.md5` 的 `dt.img.lz4` / `dtbo.img.lz4` / `vendor.img.lz4`。
- 三星 GPL 内核（exynos9820）：`drivers/sensorhub/brcm/`、`arch/arm64/boot/dts/samsung/exynos9820-beyond1lte_kor_26.dts`、
  `drivers/soc/samsung/cal-if/exynos9820/cmucal-sfr.c`、`include/dt-bindings/clock/exynos9820.h`、
  `drivers/pinctrl/samsung/pinctrl-exynos-arm64.c`。
- 时钟/GPIO 的既有序号（USI16/USI17、`gph0` 的 bank 偏移）与 S10 扬声器驱动
  （`drivers/audio/codec/hakios.cs35l40.c`）一致。
