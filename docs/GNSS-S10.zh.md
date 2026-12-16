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

**S2MPS19 的访问方式**（`drivers/mfd/s2mps19_core.c`、overlay 的 `s2mps19mfd@00`）：
`acpm-speedy-channel = <0>` + `i2c-speedy-address`，所以走 **ACPM 的 SPEEDY 通道 0**，type 用 PMIC 的
I2C 地址 `0x01`（`I2C_ADDR_PMIC`，RTC 是 `0x02`）。不是其它 PMIC 用的 channel 2 + type 0..5。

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

## 7. gl676 的第一次日志（2026-12-14，`logs/usb-console-gps676.txt`）

驱动与内建参数生效：日志有 `gps: the GNSS hub, 3 steps`、step 1 的六个引脚与 step 2 的完整输出。发现：

1. **LDO21M 用 channel 2 / type 3..5 读回 `0x00`**：通道错了。S2MPS19 在 SPEEDY 通道 0，type `0x01`
   （见第 2 节），gl677 改为 `hakios_acpm_pmic_read_ch(0, 0x01, 0x5a)`，读不到或不为 1.8 V 就写
   `0x2c`/`0xc0` 再读回。
2. **SPI 控制器写后读全 0**：`gps-spi: CH_CFG 00000000 ... SLAVE_SEL 00000000 ... USI_CON 00000000`，
   说明 `CH_CFG`（本应 `0x0c`，mode 3）和 `SLAVE_SEL`（本应 1）都没写进去。同时 PERIC1 的 GPIO 块
   （gph0 所在）没有开自己的 PCLK/QCH（`0x2030`/`0x3010`，CS35L40 驱动里是开着的）。gl677 打开它们，
   并在 power 后打印 CMU 门控、USI 模式与 SPI 的写后读值。
3. **`MCU_RESP` 100 ms 内没有应答**，`HOST_REQ 0`、`SHUB_INT 1`。先解决电源与 SPI，再谈握手；
   gl677 把 `GPS_PWR_EN` 高后的等待从 20 ms 加到 200 ms，并做两次各 100 ms 的 hello。

日志里另有 `gnssd: the BCM4775, fixes to locationd as its GPS (com.apple.gpsd)`：用户态的
`userland/src/gnssd.m`、`gnss_chip.c`、`gnsstool.c` 还在，它们走的是 S9 的 `/dev/hakios-gnss`（SSP）
路径。S10 的传输层是 BBD/SSI，等硬件打通后再决定是把 BBD 封装成同样的接口，还是在新驱动里实现
`gnss_chip` 的协议；内核协议之外的 ESW/MEIF 逻辑（`gnss_chip.c`）可以复用。

## 8. gl677 的改动

- LDO21M：SPEEDY 通道 0 / type 1（`0x5a`），不在 1.8 V 或未开就写 `0x2c`、`0xc0` 并读回。
- PERIC1 GPIO 时钟：`0x2030` 的 PCLK、`0x3010` 的 QCH 打开后再写 gph0 的 CON/PUD。
- 冷启动等待 20 ms → 200 ms；hello 两次。
- power 后打印 CMU 门控、USI 模式、SPI 的 `CH_CFG`/`SLAVE_SEL`/`USI_CON`（验证写是否生效）。

## 8. gl677 的日志（`logs/usb-console-gps677.txt`）

- `USI16 mode 2`、`CMU gates 300000 300000 300000`、`QCH 3f0003`、`DIV f`、`GPIO PCLK 300000`：USI 与它
  自己的门控都写进去了。
- SPI 的 SFR 仍然写后读全 0（`CH_CFG 0`、`SLAVE_SEL 0`），`USI_OPTION 1`。
- LDO 读 0：**参数错了**——`hakios_acpm_pmic_read_ch()` 的第一个参数是 ACPM 的 IPC 通道（设备树
  `acpm-ipc-channel = <2>`），`type` 才是 PMIC 的 I2C 地址 `0x01`。
- `MCU_RESP` 仍不应答。

## 9. gl678 的日志（`logs/usb-console-gps678.txt`）

- **LDO21M 原本就是关的**：`LDO21M 2c: 1.8 V, NOT on`，写 `0x2c/0xc0` 后读回 `ec: 1.8 V, on`。所以 GPS 半边
  之前确实没电；LDO17/LDO18 也读到 `ec/e8`，证明 ACPM 通道 2 + type 1 是对的。
- **gph0 引脚生效**：`CON 33002222`（低 16 位四个 function 2），PERIC1 GPIO 写有效。
- **SPI 控制器的 SFR 写不进，但 USI 块可写**：`USI_CON <- 1 reads 1`、`<- 0 reads 0`，而
  `SLAVE_SEL <- 1 reads 0`、`CH_CFG <- 0x0c reads 0`。
- **`MCU_RESP` 仍为 0**（LDO 已开、NSTDBY 高 1 s）。

结论：USI 块（0xC4/0xC8，SYSREG 侧）有时钟，SPI 控制器块（0x00-0x2C）没有。查 Samsung 的时钟表：
USI16 的 IPCLK 来自 `CLKCMU_PERIC1_IP`（mux `0x2a0` 的 bit 4 = 1），它的总 gate 在 **CMU_CMU**
（`EXYNOS_CMU_TOP_PA` = 0x1A240000）的 **0x20c8**（IP）/ 0x20c4（BUS）；SYSREG_PERIC1 的 PCLK 在
CMU_PERIC1 的 0x2094。这些一直没开——之前只开了 USI16 自己的 GOUT gate（0x2080/0x2108/0x210c）。

## 10. gl679 的改动

- 打开 CMU_CMU 的 0x20c4（PERIC1 BUS）、0x20c8（PERIC1 IP）与 CMU_PERIC1 的 0x2094（SYSREG PCLK）。
- LDO21M 写完后等 100 ms；`GPS_PWR_EN` 高后等 2 s，再 hello（4 次）。
- 继续打印 CMU_CMU 门控与 USI16 mux；SPI SFR 写后读诊断保留。

## 11. gl679 的日志（`logs/usb-console-gps679.txt`）

- CMU_CMU 的 `0x20c4`（PERIC1 BUS）与 `0x20c8`（PERIC1 IP）读到 `00300000`，SYSREG PCLK `0x2094` 也是
  `00300000`，USI16 mux `00000010`；USI 模式 2、USI16 自己的 gates `300000`。
- **SPI 控制器 SFR 仍然写不进**（`CH_CFG`/`SLAVE_SEL` 写后读 0，`USI_CON` 可写），`MCU_RESP` 仍 0。
- 结论：PERIC1 的总 gate 不是原因。剩下两种可能：0x10970000 这一页本身不可访问（TZPC/secure 保护），或者
  USI 模式字没有真正切到 SPI（尽管读回 2）。

## 12. gl680 的对照实验

- 读同域已知可用的 `hsi2c38@109A0000`（扬声器）与 `0x10970000` 的同一批偏移作对照；
- 对 `0x10970000` 的 +0 做原始写 `0x12345678` 再读（CH_CFG 共用该字）；
- 把 USI16 的 IPCLK mux 切到 bit4=0（OSCCLK_PERIC1，26 MHz）、div=0，再测 SPI SFR——若这时能写，问题就是
  CLKCMU_PERIC1_IP 这一路没有实际时钟；随后恢复 mux/div。

## 14. gl680 的结论（`logs/usb-console-gps680.txt`）

- `hsi2c38@109A0000` 读到真实寄存器值 `00000048 00040043 00ffffff 00000f80`：同域页可访问。
- `0x10970000` 读全 0；写 `0x12345678` 到 +0 读回 0——**SPI 视图写不进**。
- IPCLK 的 mux 切到 bit4=0（OSCCLK 26 MHz）、div=0 后仍全 0：不是 mux/时钟源选择的问题。
- `USI_CON`（0xC4）仍可写（读回 1/0），`USI_OPTION` 读 1。

结论：`0x10970000` 的 **SPI 子 IP 视图被单独挡住**（TZPC/secure 保护或子 IP 的电源），或者 USI 模式字没有真正切到 SPI。gl681
在 I2C(4)/UART(1)/SPI(2) 三种模式下读同一组偏移（I2C 视图 = hsi2c_36，UART 视图 = serial_18），并扫描
`0x10971000/2000/3000` 三个相邻页，另外读 USI17 的 mux/gates 作对照。

## 15. 根因：USI16 模式字地址写错（`0x10821028` vs `0x10821048`）

Samsung 的 dts 有两套 USI 编号，必须区分：

| 名字 | 地址 | 含义 |
|---|---|---|
| aliases `usi16` | `usi@10821028` | 线性编号第 16 个（硬件 **USI_8**） |
| 标签 `usi_16` | `usi@10821048` | 硬件 **USI16**；overlay `fragment@61` 的 target |

`spi@10970000`（spi17，BCM4773 所在）的时钟是 `GATE_USI16_USI` / `DOUT_CLK_PERIC1_USI16_USI`，
即硬件 USI16；它的模式字在 **`0x10821048`**。

驱动之前把 `0x10821028` 当成 GPS 的 USI16 模式字（实际是 USI_8），把 USI_8 改成了 SPI，而 SPI17 的模式
字一直是 0（未选中 SPI），所以 `0x10970000` 的 SPI 视图读全 0、写不进（USI 公共寄存器 0xC4/0xC8 仍可
访问——它们在 UART 视图下也是可读写的）。这解释了 gl676-680 的全部现象。

gl682 起改为写 `0x10821048`。

## 16. gl681 的实验（旧地址，仅作记录）

在 I2C(4)/UART(1)/SPI(2) 三种模式下读 `0x10970000` 的同一组偏移、扫描相邻页、对照 USI17 的 mux/gates。
这一版仍写 `0x10821028`，结果只用于确认上面的结论。

## 18. gl682 的日志（`logs/usb-console-gps682.txt`）——SPI 打通

地址改为 `0x10821048` 后：

- `CH_CFG 0000000c`、`MODE_CFG 1ff80000`、`SLAVE_SEL 00000001`，`SPI SFR` 三轮写后读全部一致；
- `page probe: usi16-spi@10970000` 不再是 0（`0000000c 00000000 1ff80000 ...`）；
- 三种模式对照也对：I2C 模式 `+00=8`、UART `+00=1`、SPI `+0C=1`（SLAVE_SEL）。
- **`MCU_RESP` 仍为 0**（LDO on、`GPS_PWR_EN` 高 2 s、4 次 hello）。

## 19. gl683：直接 SPI autobaud + SSI 读

- LDO21M 若已 on，先关 100 ms 再开（冷启动循环）。
- hello 失败后不放弃：仍发 16 个 `0x80`（lhd 的 autobaud），并按 SSI 调试协议读 `HSI_CTRL`（0x40104090）与
  0x00，打印收发的字节；之后再看 `MCU_RESP` 是否被 SPI 活动带起来。

## 21. gl683 的日志（`logs/usb-console-gps683.txt`）——芯片 ROM 在 SPI 上应答

- autobaud 16×0x80 回全 0（ROM 不回显，正常）。
- SSI 读 `0x40104090` 的回包 `08 90 40 10 40 ...`：按原厂 `bcm_reg32Iread` 的偏移（它的
  `rx->data[1..4]` 地址回显 = 我们的 `rx[2..5]`，`rx->data[5..8]` 数据 = `rx[6..9]`）解析，地址回显是
  我们发出去的 `90 40 10 40`。
- SSI 读 0 的回包 `08 00 00 00 00 f8 ff 91`：地址回显 0，数据 `0x0091fff8`——**正是 ROM 向表表的初始 SP**
  （Scion 文档里 S9 的 ROM 也是 `0x0091fff8`）。

结论：**SPI 物理层和芯片 ROM 的 SSI 应答都通了**；`MCU_RESP` 为 0 不是阻塞（S10 的这颗芯片可能不要求
这个握手，或 RESP 走的是另一条路径）。

## 22. gl684

- 修正 `ssi_reg_read` 的回包偏移（地址 `rx[2..5]`，数据 `rx[6..9]`）。
- hello 失败后读 ROM 向量表 0x0/0x4 与 `HSI_CTRL`，确认 ROM 应答与寄存器值。

## 23. gl684 的日志（`logs/usb-console-gps684.txt`）——ROM 确认

- `SSI read 0 (ROM vector table): 0091fff8`、`SSI read 4: 0001a7d1`——与 Scion 文档里 S9 的 BCM4775 ROM
  （初始 SP `0x0091fff8`、reset `0x0001a7d1`）完全一致。
- `HSI_CTRL` 读 0（未初始化）。
- `MCU_RESP` 仍 0，但 ROM 已在 SPI 上应答，不是阻塞。

## 24. gl685：ROM 的 TL sync 与版本

- 复用本项目 S9 SSP 驱动已验证的 Broadcom TL（`hakios.bcm_shub.h`）：`0xB0 0x00` SOP + seq/size/flags/
  detail/payload/CRC8 + `0xB0 0x01` EOP，0xB0/0x11/0x13 转义。
- 放进 S10 的 SSI 流帧（`bcm_gps_spi.c` 的 `bcm_ssi_tx`）：`[0x10][u16 len][TL bytes][fc 0 0]`；
  读：先 3 字节（status, u16 len），再 len+3 字节，payload 从第 4 字节起。
- 流程：autobaud 36×0x80 → INTERNAL seq request → 读响应 → RPC 0x00 → 读 RPC 0x03（ASIC/ROM/patch）。

## 25. gl685 的日志（`logs/usb-console-gps685.txt`）

- ROM 确认（`0091fff8` / `0001a7d1`）。
- autobaud 36×0x80 与 TL sync 请求都发出去了，但读回 0 字节；**SPI 之后 `HOST_REQ` 变成 1**——芯片有数据等着
  主机来读，说明它收到了我们的东西（或它有启动信息要发）。
- version 应答 0 字节。

## 26. gl686

- 读操作改为**按 `HOST_REQ` 轮询**（500 ms），全双工读命令 `0x10` 与半双工 `0x30` 都试；
- 打印读头的 `status`/`length`，以判断是“没数据”还是“帧格式不对”。

## 27. gl686 的日志（`logs/usb-console-gps686.txt`）——sync 其实成功了

原始 17 字节：

```
b0 00 | 00 08 a0 2a 01 00 01 01 01 00 ff 00 00 ff | 2c
```

- `b0 00` 是 SOP；`seq=0x00, size=0x08, flags=0xa0`（`SHUB_F_GARBAGE | SHUB_F_EXTENDED`）；
- detail：GARBAGE=0x2a（42 字节垃圾，即 autobaud 的 36 个 0x80 加 6 字节），EXTENDED=0x01（高字节 flags
  的 bit8 = `SHUB_F_INTERNAL`），INTERNAL detail=0x00；
- payload 8 字节 `01 01 01 00 ff 00 00 ff` = `SHUB_TLI_SEQ_RESPONSE[1][n][last seq][last ack][last reliable]...`
  ——**这正是 S9 驱动 `handle_internal()` 认定为 sync 成功的响应**；
- CRC：用 `hakios.bcm_shub.h` 的 `shub_crc8`（0x4D + 最后半字节交换）计算得 `0x2c`，**完全匹配**。

**结论：ROM 的 TL sync 在 gl686 已经成功。** 之前没有打印成“包”，只是因为 17 字节的 SSI 流帧停在 CRC，
EOP（`b0 01`）落在下一个 SSI 流帧里（日志里 `version answer 2 bytes: b0 01` 就是那个 EOP）。

另：S10 的 `bbd_rpc_lh.c` 的 CRC 同样是 0x4D + 最后半字节交换，与 S9 的 `shub_crc8` 一致，此前
“S10 不交换”的判断是错的。

## 28. gl687

- 删掉 gl687 半途加的重复 TL 实现（`gps_crc8/gps_tl_build/gps_tl_parse`），回到 `hakios.bcm_shub.h`；
- 读帧改为**跨帧累加**：一个静态 `struct shub_tl_rx`，把每个 SSI 流帧的字节都喂进去，EOP 到达才出包；
- `ssi_tl_read()` 在时间窗内连续读（`0x10` 全双工，失败再 `0x30` 半双工），读到包为止；
- 版本请求改用 S9 的可靠包（`SHUB_F_RELIABLE`，reliable seq 0），期望 `RELIABLE_ACK` + RPC 0x03。

## 29. gl687 的日志（`logs/usb-console-gps687.txt`）——ROM 版本读出来了

```
gps: ROM: sync answer: packet seq 0 flags 1a0 size 8: 01 01 01 00 ff 00 00 ff
gps: ROM: version answer: packet seq 1 flags 25 size 0: (none)
gps: ROM: version answer: packet seq 2 flags 0 size 14: 03 0c b0 75 47 00 7c 52 04 00 00 00 00 00
```

- 跨帧累加后 sync 响应完整解析（`next seq 2, next reliable 0`），与 S9 的 `handle_internal()` 判定一致。
- 第一包 `flags 0x25`（ACK | RELIABLE_ACK | GARBAGE，size 0）：芯片对可靠版本请求的确认。
- 第二包 size 14 是 RPC：`03`（VERSION）、长度 `0c`、`ASIC 0x004775b0`、`ROM 0x0004527c`、`patch 0`。
  即 **BCM4775 的 ROM，应用未加载**。

## 30. gl688：下载应用

- 三星 `r_os/bbd_patch_file_beyond.h` 的 `<Blob>` 提取为 `drivers/gnss/bcm4775_patch.bin`：445094 字节、
  486 条 `F1` 写记录、范围 `0x00800000`–`0x0086bd5c`、入口 `0x00800161`（与 `<PatchAddress>` 一致）。
  生成 `hakios.bcm_gps_patch.h` 编进内核（445 KB）。
- 每条记录按 RPC 0x05 `[u32 address][u16 n][data]` 可靠发送，等 `RELIABLE_ACK` 再发下一条；
- 然后 RPC 0x2E `[u32 0x00800161]` 启动，40 ms 后重新 autobaud + sync，再读版本（这次应是应用的）。

## 31. gl688 的日志（`logs/usb-console-gps688.txt`）——写记录被截断

```
gps: ROM: sync answered: next seq 2, next reliable 0
gps: ROM: reliable: the hub saw 204 garbage bytes
gps: ROM: version: ASIC 004775b0, ROM 0004527c, patch 00000000
gps: ROM: patch: 486 writes, 441692 bytes, 00800000-0086bd5c; sending
gps: ROM: write 1 of 486 (00800000, 912 bytes) not acknowledged; stopping
```

- sync 与版本都正常（ASIC/ROM/patch 同 gl687）。
- 第一条写记录 912 字节数据、926 字节 SSI 帧，芯片只收下了一部分，并把未成包的字节计入垃圾
  （204 字节），所以没有 `RELIABLE_ACK`。

## 32. gl689：写帧的流控

- `bcm_gps_spi.c` 的 `bcm_ssi_tx` 发送后从接收半区读回芯片**实际写入的字节数**（数据之后的 2 字节，小端），
  把剩余部分继续发送，最多重试 `ssi_fc` 次。
- gl689 的 `ssi_stream_write` 按此实现：帧内最多 1024 字节，发送后读 `ssi_rxbuf[3 + frame]` 起的 2 字节，
  从该处继续；返回 0 表示芯片还没计数（autobaud 与小帧），按整帧收下。

## 33. gl689 的日志（`logs/usb-console-gps689b.txt`）——应用固件加载成功

```
gps: ROM: patch: 486 writes, 441692 bytes, 00800000-0086bd5c; sending
gps: ROM: 50 of 486 written
...
gps: ROM: all 486 writes sent; starting it at 00800161
gps: ROM: the application should be running; autobaud and sync again
gps: ROM: sync answer: packet seq 0 flags 40 size 508: 21 81 f9 f7 01 02 00 f3 01 03 f0 01 50 44 3a 20 55 54 20 33
gps: ROM: sync answer: packet seq 1 flags 0 size 9: 21 07 05 00 02 00 01 00 0a
gps: ROM: sync answer: packet seq 2 flags 0 size 33: 21 1f 1d 00 02 00 19 00 03 16 00 4d 43 55 20 49 6e 69 74 20
gps: ROM: no sync answer
gps: 2: after the SPI try: MCU_RESP 1 HOST_REQ 1 SHUB_INT 1
```

- 486 条写记录全部被 `RELIABLE_ACK` 确认（流控重发解决了 gl688 的截断）。
- 启动后收到三个 **RPC 0x21（SENSOR_RSP）**：payload 中 `50 44 3a 20 55 54 20 33` = `PD: UT 3`、
  `4d 43 55 20 49 6e 69 74 20` = `MCU Init `，是 `bcm_sensorhub_a1` 的启动日志。
- `MCU_RESP` 由 0 变 1、`HOST_REQ` 为 1：应用固件已接管芯片，处于工作状态。
- 之后的 `no sync answer` 不是失败：应用不是 ROM，不再回应 ROM 的 TL `SEQ_REQUEST`。

**结论：BCM4775 的 GNSS/传感器应用固件（bcm_sensorhub_a1，`<PatchAddress=0x00800161>`）已经加载并运行。**
下一步是 AP ↔ 应用的 SSP 通信（RPC 0x20/0x21 内的 9 字节 SSP 帧）与 GNSS 引擎的启动。

## 34. gl690 的日志（`logs/usb-console-gps690.txt`）——读帧被第二次长度字段丢弃

```
gps: ROM: the application is running; reading its frames
gps: ROM: application: nothing (last status 15, length 128, HOST_REQ 1, MCU_RESP 1)
gps: ROM: the application's RPCs above: 0 packets, 0 RPCs logged
```

- 芯片报告它**有 128 字节**（`length 128`），但我们一字节也没取到：读函数在第二次传输后又解析了一次
  长度字段，读到 0 就把整帧丢了。
- gl690 也省掉了 autobaud；gl689 是 autobaud（36×0x80）之后才读到应用数据的。

## 35. gl691

- `rom_start` 后仍然发 36×0x80 的 autobaud，再读应用数据；
- `ssi_stream_read_cmd` 以**第一次读到的长度**为准；第二次长度为 0 时不再丢弃，只有它更小且非 0 时才缩短。

## 36. gl691 的日志（`logs/usb-console-gps691b.txt`）——应用的数据被解码

```
gps: app: RPC 21, 505 bytes: f7 01 02 00 f3 01 03 f0 01 "PD: UT 3\nCPUART Send MSG++..."
gps: app: RPC 21, 31 bytes:  1d 00 02 00 19 00 03 16 00 "MCU Init is done ~ !!\0"
gps: app: RPC 21, 228 bytes: e2 00 02 00 de 00 03 db 00 "Add_First 1 1\nadd_AD_AR ...SSP_Gyro..."
gps: app: RPC 21, 365 bytes: 6b 01 02 00 67 01 03 64 01 "Sensor_Algo => ..."
```

- 这些是 **BBD 的 sensor 消息**，格式 `[u16 len][u16 0x0002][u16 len][u8 0x03][u16 len][text]`；
- `MCU Init is done` 说明应用初始化完成；其后是传感器算法与 CPUART 的日志；
- RPC 0x21 与 Scion 在 S9 上读到的 `IRpcSensorResponse_Data`（0x21）一致，S10 的 BBD RPC 编号与 S9 相同。

## 37. 下一步：GNSS 的 RPC

Scion 的 S9 逆向（`docs/gnss.md`）读出了 lhd 的 GNSS RPC 与 MEIF 协议，S10 用同一颗 BCM4775、同一套 lhd/gpsd：

| RPC | 方向 | lhd 的名字 | 编码 |
|---|---|---|---|
| 0x1C | AP→芯片 | `Start(bool)` | `[u8 on]`，可靠 |
| 0x1E | AP→芯片 | `TxNavigation::Data` | `[u16 n][n bytes]`，gpsd 的 MEIF 流 |
| 0x1F | 芯片→AP | `RxNavigation` | `[u16 n][n bytes]` |
| 0x38 | 芯片→AP | `GnssControl` | `[u16 n][text][u8]`，`$pglirm,...` |
| 0x34 | AP→芯片 | `SetPinMuxing` | `[u8 pin][u8 mode]`，`[17][1]` 外部 LNA |

- MEIF 帧：`[u16 id][u16 len][u16 serial][payload][u16 sum]`，外层 `A5 93` + 帧 + `A5 68`（帧内 0xA5 双写）。
- gpsd 是 AP 侧的定位引擎，芯片是测量引擎；`CONTROL(RESET)`（MEIF id 3, state 0）会启动 ME，但 Scion 见过它
  触发 `rpc_engine.cpp:222` 断言，必须精确构造。
- gl692 先做保守探测：应用启动后发 **RPC 0x1C `[1]`**（lhd 在 gpsd 打开时发的第一件事），读 2 秒，
  0x1C/0x1E/0x1F/0x38 的 RPC 不受日志上限限制、总是打印。

## 38. gl692 的日志（`logs/usb-console-gps692.txt`）

```
gps: ROM: all 486 writes sent; starting it at 00800161
gps: ROM: the application is running; reading its frames
gps: ROM: application: nothing (last status 15, length 128, HOST_REQ 1, MCU_RESP 1)
gps: GNSS: RPC 0x1C Start(1) not acknowledged
```

- 固件与启动都正常；应用在这次 3 秒的读取窗口里还没开始发数据（`last status 15, length 128` 但无完整包）。
- RPC 0x1C 没被 ACK，与应用尚未完成初始化一致（gl691 时应用启动后立即就有日志）。

## 39. gl693

- 应用启动后先等 500 ms，然后最多 5 轮「36×0x80 autobaud + 读 2 秒」，读到数据即停；
- 再发 RPC 0x1C Start(1)，读 2 秒；读缓冲扩到 1100 字节（0x1F 的 MEIF 帧可能更大）。

## 40. gl693 的日志（`logs/usb-console-gps693.txt`）

```
gps: ROM: the application is running; reading its frames (round 1)
gps: ROM: application: nothing (last status 15, length 128, ...)
...
gps: ROM: application: nothing (last status 15, length 128, ...)
gps: ROM: the application is running; reading its frames (round 5)
gps: ROM: application: nothing (last status 15, length 1632, ...)
```

- 芯片在第 5 轮报告**一次有 1632 字节**；read 缓冲只有 1100、SSI 帧缓冲 1200，`len > max` 把整帧丢了。
- 前 4 轮的 128 字节小于一个完整 TL 包，解析不出东西。

## 41. gl694

- `ssi_txbuf`/`ssi_rxbuf` 与 `ssi_tl_read` 的读缓冲都扩到 **4096 字节**，1632 字节这样的一批数据能完整读入再解析。

## 42. gl694 的日志（`logs/usb-console-gps694.txt`）——应用数据完整、Start 被确认

```
round 1: 8 packets, 8 RPCs logged
  RPC 21, 505 bytes: ... "PD: UT 3..."        (以及另外 7 个 RPC)
ROM: the application's RPCs above: 8 packets, 8 RPCs logged
GNSS: RPC 0x1C Start(1) acknowledged
GNSS: 1 packets read after Start
```

- 4096 的读缓冲让 1632 字节的一批数据完整进入 TL 解析，一次读出 8 个 RPC；
- RPC 0x1C `Start(1)` 被应用确认；之后只多了一个 CPUART 日志，还没有 `$pglirm` 或导航数据。

## 43. gl695

- 在 0x1C 之后按 Scion 的 S9 验证过的格式发 **RPC 0x401 `GnssPvtDebugRequest("gnss_start")`**：
  `[u16 n][text + NUL][u8 0]`（Scion 提醒过：少尾部 u8 会让芯片断言）；
- 之后读 5 秒，`0x38`（`$pglirm,...`）与 `0x1F`（导航数据）会打印出来。

## 44. gl695 的日志（`logs/usb-console-gps695.txt`）——GNSS 引擎应答

```
gps: GNSS: RPC 0x1C Start(1) acknowledged
gps: GNSS: RPC 0x401 gnss_start acknowledged
gps: app: RPC 38, 67 bytes: 40 00 24 70 67 6c 69 72 6d 2c ... |@.$pglirm,req_breadcrumb,pvtOnChip,periodSec,36000,batchOpti|
gps: GNSS: 10 packets read after gnss_start
```

- `RPC 0x1C`（lhd 的 `Start`）与 `RPC 0x401`（`GnssPvtDebugRequest("gnss_start")`）都被应用确认；
- 芯片随即用 **RPC 0x38 `GnssControl`** 回 `$pglirm,req_breadcrumb,pvtOnChip,periodSec,36000,batchOption,...`——
  与 Scion 在 S9 上记录的“Android lhd 收到的第一个 GNSS 响应”一致；
- 这是芯片请主机（lhd/gpsd）启动 on-chip PVT（breadcrumb）的握手。

**至此：ROM → 应用固件 → BBD RPC → GNSS 引擎启动 → `$pglirm` 握手全部打通。**
剩下的是 MEIF：按 gpsd 的方式回复 `$pglirm`（MEIF 0x8183/0x818E 等）或走 lhd 的测量引擎路径。

## 45. gl696

- 实现 MEIF 发送（`meif_send`）：`[u16 id][u16 len][u16 serial][payload][u16 sum]`，外层 `A5 93` + 帧 + `A5 68`
  （帧内 0xA5 双写），放进 RPC 0x1E `[u16 n][bytes]` 的可靠包；
- 回应 `$pglirm`：先发 `0x8183`（MicroNav 配置，flags 17），再发 `0x818E`（batching 请求，id 1、周期 1 s），
  读 8 秒看芯片是否 ACK、是否进入测量（0x1F）。

## 46. gl696 的日志（`logs/usb-console-gps696.txt`）

```
GNSS: RPC 0x401 gnss_start acknowledged
GNSS: 13 packets read after gnss_start
GNSS: MEIF 0x8183 (MicroNav config) sent
GNSS: MEIF 0x818E (batching, 1 s) sent
GNSS: 8 packets read after MEIF
```

- 两个 MEIF 都被可靠包确认，但之后没有 0x1F 的 MEIF 回复（8 个包是应用自己的 0x21 日志）；
- 与 Scion 的 S9 结论一致：**没有 CONTROL(RESET)，测量引擎没有加载，后面的 MEIF 被忽略**。

## 47. gl697

- 先发 **MEIF CONTROL(RESET)**（id 3，state 0），读 3 秒，等芯片的 STATE_REPORT（`a5 93 04 ...`）；
- 再发 CONFIG_GET（count 7、参数 1/2/3/5/8/9/10），读 3 秒，等 CONFIG_VALUES；
- 然后才是 0x8183/0x818E。

## 48. gl697 的日志（`logs/usb-console-gps697.txt`）——MEIF 双向打通

```
app: RPC 1f, 14 bytes: 0c 00 a5 93 00 00 06 00 01 01 08 00 a5 68        ← MEIF ACK
GNSS: MEIF CONTROL(RESET) sent
app: RPC 1f, 28 bytes: 1a 00 a5 93 04 00 14 00 01 00 ... a5 68          ← STATE_REPORT (id 4)
GNSS: MEIF CONFIG_GET sent
app: RPC 1f, 16 bytes: 0e 00 a5 93 01 00 08 00 02 00 00 02 0d 00 a5 68  ← NACK, serial 2
```

- MEIF 的帧、ACK、**STATE_REPORT**（id 4）都出来了，RESET 被接受；
- CONFIG_GET 被 NACK，serial 是 2。Scion 的 S9 结论：**RESET 后 MEIF 的 serial 从 1 重新开始**，
  发 CONFIG_GET 时要用 serial 1。

另：S10 的固件 `bcm4775_patch.bin` 里带有 ESW 字符串
（`esw3_dev:4775_B0@292538`、`Update PikeRfMode/LnaMask`、"Overlay was not retained!"），
与 S9 的 star patch 不同，S10 的 r_os 固件自带 Pike ESW。

## 49. gl698

- RESET 后把 MEIF serial 重置为 1：CONFIG_GET 用 serial 1，IDLE（state 4）用 serial 2；
- 0x8183/0x818E 用 serial 3/4。

## 50. gl698 的日志（`logs/usb-console-gps698.txt`）——CONFIG_VALUES 收到

```
app: RPC 1f, 160 bytes: 9e 00 a5 93 08 00 98 00 02 01 07 00 01 00 40 00 01 00 02 00 ...
GNSS: MEIF CONFIG_GET (serial 2) sent
app: RPC 1f ... 0e 00 a5 93 01 00 08 00 03 01 00 03 10 00 a5 68   ← 0x8183 后 NACK
app: RPC 1f ... 0e 00 a5 93 01 00 08 00 04 01 00 04 12 00 a5 68   ← 0x818E 后 NACK
```

- serial 重置生效，CONFIG_GET 被接受，芯片回 **CONFIG_VALUES（id 8，152 字节）**，说明 MEIF 的配置通道正常；
- IDLE 有回应（1 个包），0x8183/0x818E 仍被 NACK。按 Scion 的 build 33 序列，缺的是
  **SW_UPLOAD `esw_ctrl:1,1,0;`**——让 ME 加载 ESW。

## 51. gl699

- RESET 后加 **MEIF SW_UPLOAD**（id 0x10，`[u16 type 0x8000][u32 0][text][pad 4]`）：
  `lte_band_13:0;esw_ctrl:1,1,0;`；
- 顺序：RESET(serial 1) → SW_UPLOAD(serial 1) → CONFIG_GET(serial 2) → IDLE(serial 3) →
  0x8183(serial 4) → 0x818E(serial 5)；
- 0x1F 的 hex 打印扩到 80 字节，看完整的 CONFIG_VALUES。

## 52. gl699 的日志（`logs/usb-console-gps699.txt`）——SW_UPLOAD 被确认

```
app: RPC 1f ... a5 93 00 00 06 00 02 01 09 00 a5 68        ← SW_UPLOAD 的 MEIF ACK
GNSS: MEIF SW_UPLOAD esw_ctrl:1,1,0 sent
app: RPC 1f ... a5 93 08 00 98 00 03 02 07 00 01 00 40 00 ...  ← CONFIG_VALUES
GNSS: 3 packets after CONFIG_GET
GNSS: 2 packets after IDLE
GNSS: MEIF 0x818E (batching, 1 s) sent
app: RPC 1f ... a5 93 01 00 08 00 04 02 00 05 14 00 a5 68  ← NACK，serial 5
```

- `esw_ctrl:1,1,0` 被 MEIF ACK，CONFIG_VALUES 正常；
- 但日志里**没有 `MEIF 0x8183 sent`**：它的可靠包没被确认，`meif_send` 静默返回 false；
- 0x818E 的 serial 于是跳到 5，芯片按 serial 不连续 NACK（payload `00 05`：reason 0、serial 5）。

## 53. gl700

- `0x8183` 失败时打印并重发一次；
- 补上 gpsd 的 **CONFIG_SET**（7 个子块、86 字节，Scion 的 S9 读出值），serial 3；
- 顺序：RESET(1) → SW_UPLOAD(1) → CONFIG_GET(2) → CONFIG_SET(3) → IDLE(4) → 0x8183(5) → 0x818E(6)。

## 54. gl699 的 MEIF 结果（`logs/usb-console-gps699-boot.txt`）——baseband 没响应

```
app: RPC 1f, 54 bytes: 34 00 a5 93 02 00 2e 00 ... "GPS BB not responding -- ERR"
app: RPC 1f, 28 bytes: 1a 00 a5 93 04 00 14 00 05 05 01 00 09 00 ...   ← STATE_REPORT SETUP→ERROR
```

- MEIF 的 ACK、STATE_REPORT（RESET→SETUP）、CONFIG_VALUES、SW_UPLOAD 全部正常；
- IDLE 时 ME 回 **MEIF ERROR（id 2）`GPS BB not responding -- ERR`**，状态 SETUP→ERROR；
- 与 Scion 的 S9 完全一致：测量引擎（ME）在跑，但底下的 **baseband（ESW）没有启动**。

## 55. S10 的 ESW（从 gpsd.bin 提取）

`gpsd.bin` 的 `.gnu_debugdata` 给出符号 `a4775_B0_ImageSegments` = 0x77fa78，4 段：

| baseband 地址 | 大小 | 文件 |
|---|---|---|
| `0x5fdf0` | 528 | `drivers/gnss/bcm4775_esw_seg0.bin` |
| `0x78000` | 25844 | `bcm4775_esw_seg1.bin` |
| `0x40000` | 117480 | `bcm4775_esw_seg2.bin` |
| `0x60000` | 69136 | `bcm4775_esw_seg3.bin` |

合计 **213 KB**。S9 的旧 ESW（`@292538`）只有 2 段 26 KB，S10 的 `@394878` 带完整 baseband
（`0x40000`/`0x60000`），这就是 `GPS BB not responding` 的原因。

## 56. gl701

- 发 **MEIF CONTROL(PASSTHROUGH)**（state 10）；
- 再发 **MEIF PASS_THRU（0x8002）** 的 bri autobaud（16×0x80）；
- 看 baseband 是否应答（PASSTHROUGH 的 STATE_REPORT、bri 的回包）。

## 57. gl701 的日志（`logs/usb-console-gps701.txt`）

```
GNSS: MEIF CONFIG_SET (serial 3) sent
app: RPC 1f ... a5 93 00 00 06 00 04 03 0d 00 a5 68     ← CONFIG_SET ACK
GNSS: 3 packets after PASSTHROUGH
GNSS: bri autobaud (16 x 0x80) sent
app: RPC 1f ... a5 93 02 00 12 00 05 04 07 10 02 80 ...  ← MEIF ERROR (id 2)
```

- CONFIG_SET 被 ACK；**PASSTHROUGH 没有 STATE_REPORT**，ME 没进入 passthrough；
- autobaud 的 PASS_THRU 被回 MEIF ERROR；
- 原因：Scion 的成功序列是 **RESET 后直接 PASSTHROUGH**，中间不做配置；我们的
  SW_UPLOAD/CONFIG_GET/CONFIG_SET 让 ME 处于过渡状态，PASSTHROUGH 被忽略。

## 58. gl702

- RESET(serial 1) → 等 1 秒 → **PASSTHROUGH(serial 2)** → 等 2 秒 → bri autobaud(serial 1) → 等 2 秒；
- 去掉中间所有配置（SW_UPLOAD/CONFIG_GET/CONFIG_SET 留到 ESW 加载之后、IDLE 之前）。

## 60. gl702 的日志（`logs/usb-console-gps702.txt`）——PASSTHROUGH 成功

```
RPC 1f ... a5 93 04 00 14 00 01 ...              ← STATE_REPORT (RESET)
GNSS: MEIF CONTROL(PASSTHROUGH) sent
RPC 1f ... a5 93 00 00 06 00 02 00 08 00 ...     ← ACK
RPC 1f ... a5 93 04 00 14 00 01 00 00 00 0a 00 ... ← STATE_REPORT SETUP→PASSTHROUGH
GNSS: bri autobaud (16 x 0x80) sent
```

- **CONTROL(PASSTHROUGH) → ACK + STATE_REPORT `01 → 0a`（SETUP → PASSTHROUGH）**，通道打开；
- bri autobaud 没有回包，与 Scion 的记录一致（autobaud 本身不应答）。

## 61. gl703

- PASSTHROUGH 之后按 bri 协议发 **hardware flow control**（`ff 00 fd 0f 01 33 0e 10 fc`）和
  **HW version 读**（`ff 00 fd 09 00 00 00 c0 fc`）；
- 期望 flow control 回 echo、version 回 `fe 00 fd x9 ...`（0x3000000F）。

## 62. gl703 的日志（`logs/usb-console-gps703.txt`）——baseband 应答

```
app: RPC 1f ... a5 93 02 80 ... fe 00 fd 0f 01 33 0e 10 fc              ← flow control echo
app: RPC 1f ... a5 93 02 80 ... fe 00 fd 09 00 00 00 c0 0f 00 00 30 fc  ← HW version 0x3000000F
```

- flow control echo `01 33 0e 10` 与 HW version **`0x3000000F`**（Pike ASIC）与 Scion 的 S9 逐字节一致；
- baseband（ESW 引导 ROM）在 PASSTHROUGH 下确实应答，通道完全打开。

## 63. gl704

- 实现 bri 收发状态机：`meif_rx` 从 RPC 0x1F 的 MEIF `0x8002` 帧里解出 baseband 数据（去 `a5 93`/`a5 68`
  与 A5 双写），`bri_xfer` 发请求并等指定字节数；
- flow control、HW version 改为真正的 bri 事务；
- 加 **debug register 0xC0000A54** 读（bit 2 = debugger；clear 表示 ESW 加载通道可用）。

## 64. gl704 的日志（`logs/usb-console-gps704.txt`）

```
bri flow control echo: 01 33 0e 10
bri HW version: 3000000f
bri debug register: 00000000 (debugger clear)
```

- bri 事务层（`meif_rx` + `bri_xfer`）工作正常；
- **debug register = 0，debugger clear**：ESW 加载通道开放。

## 65. gl705

- 把 4 段 ESW（212988 字节）编进内核：`hakios.bcm_gps_esw.h`（1.29 MB），`drivers/map` 里加上；
- `bri_esw_load()`：每块 1020 字节（`fe <words-1> fd 4c <addr> <data> fc`），再用
  `fe 00 fd 4a <addr> <u16 size> fc` 读回 24 位和与 CRC-8（0x4D、MSB first、初值 0）比对；
- 全部段完成后发 **GetOutOfLegacy**（`ff 00 fd 05 55 aa 00 ff fc`），读 ESW 的 `e0 ...` 启动包。

## 66. gl705 的日志（`logs/usb-console-gps705.txt`）——缓冲溢出导致内核崩溃

- `bri debug register: 00000000` 之后没有 `ESW seg 0`，串口出现 **COM6 lost → 重新打开**，系统重启后
  又跑了一次 probe：**内核在第一条 ESW 写入时崩溃**。
- 原因：`meif_send()` 的 `msg[160]` 只够小消息；ESW 块是 1029 字节的 PASS_THRU，`len = 6 + 1032 = 1038`
  直接把栈缓冲写爆，内核崩溃。

## 67. gl706

- `meif_send()` 的 `msg/frame/body/pay` 改为 **static** 的 1200/2600/2700/2800 字节（能容纳 1038 字节消息及
  最坏两倍的 A5 转义），不再用 160/400 的栈缓冲。

## 68. gl706 的日志（`logs/usb-console-gps706.txt`）——1020 字节块越过 TL 上限

```
gps: GNSS: ESW seg 0 (528 bytes) written
gps: GNSS: ESW seg 1 +0: the write frame not sent
```

- seg 0（528 字节）的写入与 CRC 都成功，seg 1 第一块（1020 字节）根本没发出去；
- 原因：`meif_send()` 的 RPC 0x1E payload = RPC 头 3 + `[u16 n]` 2 + A5 转义后的 MEIF 帧（1020 块时约
  1040 + A5 个数）；`shub_tl_build()` 在 `size > SHUB_TL_MAX (1100)` 时直接返回 0，`tl_send_reliable()`
  立即 false。528 字节块约 550 字节，所以过关；1020 块在 seg 1 开头 A5 稍多就越界。
- 注意这不是总线错误：`shub_tl_build()` 连帧都没做，SSI 上没有任何流量。

## 69. gl707

- ESW 块 1020 → **768 字节**（转义后约 790 字节，余量 300 以上）；
- `meif_send()` 发送前检查 `k > SHUB_TL_MAX`，越界时打印 payload/转义/TL 三个长度再失败；
- 每块写前 `ssi_tl_read("esw", 30)` 排空引擎的 RPC 0x21 日志流（写后芯片忙着发日志会让 SSI 忙）；
- `meif_passthru()` 的 body 和 `bri_esw_load()` 的 req 改 static，每 32 块打一次进度。

## 70. gl707 的日志（`logs/usb-console-gps707.txt`）——seg 0/1 全过，seg 2 +19200 超时

```
gps: GNSS: ESW seg 0 (528 bytes) written
gps: GNSS: ESW seg 1 (25844 bytes) written
gps: GNSS: ESW seg 2 +19200: the write frame not sent
```

- **768 字节块可行**：seg 0 和整个 seg 1（34 块）写入 + CRC 全通过；
- seg 2 第 25 块（+19200 = 0x44b00）失败，日志里**没有** `over the ... maximum`，所以不是长度问题；
- 失败是 `tl_send_reliable()` 在 6 × 300 ms 内没等到这个块的 RELIABLE_ACK：768 字节块的写入在
  0x44b00 附近比小 RPC 慢（该区域可能是慢速内存/flash 相关窗口）。

## 71. gl708

- `tl_send_reliable()` 拆出 `tl_send_reliable_ms(payload, size, ack_ms)`，ESW 块用 **1200 ms**；
- ESW 块写失败后**整块重试 2 次**（delay 20 ms + 排空 RX；block write 同地址同数据幂等）；
- CRC 查询无应答也重试 2 次；
- `bri_xfer()` 的请求发送也用 1200 ms 超时（CRC 查询紧跟在大块写之后，芯片可能还忙）。

## 72. gl708 的日志（`logs/usb-console-gps708.txt`）——ESW 全部写入成功

```
ESW seg 0 (528 bytes) written
ESW seg 1 (25844 bytes) written
ESW seg 2 (117480 bytes) written
ESW seg 3 (69136 bytes) written
ESW loaded; GetOutOfLegacy sent
1 packets after GetOutOfLegacy
```

- 213 KB ESW 四段全部写入且每块 24 位和 + CRC-8 校验通过；
- GetOutOfLegacy 之后 baseband 回了 **17 字节 ESW 启动包**（与 Scion 的 S9 逐字节一致）：
  `e0 00 00 00 07 10 02 01 84 03 30 00 00 0f a9 e0 01`；
- 之后 `gnss: nothing` 是正常的：baseband 已离开 legacy，在等 ME 的控制。

## 73. gl709

- ESW 成功后追加交接序列（Scion 的 S9 顺序，文档 "Handover to the on-chip engine works"）：
  1. `CONTROL(RESET)`：baseband 回 boot ROM，但 RAM 保留 overlay（retain）；
  2. `SW_UPLOAD` `lte_band_13:0;esw_ctrl:1,1,0;`（retain, load, 无动态电源），serial **1**；
  3. `CONTROL(IDLE)`，serial **2**（RESET 后 serial 从 1 重新连续计数）；
- 预期：STATE_REPORT **SETUP → IDLE**，之后才能 ON。

## 74. gl709 的日志（`logs/usb-console-gps709.txt`）——RESET #2 成功，SW_UPLOAD 撞上 baseband 重启

- ESW 四段再次全部写入成功，GetOutOfLegacy 收到 `e0 ...`（17 字节）；
- 第二次 RESET：**TL ACK + MEIF ACK（id 0）+ STATE_REPORT `RESET → SETUP`**（serial 1，旧状态 0、新状态 1）；
- SW_UPLOAD 和 IDLE 都**没有**等到传输层 ACK，日志没有 `sent`；
- 证据：`ROM: meif: nothing (last status 00, length 0, HOST_REQ 0, MCU_RESP 0)` —— **MCU_RESP = 0**：
  RESET 后 ME 在重新初始化 baseband（它自己再走一遍 bri 验证 ESW），这期间 SPI 写入被丢弃，
  SW_UPLOAD 的 6 × 300 ms 重试全落在这个窗口；
- 之后芯片恢复（继续发 RPC 0x21 sensor algo 日志），说明 ME 本身活着。

## 75. gl710

- `meif_send_ms()` 发送前 `mcu_ready(3000)`：MCU_RESP 低时先等它恢复（超时打印）；
- 第二次 RESET 后等 `mcu_ready(5000)` + 0.5 s，再发 SW_UPLOAD；
- SW_UPLOAD 与 IDLE 的 ACK 超时用 **1200 ms**，失败会打印 `not acknowledged`（不再静默）。

## 76. gl710 的日志（`logs/usb-console-gps710.txt`）——SW_UPLOAD 成功，IDLE 又撞上 baseband 重启

- ESW 四段写入成功，GetOutOfLegacy 后 4 个包（含 `e0 ...`）；
- 第二次 RESET：ACK + STATE_REPORT `RESET → SETUP`；
- **SW_UPLOAD 成功**：`SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0; sent (serial 1)`，随后 MEIF ACK
  `0c 00 a5 93 00 00 06 00 02 01 09 00 a5 68`；
- 然后 `MEIF 0x3: MCU_RESP stayed low for 3 s`：**esw_ctrl 的 Load 位让 ME 开始带起 baseband**
  （它又走一遍 bri），MCU_RESP 拉低数秒，IDLE 再次发在窗口里、没有 ACK。

## 77. gl711

- SW_UPLOAD 后 `mcu_ready(15000)` 等 baseband 起来，再 delay 1 s；
- IDLE 最多重试 6 次（每次前等 MCU_RESP、500 ms 间隔，ACK 超时 1500 ms）；
- IDLE 后读 8 秒，等 STATE_REPORT。

## 78. gl711 的日志（`logs/usb-console-gps711.txt`）——只等引脚会让芯片卡住

- ESW 写入成功，第二次 RESET 的 ACK + STATE_REPORT（RESET → SETUP）都到了；
- 但随后 `MCU_RESP still low after the second RESET`，并且之后 20+ 秒一直是
  `MEIF 0x3: MCU_RESP stayed low for 3 s`，SW_UPLOAD/IDLE 全部失败；
- 对比 gl710：同样 RESET #2 后，SW_UPLOAD 直接发（`tl_send_reliable` 期间持续读 SPI）就成功；
- 结论：MCU_RESP 低时芯片是在等主机读走它的数据，`mcu_ready` 只读引脚、不读 SPI，芯片就卡在那里。

## 79. gl712

- `mcu_ready()` 等待时也读 SSI（`ssi_stream_read_cmd` + `tl_feed("mcu", ...)`），排空 RX 的同时等 MCU_RESP；
- 其余沿用 gl711 的 SW_UPLOAD/IDLE 时序。

## 80. gl712 的日志（`logs/usb-console-gps712-b.txt`）——交接全走通，ME 报 "GPS BB not responding"

```
ESW seg 0/1/2/3 written
ESW loaded; GetOutOfLegacy sent
MEIF CONTROL(RESET) #2 sent
SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0; sent (serial 1)
MEIF CONTROL(IDLE) sent (serial 2)
```

- **整个交接序列第一次全部被接受**：SW_UPLOAD（serial 1）和 IDLE（serial 2）都有传输层 ACK；
- IDLE 之后 ME 发来 **ERROR（id 2）**：文本 `GPS BB not responding -- ERR`，随后 STATE_REPORT
  **SETUP → ERROR（9）**；
- 与 Scion 的 S9 在 ESW 不对时的现象相同：IDLE 被接受，但 baseband 没有响应 ME。

## 81. gl713

- 加 `meif_logging_on()`：CONFIG_SET（id 6）的 0x8001 logging 子块（`[count 1][0x8001][16][priority]
  [0][0xffffffff][0]`，MEIF len 24），打开 ME 自己的日志（GlMe/GlMeSrd 行）；
- IDLE 改用 serial 3（S9 的顺序：SW_UPLOAD 1、logging 2、IDLE 3）；
- IDLE 后读 15 秒，让 ME 的日志和 STATE_REPORT 都出来。

## 82. gl713 的日志：RESET #2 又是 20 秒 MCU_RESP 低

- ESW 四段写入成功，GetOutOfLegacy 后 1 个包；
- 第二次 RESET 后 2 个包（ACK + STATE_REPORT），然后 `MCU_RESP still low`，SW_UPLOAD/CONFIG_SET/IDLE
  全部失败；
- gl710/712 成功、gl709/711/713 失败：**RESET #2 的时机决定后续**，约一半概率。GetOutOfLegacy 的 `e0`
  只是 ESW 的第一包，baseband 完全起来还需要时间；RESET 撞在启动中间就把 ME 卡住。

## 83. gl714

- GetOutOfLegacy 后多等 2 秒；
- RESET #2 变成最多 3 轮：发 RESET、读 2 秒、`mcu_ready(8000)` 等 MCU_RESP，不回来就再 RESET；
- SW_UPLOAD（serial 1）、logging（serial 2）、IDLE（serial 3）不变。

## 84. gl714 的日志：RESET #2 三次，MCU_RESP 一直低

- ESW 四段写入成功，GetOutOfLegacy 后 1 个包；
- RESET #2 收到 ACK + STATE_REPORT（RESET → SETUP），之后 `0 packets`、`HOST_REQ 0, MCU_RESP 0`；
- 重发 RESET 两次也没有任何回应；
- 规律：**RESET 后读到 4 个包（芯片继续发 RPC 0x21）的 gl710/712 成功；只读到 2 个包的
  gl709/711/713/714 全卡死**。失败案例都在 RESET 后立刻持续读 SPI，可能打断了 ME 对 baseband 的
  重新初始化。

## 85. gl715

- RESET #2 发出后**安静等 3 秒**（不读 SPI），再读 2 秒应答、`mcu_ready(8000)` 检查 MCU_RESP；
- 不回来才重发 RESET（最多 3 轮）。

## 86. gl715 的日志：又卡在 RESET #2

- ESW 四段写入成功，e0 启动包正常；
- RESET #2 后 2 个包（ACK + STATE_REPORT），MCU_RESP 一直低，重试 3 次都无回应，SW_UPLOAD/IDLE 全失败；
- 安静等待没有改变结果：问题不在主机读 SPI 的干扰。

## 87. 新的根因假设：ESW 段数

- 我们的 ESW 来自 S10 gpsd 的 4 段（0x5fdf0 528、0x78000 25844、0x40000 117480、0x60000 69136，共 213 KB）；
- **S9 的 ESW 只有两段**（0x5fdf0 528、0x78000 25844）+ 12 字节 stub @0x5fff0，我们的 seg0 已经覆盖 0x5fff0；
- 也就是说 seg0/seg1 的大小与 S9 完全一致，seg2/seg3 是 S10 构建的扩展区域；
- S9 的 ME 固件在 RESET 后的 bri 校验很可能不接受 0x40000/0x60000 的额外数据，于是 baseband 起不来
  （MCU_RESP 卡低、IDLE 报 "GPS BB not responding"）。

## 88. gl716

- `bri_esw_load()` 只写 **seg0 + seg1**（S9 的 26 KB 布局），seg2/seg3 留在头文件里不用；
- 其余交接流程不变（RESET → SW_UPLOAD → logging → IDLE）。

## 89. gl716 的日志：seg1 +10752 的 CRC 查询三次无应答

- seg0 写入成功，seg1 写到 +10752（第 15 块）时 `no CRC answer (0 bytes, 3 tries)`；
- 这次不是布局问题（seg1 之前 4 段时代全部能写）：芯片的 bri 侧偶尔丢一整个块或丢应答，
  S9 的文档也提过 "about one read in 200 goes unanswered"。

## 90. gl717

- ESW 块处理改成**整块轮次重试**：每轮「写块（3 次尝试）+ CRC 查询（3 次尝试）+ 比对」，
  失败则等 50 ms、排空 RX 后重来，最多 4 轮；
- 地址/和/CRC 不符也算失败，重写该块（块写同地址同数据，幂等）。

## 91. gl717 的日志：ESW 写完，RESET #2 仍卡在 MCU_RESP

- `ESW seg 1 (25844 bytes) written`、GetOutOfLegacy、e0 都在，说明写入稳定；
- RESET #2 后 2 个包，MCU_RESP 一直低，重发两次 RESET 也没救回，SW_UPLOAD/IDLE 全失败。

## 92. 关键差异：0x5fff0 的 12 字节 stub 变体

- 我们 seg0 在 0x5fff0 处是 `00 00 00 00 00 00 00 00 00 00 00 01`（第一变体）；
- Scion 在 S9 上**加载成功**的命令最后还写了第二变体
  `00 00 00 00 00 00 00 03 00 00 00 01` 到 0x5fff0，覆盖 seg0 的内容（由 patch loader 的
  retention/jump flag 选择）；
- 第一变体没有 0x03 标志，baseband 复位后可能不肯跳进 overlay，ME 的 bri 验证失败 → baseband 不响应。

## 93. gl718

- seg0 + seg1 写完后，**在 0x5fff0 覆盖写 12 字节的第二变体 stub**，再发 GetOutOfLegacy；
- stub 写完后用 bri 的 block check 读回和与 CRC 并打印，确认写入无误。

## 94. gl718 的日志：stub 写对了，RESET 还是卡

- `ESW stub at 5fff0: sum 000004 (want 04), crc 9e (want 9e)` —— stub 内容正确写入；
- e0 启动包正常，RESET #2 的 ACK + STATE_REPORT 也到了，之后 MCU_RESP 又低，重发 RESET 无效；
- 说明 0x5fff0 的 stub 不是根因。

## 95. 漏掉的 bri 寄存器写

Scion 的 bri 清单里，gpsd rodata 还有两条我们没发的消息：

- `fe 00 fd 43 6c 00 00 c0 07 00 00 00 fc`：写 **0xC000006C = 7**（retain/overlay 控制）；
- `fe 01 fd 43 30 01 00 c0 01 00 80 80 80 80 80 80 fc`：写 **0xC0000130**（硬件 flow control 门限）。

缺少 0xC000006C 的写，baseband 在 RESET 时可能不保留 RAM 里的 ESW overlay，ME 的 bri 校验读不到版本，
baseband 便不再响应（"GPS BB not responding" / MCU_RESP 卡低）。

## 96. gl719

- flow control echo 之后补发 0xC0000130 的 8 字节写；
- ESW + stub 写完后发 **0xC000006C = 7**（3 次尝试），再 GetOutOfLegacy。

## 97. gl719 的日志：SW_UPLOAD 成功，但 esw_ctrl 的 Load=1 让 ME 卡住

```
bri write C000006C <- 7 (retain/overlay) sent
ESW loaded; GetOutOfLegacy sent  (3 packets)
MEIF CONTROL(RESET) #2 sent      (3 packets)
SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0; sent (serial 1)   ← 成功
MEIF 0x6: MCU_RESP stayed low for 3 s
CONFIG_SET logging not acknowledged (serial 2)
```

- SW_UPLOAD 被接受（serial 1 ACK），但随后 MCU_RESP 拉低、再也不回来；
- `esw_ctrl:1,1,0` 的 **Load=1** 让 ME 去"加载 ESW"；Scion 已确认 hub patch **没有 ESW 镜像**
  （load 分支被移除），ME 尝试加载时无镜像可用，卡住。

## 98. gl720

- `esw_ctrl` 改为 **`1,0,0`**：Retain=1（ESW 已保留，不要重新加载）、Load=0、无动态电源；
- 其余交接流程（RESET → SW_UPLOAD → logging → IDLE）不变。

## 99. gl720 的日志：还是卡在 RESET #2

- RESET #2 后 2 个包、MCU_RESP 低，重发 RESET 无效，SW_UPLOAD 根本没发出去；
- 统计：RESET #2 只有 gl710/712/719 三次没卡，其余（gl709/711/713/714/715/716/717/718/720）全卡死；
- RESET #2 的成功率太低，它本身是主要障碍。

## 100. gl721

- **去掉 RESET #2**：ESW 已在 PASSTHROUGH 里启动（`e0`），baseband 正在跑；
- 直接 SW_UPLOAD（`esw_ctrl:1,0,0`）→ logging → IDLE；
- MEIF serial **不再从 1 重新开始**，而是延续 bri 会话的 `bri_serial` 连续计数（不重置就不跳号）。

## 101. gl721 的日志（`logs/usb-console-gps721.txt`）——交接成功，引擎进入 IDLE

```
ESW seg 0/1 written, stub 正确
bri write C000006C <- 7 sent
ESW loaded; GetOutOfLegacy sent  (4 packets)
SW_UPLOAD lte_band_13:0;esw_ctrl:1,0,0; sent
CONFIG_SET logging on sent  → MEIF ACK (id 0)
MEIF CONTROL(IDLE) sent (serial 82)
  → STATE_REPORT（新状态 4 = IDLE）
  → MEIF ASIC (0x15) 消息
```

- **MEIF STATE_REPORT SETUP → IDLE**，紧接着出现 MEIF ASIC (0x15) 消息——与 Scion 的 S9 成功日志
  （"STATE_REPORT SETUP -> IDLE, followed by MEIF ASIC (0x15) messages"）一致；
- 片上 GNSS 引擎（MiniMe + MicroNav）已就绪；
- 关键因素：跳过第二次 RESET、`esw_ctrl:1,0,0`（不空加载 ESW）。

## 102. gl722

- IDLE 之后追加 **CONTROL(ON)**（state 5，serial 继续）；
- 成功则读 20 秒 MEIF，看 STATE_REPORT `IDLE → ON` 与测量/ASIC 数据。

## 103. gl722 的日志：IDLE 确认，ON 被 NACK

```
MEIF CONTROL(IDLE) sent (serial 82)
  → 11 packets: STATE_REPORT（新状态 4）+ MEIF ASIC (0x15)
MEIF CONTROL(ON) sent (serial 83)
  → MEIF NACK（id 1）
```

- IDLE 的 STATE_REPORT（`04 00 ... 04 00`）与 ASIC (0x15) 都到了，IDLE 确认；
- ON 立即收到 NACK：Scion 记录控制处理器在状态转移未完成时 NACK（"Trans in progress"），
  IDLE 的转移可能刚落定、target 未清；也可能 ON 需要先有一组 aiding。

## 104. gl723

- IDLE 后先等 **2 秒**再发 ON；
- ON 失败重试 **4 次**（间隔 1 秒，serial 不变）；
- 仍读 20 秒的 MEIF。

## 105. gl723 的日志：ON 仍被 NACK，但 NACK 说明了原因

```
NACK: id 1, payload `00 53` → reason 0（serial mismatch）, serial 0x53 = 83
```

- CONTROL 消息**不参与 MEIF serial 计数**（Scion：CONTROL messages are not counted）；
- logging 用 81（last=81），IDLE 用 82（不计入，last 仍 81），ON 用 83 → gate 期望 82，NACK；
- 所以 IDLE 与 ON 应该用**同一个 serial**（last+1 = 82）。

## 106. gl724

- IDLE 和 ON 共用 `ctl_serial = bri_serial`（不递增）；
- IDLE 成功后等 2 秒发 ON，失败重试 4 次；
- 之后读 20 秒 MEIF。

## 107. gl724 的日志：ON 用 82 仍 NACK

```
NACK: payload `00 52` → reason 0, serial 0x52 = 82
```

- 82 和 83 都试过、都 NACK，说明 ON 的拒绝不只是 serial 问题；
- 需要对照真实可工作的序列。

## 108. 网络资料（Scion 的 gnssd.md，2026-11-12 的 d8957eb run）

Scion 的 `docs/gnssd.md` 给出**最终可工作的引擎启动序列**（S9，BCM4775）：

```
gc_engine_on(): RESET (serial outside the count), then serials 1-5:
  serial 1: SW_UPLOAD "lte_band_13:0;esw_ctrl:1,1,0;"
  serial 2: gpsd's CONFIG_SET without EXT_OSC
            (six items: 5, 8, 0x8002, 0x8006, 7, 0x8001 logging on)
  serial 3: EXT_LNA (sub-block 25 = 1)
  serial 4: IDLE
  serial 5: ON
  each confirmed by a STATE_REPORT
```

- 与我们的差异：**RESET 后 serial 重新从 1 开始**、**CONTROL 也按顺序数**（IDLE=4、ON=5）、
  **完整 CONFIG_SET**（不只是 logging）、**EXT_LNA 子块**；
- `gnss.md` 也确认 ON 在 S9 上成功：`CONTROL(ON) -> STATE_REPORT IDLE -> ON`；
- 我们跳过 RESET、serial 82、只发 logging，ON 一直被 NACK——状态机走的不是这条验证过的路径。

## 109. gl725

- 复刻 gnssd 的序列：RESET #2（重试 3 轮，等 STATE_REPORT 与 MCU_RESP）→ `bri_serial = 1`；
- serial 1：`SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0;`；
- serial 2：`meif_config_set_full()`（六项：5/8/0x8002/0x8006/7/0x8001 logging）；
- serial 3：`meif_ext_lna()`（子块 25 = 1）；
- serial 4：IDLE；serial 5：ON；
- 之后读 20 秒 MEIF。

## 110. gl725 的日志：序列全部走通，IDLE → ON 成功

```
RESET #2 sent  (3 packets)              ← 这次 RESET 没卡
SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0; sent (serial 1)
CONFIG_SET (six items) sent (serial 2)
EXT_LNA sent (serial 3)
MEIF CONTROL(IDLE) sent (serial 4)  → 7 packets
MEIF CONTROL(ON) sent (serial 5)    → 19 packets
```

- ON 后的第一个 MEIF 包是 **STATE_REPORT：旧状态 4 (IDLE) → 新状态 5 (ON)**：
  `1a 00 a5 93 04 00 14 00 08 05 04 00 05 00 01 00 8c 12 ...` —— 与 Scion 的
  "CONTROL(ON) -> STATE_REPORT IDLE -> ON" 一致；
- ON 之后的 19 个包都是 RPC 0x21 sensor 日志；没有测量数据，因为 ON 只切状态，
  ASIC 仍处于待机（Scion："without a position request, the on-chip request manager does not keep the receiver on"）；
- **关键结论：Scion gnssd 的序列（RESET + serial 1-5 + 完整 CONFIG_SET + EXT_LNA）在 S10 上同样有效。**

## 111. gl726

- ON 成功后再发 **RPC 0x401 `disable_indoor`**（防止 16 秒无卫星后自动下电）和 **`gnss_start`**：
  Scion 确认 "gnss_start with the engine ON gives UpdateOnchipRequest -> Asic On, then LoadMeasEngine"，
  MicroNav 开始全天空搜索，每秒输出 ONCHIP_NMEA；
- 新增 `pvt_text()` 发送任意 PVT 字符串命令；
- `tl_rpcs()` 解析 **hub 日志 RPC 0x19**（`[u16 n][text]`），打印 `GNSS: hub log:` 行，
  ONCHIP_NMEA 就从这里出来；
- ON 之后读 30 秒 MEIF。

## 112. gl726 的日志：RESET #2 失败（概率问题），序列全落空

- GetOutOfLegacy 后**只有 e0 一个包**，`delay(2000)` 后 RESET #2：2 个包、MCU_RESP 一直低，
  三次重试都没回来，后续 SW_UPLOAD/CONFIG_SET/EXT_LNA/IDLE 全部超时；
- 对比 gl725（RESET 成功）：GetOutOfLegacy 后 **3 个包**；
- 结论：**第二次 RESET 只有在 baseband 完成启动后才有效**；固定 2 秒等待靠运气。

## 113. gl727

- GetOutOfLegacy 后不再固定 `delay(2000)`，而是持续读 SSI，直到**流安静 100×10 ms = 1 秒**
  （或累计 40 包/最多 10 秒），确认 baseband 启动完成；
- 打印 `%d packets while the baseband came up (%d ms quiet)` 便于下次判断；
- 之后照旧 RESET #2（重试 3 轮）→ serial 1-5 的完整序列。

## 114. gl727 的日志：安静 1 秒仍只有 e0，RESET 还是卡

- `1 packets after GetOutOfLegacy`、`1 packets while the baseband came up (1000 ms quiet)`；
- RESET #2 后 1 个包、MCU_RESP 低，三次重试无效，序列全失败；
- 安静不等于启动完成：baseband 在包之间会停顿。gl725 的 "3 packets" 里有 2 个是 TL 层包，
  不是 ESW 的消息，所以这个计数也不是可靠的就绪标志。

## 115. gl728

- GetOutOfLegacy 后改为**固定读 10 秒**（100 × `ssi_tl_read("bri", 100)`），再 RESET；
- 打印 `%d packets in the 10 s after GetOutOfLegacy` 便于对比成功/失败两次的差异。

## 116. 三星固件里的实际做法（S10 vendor.img 提取）

从 `vendor.raw`（S10 官方 AP 的 vendor 分区）提取出：

- `/bin/hw/lhd`（276 KB，Broadcom LHD2）与 `/bin/hw/gpsd`（8.3 MB，GLL）；
- `/etc/sensor/lhd.conf`：
  - `LhePinMux=P17=M1`（外部 LNA 引脚）；
  - `LheBbdPacket=/dev/ttyBCM`、`LheAutoBaudDelayMS=10`、`LheMaxMcuResetTries=4`；
- `/etc/gnss/gps.xml`：
  - `FrqPlan="FRQ_PLAN_26MHZ_2PPM_49_152MHZ_300PPB"`（26 MHz TCXO + **49.152 MHz 外部振荡器 300 ppb**）；
  - `RfType="GL_RF_4755_BRCM_EXT_LNA"`、`MultiCarrLnaMask="L1_EXT_ON"`、`RfPathLossDb 5.0`。

对照我们的驱动，缺了三处三星实际做的事：

1. **RPC 0x34 SetPinMuxing `[17][1]`**（lhd 在 LhReady 时发，外部 LNA 的引脚 mux）——我们从未发过；
2. **RPC 0x2B SetLoggingConfig `[1][7][0xffffdfff]`**（lhd 在传输同步后发）——我们也没发；
3. **CONFIG_SET 缺 item 10 EXT_OSC**：gps.xml 有 49.152 MHz/300 ppb 外部振荡器，
   gpsd 真实 CONFIG_SET 会带 item 10 且 item 5 的字节是 7（present），我们用的是 06、六项。

## 117. gl729

- `rom_gnss_start()` 开头补 **RPC 0x34 `[17][1]`** 和 **RPC 0x2B `[1][7][0xffffdfff]`**（照 lhd）；
- `meif_config_set_full()` 改为**七项**：item 5 字节 07、新增 item 10 EXT_OSC
  （`00 00 ee 02 4c 00 01 00` = 49152000 Hz、0.3 ppm、present）。

## 118. gl729 结果

- 开头 **RPC 0x34 `[17][1]`、RPC 0x2B `[1][7][0xffffdfff]` 都 ACK**；ESW seg0/seg1 + stub 写入成功；
- GetOutOfLegacy 后 10 秒共 **8 包**（gl727 是 1 包）：RPC 1f 里收到 MEIF id 0 / id 4，以及
  `Sensor_Gy...`、`Sensor_AC...` 的 368 字节大包——ESW 确实在跑，包数不是就绪标志；
- RESET #2 发出前 ESW 正常报告了 STATE_REPORT：`0→1`（SETUP）、`0→10`（PASSTHROUGH）；
  RESET 一发出它立刻把 MCU_RESP 拉低；3 次重试都是 0 包、RESP 一直低。
- 与 gl725（成功）对比：gl725 在 RESET #2 前也是同样的 `0→1`、`0→10`，RESET 后才多一条
  `0→1`（重新进入 SETUP）。所以**状态序列不是区别**，RESET 本身仍是概率行为；固定等 10 秒没有改变结果。

STATE_REPORT（MEIF id 4，len 0x14）的 payload 结构由此确定：
`[u8 seq][u8 status][u16 old_state][u16 new_state] ...`，例如
`08 05 04 00 05 00 01 00 8c 12` = old 4（IDLE）→ new 5（ON）。

## 119. 三星内核的复位方式（关键）

`drivers/sensorhub/brcm/bbdpl/bbd.c` 的 `bbd_mcu_reset()`：

- 注释原文：**"to fix lhd hang issue, we don't use lhd's control interface to reset mcu"**；
- 开 `CONFIG_LHD_KILLER` 时直接 `send_sig(SIGKILL, lhd)`，由 init 重启 lhd，
  lhd 重新上电、重新下载 patch——**三星的 “MCU reset” 是整个 GPS 子系统冷启动，不是 MEIF 软复位**。

`bbdpl/bcm_gps_spi.c` 的 `bcm477x_hello()`：

- 每次 RX/TX work 前拉高 `MCU_REQ`，等 `MCU_RESP`（最多 100 ms）；
- 期间每 20 ms 把 `MCU_REQ` 拉低 1 ms 再拉高——握手需要**边沿**；
- hello 失败就 `bbd_mcu_reset(true)`（进入上面的冷启动）。

我们之前的 `mcu_ready()` 只等 `MCU_RESP`，从不动 `MCU_REQ`（开机后它一直是高）；ESW 复位后
看不到 hello 边沿，可能就是它一直不把 `MCU_RESP` 拉回来的原因。

## 120. gl730

- `mcu_ready()` 照 `bcm477x_hello()`：等待 `MCU_RESP` 期间每 20 ms 拉低 `MCU_REQ` 1 ms 再拉高；
- RESET #2 后 RESP 回来时打印 `MCU_RESP came back after the second RESET`。

如果抖动仍无效，下一步按三星的做法做**冷启动**（GPS_PWR_EN 低→高、重新 hello、重载
`bcm_sensorhub_a1`、重写 ESW），而不是继续重发 MEIF RESET。

## 121. gl730 结果（启动链全部打通）

`mcu_ready()` 的 MCU_REQ 抖动生效：

- RESET #2 后 `2 packets`，`MCU_RESP came back after the second RESET`（gl726–729 都是永远低）；
- serial 1–5 全部 ACK：SW_UPLOAD、CONFIG_SET、EXT_LNA、IDLE、ON；
- `PVT disable_indoor acknowledged`；
- `PVT gnss_start acknowledged (Asic On, LoadMeasEngine)`。

这是第一次整条链走到 `gnss_start`（gl725 只到 ON）。但之后：

- `0 packets read after MEIF`、`gnss_start` 后 30 秒 0 包、`hub log:` 一条都没有；
- locationd 每次启动都 SIGSEGV（串口日志 `exited due to SIGSEGV`，连续 19 次），
  gnssd 等不到定位请求，`chip_thread` 从未启动（它只在 `chip_want` 时开芯片）。

## 122. gl731

- 照 gnssd/lhd 补 **4 个 hub log facility**：RPC 0x2B `[1][facility][0xffffffff]`，
  facility `0x0e/0x16/0x4f/0x97`（`gnss_chip.c` 的 `gc_log_facility()`）；
- ON 之后补 `pvt_text("enable_log_to_host_LOG_INFO_Overwrite")`；
- CONFIG_SET 的日志字符串改成 “seven items”。

ONCHIP_NMEA 是走这些 facility 的 hub log（RPC 0x19）上来的；gl730 只发了
SetLoggingConfig（`[1][7][0xffffdfff]`），没有开任何一个 facility，所以 ASIC 的文本一条都没有。

## 123. gl731 结果（facility 太早，bri 被打挂）

第一次 boot：`mediaremoted` 的用户态签名检查触发 userspace panic
（`unable to create a validated cs_blob object: 85`、`load code signature error 4`、
`panic: unexpected exec of non-platform binary ... mediaremoted`），与 GPS 无关；gl730 上同一服务正常。

第二次 boot 开机成功，facility 生效：

- `RPC 0x2B log facilities 0e/16/4f/97: 4 of 4 acknowledged`；
- **hub log 第一次出现真实内容**（RPC 0x19）：
  `Flagtail: Startup - Connected to Host (166728)(127904).`、
  `BrcmGnssStart req params : FixIntMs 1000, RptIntMs 1000, MaxFixCnt 10, AccMaskM 50, PwrMode 1, ...`、
  `PvtTask: retrigger pvt_task_wd_timer.` 等。

但 bri 挂了：

```
gps: GNSS: 0 packets after PASSTHROUGH
gps: GNSS: bri flow control: no answer (0 bytes)
gps: GNSS: ESW seg 0 +0: gave up after 4 rounds
```

对照 gl730（未开 facility）bri 正常。这正是 gnssd 注释的
“the hub's log facilities upset its RPC channel early after boot”——它在 boot 后等 3 分钟才碰 facility。

## 124. gl732

- 4 个 facility 从 `rom_gnss_start()`（0x1C 之前、bri/ESW 之前）移到 **ON 之后**：
  `enable_log_to_host` 之后、`disable_indoor` 之前；
- bri/ESW 阶段不再打开任何 facility，避免把 baseband 的 PASSTHROUGH 窗口打挂。

## 125. gl732 结果（引擎真正启动）

- boot 正常，无 panic；
- bri 恢复：PASSTHROUGH 4 包、`flow control echo: 01 33 0e 10`、ESW seg0/seg1 + stub 写入成功；
- RESET #2 成功（`MCU_RESP came back`）、serial 1–5 全 ACK、ON；
- ON 后 facility 4/4 ACK，hub log 出现真正的引擎状态：

```
Broadcom Gnss enabled log to host LogPriorityMask 127.
GlMeImpl::OnDisableIndoorDetection / GlMe_PeIfImpl::OnDisableIndoorDetection
GlOnChipReqMgr::ProcessPowerCycleLogic: MeIfStateOn, MeEngLoaded, Asic On, 1000, 13000.
GlMe_PeIfImpl::SendAsicDacData
```

`MeIfStateOn, MeEngLoaded, Asic On` = 测量引擎已加载、ASIC 已开；`disable_indoor` 实际生效
（OnDisableIndoorDetection），尽管 `PVT gnss_start` 的 ACK 丢了（`not acknowledged`）。
30 秒的读取窗口在卫星/PVT 结果之前就结束了。

## 126. gl733

- ON 之后 `ssi_tl_read("meif")` 从 30 秒延长到 **120 秒**；
- hub log 中含 `$GP/$GN/$GL/$BD/$GA` 或 `NMEA` 的行以 `gps: NMEA:` 前缀打印，便于在启动日志里找。

## 127. gl733 结果（120 秒窗口仍无 NMEA）

- `gps: NMEA:` 0 条，hub log 33 条；
- `33 packets after disable_indoor`（1 秒内 33 包），随后 `PVT gnss_start not acknowledged`；
- 之后 120 秒窗口基本静默：`10 packets after gnss_start`、`0 packets read after MEIF`；
- hub log 里仍有 `GlMe_PeIfImpl::SendAsicDacData`，说明引擎在跑，但没进入搜索。

判断：facility 在 `disable_indoor`/`gnss_start` **之前**打开，hub log 一爆发（33 包/秒），
`gnss_start` 的可靠 ACK 被淹没，请求没有送达（`not acknowledged`），引擎停在
“MeEngLoaded、Asic On，但没开始搜索”的状态。

## 128. gl734

- ON 后顺序改为：**`disable_indoor`（重试 3 次）→ `gnss_start`（重试 3 次）→
  `enable_log_to_host` → 4 个 facility**；
- 两个 PVT 请求每失败一次隔 500 ms 重试，最多 3 次；
- 目的：先让引擎真正开始搜索，再打开会刷屏的 hub log，避免 ACK 再次被淹没。

## 129. gl734 结果（整条链路打通）

顺序调整后：

```
gps: GNSS: PVT disable_indoor acknowledged
gps: GNSS: PVT gnss_start acknowledged (Asic On, LoadMeasEngine)
gps: GNSS: PVT enable_log_to_host acknowledged
gps: GNSS: RPC 0x2B log facilities 0e/16/4f/97: 4 of 4 acknowledged
gps: GNSS: 277 packets after gnss_start
```

- **NMEA 第一次出来**（`ONCHIP_NMEA[0]`）：

```
$GPGGA,000000.00,,,,,0,08,637813.7,,M,,M,,*51
$GPRMC,000000.00,V,,,,,,,000000,,,N*7D
$GPGSV,1,1,01,12,,,11*7B
$PGLOR,0,SPD,0,000000,000000.00,s, -1.1,l,0.50,c,  2.0,D,  0, 0.0*3D
```

- `GlOnChipReqMgr::GetIndoorStatus: bIsLowPowerIndoorMode == true, nofix, svcnt = 2`：
  室内能看到 2 颗，PRN 12 信号 11 dBHz，RF 前端（LNA/天线/49.152 MHz）是通的；
- `GlMicroNavFixStatus Valid F Lms 9104 LatDeg 0.0000000 ...`（室内无位置，fix 无效属正常）；
- `SIGAID(32)`、`GlMe_PeIfImpl::SendAsicData`：测量引擎在持续输出。

结论：ASIC → MicroNav → ONCHIP_NMEA → RPC 0x19 的软件链路全部打通；室内无定位是正常结果，
不需要室外验证。剩下的工作是把它接到系统（gnssd/locationd），照三星的结构收尾。

## 131. gl735：把 NMEA 交给 gnssd（三星 lhd/gpsd 的分工）

- 内核 `bcm_gps.c` 新增 `/dev/hakios-nmea`：
  - 从 hub log（RPC 0x19）里提取 `ONCHIP_NMEA[0][...]` 的句子，写入 16 KB 环形缓冲；
  - 字符设备 open/read/close，`read` 用 `msleep` 阻塞等待；`gps_thread` 启动时注册；
- `com.hakios.gnssd.plist` 改为 `gnssd -n /dev/hakios-nmea`；
- 这样内核负责芯片与传输（相当于三星 lhd 的芯片部分），gnssd 负责 NMEA 解析和 gpsd 协议。
  gl734 里 locationd 已经能正常连 gnssd（`locationd: START` / `STOP`），只差 NMEA 来源；
- gnssd 原来的 `/dev/hakios-gnss` 芯片路径是 S9（starlte）的 CHUB SPI（`CONFIG_HAKIOS_SSP is not set`），
  S10 上不存在，因此不再使用。

## 132. gl736：把 /redwood 放进 boot payload（不刷 USERDATA）

- `boot.img` 的 XNUP payload 里有 `ramdisk` 条目（12,750,848 字节），`/redwood`（root.apfs）就在里面；
- 用 `D:\adb\S10\ipsw\iPhone10,3_16.5_20F66_Restore.ipsw` 跑 `sysimage/unpack.sh` 生成 `sysimage/`
  （3.2G rootfs + 2.6G dyld cache），`userland/build.sh` 才能编译 `gnssd`（否则走 prebuilt 分支，没有它）；
- 新 root.apfs 4 MB（`gnssd` 131,408 字节，plist 为 `-n /dev/hakios-nmea`）；
- 新脚本 `scripts/pack-replace-ramdisk.sh`：以 gl735 为基底，只替换 payload 的 ramdisk 条目、
  不足 12,750,848 字节时补零保持全部偏移，生成 gl736；**USERDATA/system.apfs 不动**；
- gl736 = gl735 内核 + 新 root.apfs。

## 134. gl740：旧用户态 + 新 gnssd（系统链路打通）

- gl736-738 的 panic **不是内核**：gl739 内核 + 旧 gl587 ramdisk（`gl739-diag`）正常开机，
  GPS probe 完整（`gps: the GNSS hub, 3 steps`、pinmux/0x1C/ESW 全通）；
- 新 root.apfs（build.sh 在 gl736 重新构建的 init 等）才是 panic 来源；
- gl740 的做法：提取旧 gl587 root.apfs（600 项），**只替换新的 `gnssd`（131,504 字节，`-n sysctl`）
  和 `com.hakios.gnssd.plist`**，其余保持旧版，用 `mkapfs.py` 重打成 12,750,848 字节（正好是 ramdisk 条目大小）；
- gl740 结果：**无 panic**，gnssd 正常运行：

```
/redwood/bin/gnssd -n sysctl:kern.hakios.nmea
gnssd: locationd: BUILD_DEVICE / START
gnssd: receiver on (locationd), session log ...
gnssd: state: searching
HakiosGPS[214] 也在跑，receiver on (the app)
```

- 但 hub log 里没有 `ONCHIP_NMEA`。当时误记为「gl734 的顺序是 logs 在 gnss_start 之前」，实际 gl734
  日志 6618–6640 行是：**`disable_indoor` → `gnss_start` → `enable_log_to_host` → 4 个 facility**
  （PVT 命令在日志打开前发出，ACK 不会被淹没）。这个误记是 gl741–743 反复失败的根源。

## 135. gl741–gl743 失败原因（顺序被改反）

- gl741/742/743 实际顺序都是 `enable_log_to_host` → 4 个 facility → `disable_indoor` → `gnss_start`，与 gl734 相反；
- gl743 日志证明命令本身到了：`disable_indoor not acknowledged` 之后 hub log 仍出现
  `GlMeImpl::OnDisableIndoorDetection`、`IndoorDetectionByHostDisable: disable indoor detection by host`；
  ACK 只是被 facilities 打开后的日志爆发淹没；
- gl734 不是「特定 boot 时序的巧合」，而是顺序正确；
- 参考：三星 SM-G973F GPL 内核（`grant-h/SM-G973F-Kernel`）`drivers/sensorhub/brcm/bbdpl/bcm_gps_spi.c`、
  `bbd_rpc_lh.c` 只有 SPI/SSI 传输层与传感器 RPC，GNSS 命令在闭源 `lhd` 里；三星 TL 重传超时 1000 ms、
  最多 10 次；Scion `gnss.md` 记录 0x2B facility 要逐个慢慢开（2 s 间隔），日志爆发会打挂可靠 RPC 通道，
  与 gl734 的「先发 PVT 命令再开日志」一致。

## 136. gl744：恢复 gl734 的真实顺序

- ON 后改为 `disable_indoor`（单次）→ 读 500 ms → `gnss_start`（单次）→ `enable_log_to_host` → 4 个 facility → 长读；
- 目标：复现 gl734 的 `ONCHIP_NMEA` 输出，同时保留 gl740 的旧 root.apfs + 新 gnssd（sysctl）。
- **gl744 结果**：能开机、无 panic（`selftest: panic reports: 0`），ACK 全部恢复：
  `PVT disable_indoor acknowledged`、`PVT gnss_start acknowledged`、`PVT enable_log_to_host acknowledged`、
  `RPC 0x2B log facilities 0e/16/4f/97: 4 of 4 acknowledged`，并收到 `ff00 Q0119293I Broadcom Gnss enabled log to host`。
- 但之后 `gps: ROM: meif: nothing (last status 15, length 128, HOST_REQ 1, MCU_RESP 1)`、`0 packets after gnss_start`、无 NMEA。

## 137. gl745：读取窗口被 128 字节空读烧完

- 原因：facilities 打开后每次 SSI 读到 `status 15, length 128` 但解析不出 TL 包（gl690 同样现象），
  `ssi_tl_read` 在 `n != 0` 时 `continue` 不延时，12000 次循环几秒就烧完（对照系统日志时间，`0 packets after
  gnss_start` 出现在 23:30 这一分钟内，而非 120 秒后）；等 hub 真正开始输出 `ff01` 等日志时驱动已不再读；
- `ssi_tl_read`：读到数据但 `tl_feed` 无包时也 `delay(10000)` 节流（空闲读同样 10 ms），并打印前 3 次原始字节，
  使 120 秒窗口真正持续 120 秒。
- **gl745 结果**：能开机、无 panic；`PVT disable_indoor not acknowledged`（单次发送，ACK 偶发丢失）、
  `PVT gnss_start acknowledged`、`PVT enable_log_to_host acknowledged`、facilities 4/4 ACK；收到 `ff00`–`ff03`
  （`Flagtail: Evnt (0x2)`、`PvtTask: retrigger pvt_task_wd_timer`、`GlMeImpl::SetProprietaryMsg`）后，
  打印 `128 bytes without a packet (status 16, len 128): 00 00 ...`（前 3 次），此后 54 秒（到抓取结束）无新包；
  抓取结束时 120 秒窗口尚未跑完（GPS 探测 23:44:32，抓取 23:45:26 结束）；
- RPC 0x18（hub assert 记录）此前被 `rpc_logged >= 40` 过滤，若有 assert 也看不到。

## 138. gl746：放慢 facilities、打印 assert 和读取心跳

- `meif_log_facilities`：4 个 facility 按 Scion 的做法每隔 2 秒发送，间隔中用 `ssi_tl_read("log", 2000)` 读日志，
  避免一次连发把 hub 日志流打停（gl744 停在 ff00 后、gl745 停在 ff03 后）；
- RPC 0x18 无条件打印（`gps: app: RPC 18 ASSERT ...`）；
- `ssi_tl_read` 每 10 秒打印心跳：`N s: P packets, R reads, E empty, last status .. len .., HOST_REQ .. MCU_RESP ..`；
- `disable_indoor`/`gnss_start` 恢复 gl734 的 3 次重试（间隔 500 ms）。
- **gl746 结果**：能开机、无 panic；`disable_indoor`/`gnss_start`/`enable_log_to_host` 全 ACK；facilities 4/4 ACK；
  但只出现 `ff00` 和两条 `CkgGetRuntimeInfo,...`（facility 0e/16 的输出），之后 hub log 完全停止；整个 120 秒
  `ssi_tl_read` 心跳都是 `0 packets, 1000 empty, last status 16 len 128, HOST_REQ 1 MCU_RESP 1`，无 NMEA。

## 139. gl747：facilities 只开 0x4f/0x97

- gl746 说明 S10 固件上 0e/16 会输出 `CkgGetRuntimeInfo` 并让日志流停止（Scion 也警告这个 facility 会刷屏）；
- Scion 的 S9 经验：GlOnChipReqMgr/MicroNav/ME 日志只需要 **0x4f 和 0x97**，0e/16 单独开没有有用输出；
- gl747：facilities 改为 `{0x4f, 0x97}`，仍 2 秒间隔、间隔中读日志；其余诊断（RPC 0x18、心跳、重试）保留。
- **gl747 结果**：能开机、无 panic；`disable_indoor`/`gnss_start`/`enable_log_to_host` 全 ACK；facilities 2/2 ACK；
  hub log 恢复为 **158 条**（`ff00` 到 `ffb5`，最后是 `GlMe_PeIfImpl::SendAsicDacData`），但 10 秒后包数停在 154；
  之后 110 秒心跳 `0 new packets, last status 16 len 128`；无 NMEA、无 assert。

## 140. gl748：加回 0x16（ONCHIP_NMEA 的 log category 22）

- Scion 文档：`ONCHIP_NMEA` 是 **log category 22**，即 facility `0x16`；gl747 的 `{0x4f,0x97}` 没开 22，所以看不到 NMEA；
- gl746 已证明 `0x0e` 是 `CkgGetRuntimeInfo` 的来源并会让日志流停止；
- gl748：facilities 改为 `{0x16, 0x4f, 0x97}`，2 秒间隔、间隔中读日志，其余不变。
- **gl748 结果**：能开机、无 panic；三个 facility 全 ACK；但只出现 `ff00` 和两条 `CkgGetRuntimeInfo`，
  日志再次停止；120 秒心跳 0 packets、`status 16 len 128`，无 NMEA。说明 **Ckg 来自 0x16**，0x16 不是 NMEA 来源。

## 141. gl749：试 0x0e（不含 0x16）

- gl747（4f/97）日志正常但无 NMEA；gl746/748 证明 0x16 会出 Ckg 并卡住日志；
- 唯一未单独试过的是 0x0e（gl734 成功组合中有它，且当时没有 Ckg）；
- gl749：facilities `{0x0e, 0x4f, 0x97}`，2 秒间隔、间隔中读日志。
- **gl749 结果**：能开机、无 panic；三个 facility 全 ACK；`ff00`、两条 Ckg、之后 ME/PVT 日志断续出现；
  120 秒心跳前 110 秒都是 0 packets，最后一行突然 `120 s: 34 packets`；最后日志 `ff22`–`ff27`
  （`Flagtail: Evnt`、`PvtTask: retrigger`、`SetAsicData`、`ChipData`）的 hub 时间戳仍在约 112.75 秒，
  说明真实日志在 hub 侧被堵了约 110 秒才被读出。无 NMEA。

## 142. gl750：全 0 数据改用 0x30 读，长读延长到 300 秒

- `ssi_stream_read_cmd` 读到全 0 payload 时，用 half-duplex `0x30` 再读一次；非全 0 就采用；
- 最后 `ssi_tl_read("meif", 120000)` 延长到 300000，验证 34 包之后是否继续出 NMEA；
- facilities 保持 `{0x0e, 0x4f, 0x97}`。
- **gl750 结果（成功）**：能开机、无 panic（`selftest: panic reports: 0`）；`disable_indoor`/`gnss_start`/
  `enable_log_to_host`/facilities 3/3 全 ACK；300 秒窗口持续收包（10 s 3876 → 300 s 134647，最后
  `134647 packets after gnss_start`、`1474 packets read after MEIF`）；
  **`ONCHIP_NMEA` 持续输出 124 条**，例如：
  `ONCHIP_NMEA[0][$GPGGA,000000.00,,,,,0,08,637813.7,,M,,M,,*51]`、
  `ONCHIP_NMEA[0][$GPRMC,000000.00,V,,,,,,,000000,,,N*7D]`、
  `ONCHIP_NMEA[0][$GPGSV,1,1,01,31,,,29*71]`、`$PGLOR,0,SPD,...`；
  gnssd 正常：`receiver on (locationd)`、`state: starting` → `state: searching`、`locationd: BUILD_DEVICE`；
  室内无位置（GGA 空、RMC V），符合预期；
- 关键修复：全 0 的 128 字节是 hub 发送路径被写事务读命令堵住的信号；改用 half-duplex `0x30` 读后日志流恢复
  （gl749 中真实日志被堵约 110 秒，gl750 持续 300 秒无阻塞）。

## 143. gl751：常驻读取 + 日志限流

- gl750 只在开机后读 300 秒，之后 GPS probe 线程结束，gnssd 的 `kern.hakios.nmea` 不再有新句子；
- gl751：`rom_gnss_start` 末尾改为常驻循环（每次 `ssi_tl_read("meif", 60000)`，无限循环，每 60 秒打印累计包数）；
- 日志限流：RPC 0x19 只打印 `ONCHIP_NMEA` 和前 200 条 hub log + 关键状态行（`LoadMeasEngine`、`INIT_STAGE`、
  `Asic`、`PvtTask`、`Indoor`、`FixStatus`、`SIGAID`、assert、`COMMAND NOT RECOGNIZED`、`GPS BB`），
  `tl_feed` 的每包 hex 只打印前 100 包；boot-arg `gps_log_all=1` 恢复全量；
- 参考：omamobile-gnss（BCM4775x）的内核驱动只做 SPI 传输（`/dev/ttyBCM`），NMEA 由用户态持续读；stock 的
  读命令字节是 0x70（full-duplex read），与我们 gl750 用 0x30 解锁的现象一致。
- **gl751 结果（成功）**：能开机、无 panic；`ONCHIP_NMEA` 持续到抓取结束（hub 时间到 `Q0683xxx`，约 684 秒，
  远超 gl750 的 300 秒窗口），包数累计到 306955+（每 60 秒一段）；日志文件 6.9 MB（gl750 为 29.7 MB，限流生效）；
  gnssd 持续 `receiver on (locationd)`、`state: starting` → `state: searching`，locationd 的 START/STOP 跟随；
  无 RPC 18 assert；GSV 可见 4 颗星（PRN 03/16/26/31，C/N0 32/16/23/30）。

## 144. gl752：修 gnssd 的 sysctl 读缓冲

- 现象：gl751 内核 NMEA 持续，但 HakiosGPS 看不到卫星；gl751 日志里没有 `the app: Start`，也没有 `stats:`/`sats:`；
- 原因：内核 `nmea_sysctl` 一次最多输出 1024 字节，gnssd 的 `sysctl_tick` 只给 **512 字节**；ring 积压超过 512 时
  `sysctlbyname` 返回 ENOMEM，gnssd 从此读不到，卫星列表为空；
- 修复：`sysctl_tick` buffer 512 → 4096，失败时打印 `gnssd: sysctl ...`（前 3 次）；
- root.apfs 仍用 gl740 的旧用户态，只替换新 `gnssd`（131,536 字节）和 plist（`-n sysctl:kern.hakios.nmea`），
  重打 12,750,848 字节；
- 验证：刷 gl752 后打开 HakiosGPS 按 Start，等 20–30 秒；室内应看到 GSV 卫星（3–4 颗），仍无位置属正常。

## 145. gl752 结果与 gl753（打包基底错误）

- `pack-replace-ramdisk.sh` 用的是 **gl740.tar** 基底，而 gl740 的内核是 gl739（没有 gl750 的 0x30 修复和常驻 NMEA）；
  所以 gl752 的 NMEA 为 0，app 看不到卫星；
- gl752 中 `the app: Start` 正常出现（`receiver on (the app)`、`state: searching`），说明 app→gnssd 通知是通的；
- gl753：以 **gl751.tar**（gl751 内核）为基底、只替换 `/root/root-gl752.apfs`（新 gnssd + 旧用户态），
  内核与 root 组合正确。

## 146. gl754：修室内无 UTC 时卫星列表为空

- 现象：gl753 内核 NMEA 正常、`the app: Start` 正常，但卫星列表为空；
- 原因：室内无定位时 GGA/RMC 的 UTC 恒为 `000000.00`，`nmea_epoch()` 只在 UTC 变化时关闭 epoch，
  `fix_ready()` 从未被调用，`have_last` 为 false，status 的 `sats` 一直为空；
- 修复：`sysctl_tick` 每秒强制 `nmea_close_epoch()`；`session_stats` 的 `stats:`/`sats:` 同时输出到串口；
- gl754 = gl751 内核 + root-gl754.apfs（新 gnssd 131,584 字节 + 旧用户态）。

## 147. gl755：修正 ramdisk 替换路径

- gl752/gl754 的 root.apfs 解包根是卷根，gnssd 在 `/tmp/gl740-root/bin/gnssd`；之前复制到了
  `/tmp/gl740-root/redwood/bin/gnssd`（多一层），所以镜像里的 gnssd 仍是 131,504（gl740 旧版），
  设备上一直跑旧 gnssd（日志第 960 行 `-rwxr-xr-x 1 131504 /redwood/bin/gnssd` 可证）；
- gl755 复制到正确路径，重打 root.apfs（12,750,848 字节）；验证 gl755.tar 的 ramdisk 中 gnssd = 131,584；
- gl755 = gl751 内核 + 新 gnssd（4KB buffer + 每秒 epoch 关闭 + stats/sats 串口输出）。
- **gl755 结果（全链路通）**：能开机、无 panic；设备 gnssd 131,584 字节；`ONCHIP_NMEA` 50 条、包数 50402；
  `the app: Start` → `receiver on (the app)` → `state: searching`；
  `stats: ... 4 in view / 0 used, fix 0D`、`sats: G3 9dB; G4 12dB; G28 15dB; G29 26dB;`（11:26:38–11:27:58 持续）；
  无 `gnssd: sysctl` 错误。室内无位置（0 used / fix 0D）属正常，卫星列表已进入 status。

## 148. gl756：室外 fix 的 epoch 处理

- gl755 的每秒强制关闭在室内（UTC=`000000.00`）有效；室外有真实 UTC 时可能与 `nmea_epoch()` 的自然关闭冲突，
  把同一秒的 GGA/RMC/GSV 拆到不同 epoch，导致 fix 闪烁；
- gl756：只在 `!have_epoch || epoch_tod <= 0` 时每秒强制关闭；有 UTC 时由下一句 GGA/RMC 自然关闭；
- 其余与 gl755 相同（gl751 内核 + 新 gnssd）；app 在 fix 时显示 latitude/longitude/altitude/speed/course，
  locationd 通过 PVTM 收到位置。

## 149. gl757：去掉不存在的 EXT_OSC 参考时钟

- 室外 session log（9 分 28 秒）：4–7 颗 GPS，`G3 33dB; G16 31dB; G27 28dB; G28 31dB; G31 27dB`，持续
  `0 used / fix 0D`，说明不是信号问题；
- 根因：`meif_config_set_full` 仍发 item 10 EXT_OSC（49.152 MHz / 0.3 ppm present）且 item 5 +8 字节=7；
  Scion 文档明确：没有 CP/CNTIN 参考时钟时声明外部振荡器，引擎会按不存在的参考工作；应去掉 item 10、
  +8 字节改回 6；
- gl757：CONFIG_SET 改为 6 项（5、8、0x8002、0x8006、7、0x8001），item 5 +8=6，不发 EXT_OSC；
  以 gl756 为基底替换内核（gl751 内核 + 新 gnssd）。

## 150. gl758：诊断版（开回 0x16，打印引擎内部关键行）

- gl757 抓取：`CONFIG_SET (six items, no EXT_OSC) sent`、`SIGAID(32)`、`GlMicroNavFixStatus Valid F`、`Asic On` 都在，
  但 UTC 一直无效、`GetIndoorStatus: bIsLowPowerIndoorMode == true, nofix`，没有 `OnDisableIndoorDetection` /
  `SetRefClockParams` 行（这些属于 0x16 facility，当前只开了 0e/4f/97）；
- gl758：facilities 恢复 `{0x0e, 0x16, 0x4f, 0x97}`（0x30 读 fallback 已在，观察 Ckg 是否还会卡住日志），
  关键行过滤增加 `SetRefClockParams`、`IsExtOsc`、`MeasCNTIN`、`SetCntinMeas`、`GetOscOffset`、`ME Loaded`、
  `SetPike`、`SetRfType`、`GlMeSrd`、`SetRetainEsw`、`SetLoadEsw`、`LnaConf`、`RfLoss`、`Osc`、`INIT_STAGE`。

## 151. gl759：PEX UTC 时间注入（0x8181）

- gl758 抓取：`CONFIG_SET (six items, no EXT_OSC)`、`disable_indoor`（`GetTimeToNextUpdateMs ..., !Indoor`）、`gnss_start` 都正常，
  ME 也在跟踪卫星（`GlMeSrdSatTrackMgr::AddSatCarr`），但 `GlMicroNavFixStatusUtc(F)` 无时间、`Sats(0)`，推测 2017 固件
  缺当前时间/周数；
- 从 `gpsd.bin` 的 `GlPePexHostEncoder::SendUtcTimeAiding` 解出消息格式：id 0x8181，len 20，serial，2 字节 0，
  u32 秒、u32 2^32 小数、u32 flags；
- gl759：内核常驻读取循环中检测到系统时间 > 2020-01-01 后，通过 RPC 0x1E 发一次 0x8181（`pex_time_aid`），
  用连续的 MEIF serial（ON 后 `bri_serial` = 6）。

## 151b. gl759 抓取结果（ramdisk 基底错误）与 gl760 修复

- gl759 抓取（`logs/usb-console-gps759.txt`）：内核部分正常，`CONFIG_SET (six items, no EXT_OSC) sent (serial 2)`、
  `PVT disable_indoor acknowledged`、`PVT gnss_start acknowledged (Asic On, LoadMeasEngine)`、4 facilities 都 ACK；
  但日志里没有 `gnssd: sysctl:kern.hakios.nmea, fixes to locationd as its GPS`，反而出现：
  `gnssd 12:31:59: state: error: /dev/hakios-gnss: No such file or directory`
  —— `build.sh` 调 `pack-replace-kernel.sh` 时没传基底，默认用 gl587 的 ramdisk（旧 root.apfs，plist 无 `-n sysctl:`，
  镜像内 gnssd 131,408 字节），gnssd 按芯片模式启动，app 不能搜星；
- 同一日志有两次 `gps: GNSS: PEX UTC time aiding not acknowledged`（间隔 60 秒）：`tl_send_reliable_ms()` 等 ACK 时
  没有 `ssi_tl_read()` 的 0x30 半双工 fallback，日志流下读到的是 `status 16/len 128` 全零帧，ACK 出不来；
- gl760：`tl_send_reliable_ms()` 的读循环加同样的 0x30 fallback（缓冲 600→2048）；`build.sh` 支持 `BASE=<tar>` 传给
  `pack-replace-kernel.sh`，本次 `BASE=gl758.tar`（ramdisk gnssd 131,584 字节、sha d37dc8d0...）只替换内核；
  根目录升级版 `pack-replace-kernel.sh`（payload 重排）同步进仓库 `scripts/`；
- 镜像 sha256 `d1fc3ecbe56aad4ea0927d4857adce5b48804dc1bf473c53509b91676aeec450`。

## 151c. gl760 抓取结果（gnssd 正常，时间注入等待 NTP）与 gl761

- gl760 抓取（`logs/usb-console-gps760.txt`）：ramdisk 基底修复生效，进程为 `/redwood/bin/gnssd -n sysctl:kern.hakios.nmea`，
  日志 `gnssd: sysctl:kern.hakios.nmea, fixes to locationd as its GPS (com.apple.gpsd)`、`state: searching`、
  `sats: G9 27dB; G26 24dB; G31 36dB;` 都正常，`/dev/hakios-gnss` 报错消失；
- 但日志里没有任何 `PEX UTC time aiding` 行：开机时系统时间是 1970-01-01（`gnssd 08:00:38`，session-19700101），
  直到抓取结束前 2 秒才跳到真实时间 2026-12-15 12:47（`gnssd 12:47:16: stats: ...`），此时 60 秒循环还没到下一次检查；
- gl761：把常驻读取的 60 秒大循环拆成 12 个 5 秒小段，每段结束检查系统时间并发送 0x8181（失败后 30 秒再试），
  这样 NTP 同步时间后几秒内就会注入；累计包数仍每 60 秒打印一次。

## 151d. gl761 抓取结果（0x8181 已 ACK）与 gl762 诊断

- gl761 抓取（`logs/usb-console-gps761.txt`）：`tl_send_reliable_ms` 的 0x30 fallback 生效，
  `gps: GNSS: PEX UTC time aiding 1797310389.107202 sent`（UTC 2026-12-15 04:53:09，值正确）；
- gnssd 正常：`sats: G9 15dB; G16 10dB; G18 23dB; G26 31dB; G27 28dB; G28 12dB; G31 25dB;`，仍 `0 used / fix 0D`；
  `GlMicroNavFixStatusUtc(F) Y:0 M:0 D:0 ...` 仍无效，`Sats(0)`、`SIGAID(32)`、`AddSatCarr` 不变——0x8181 被传输层 ACK
  但引擎没有采用时间；
- gl762 诊断：`meif_rx` 原来只处理 MEIF 0x8002 PASS_THRU，把 0xD/0x8000 DEBUG/LOGGING 等消息直接丢掉；现在打印
  前 60 条非 0x8002 消息的 id/hex/文本；hub log 过滤新增 `Asst/Eph/Alm/Week/Tow/Subframe/BitSync/Decode/Pex/Gll/
  MicroNav/Constellation/Selection/Meas/SatTrack/SetTime/Utc/TimeInject` 等关键词，观察引擎收到时间辅助后的反应。

## 151e. 窗边强星仍无 fix（gl762 session log + gl763 恢复 PEX 0x8183/0x818E）

- 用户拔线到窗边，gl762（gl761 的时间注入逻辑 + gl759 的 0x30 fallback）运行 306 秒，session log：
  `14:14:35 +04:36 stats: state searching, engine -, step -, search 0 s, 5 in view / 0 used, fix 0D`、
  `sats: G4 19dB; G8 19dB; G9 39dB; G16 27dB; G27 27dB;`（前面还有 `G4 31dB; G8 27dB; G9 27dB; G16 23dB;`），
  全程无 `fix:`/`TTFF`——强星 39 dB、5 颗星仍不 fix，排除信号问题；
- 查 git 历史：gl696 曾回复 `$pglirm,req_breadcrumb,pvtOnChip` 握手的 PEX 消息——`0x8183`（MicroNav 配置，flags 17）
  和 `0x818e`（batching 请求 id 1、周期 1 s）；但 gl696 的 payload 长度是猜的（0x8183 用了 12 字节、0x818e 28 字节），
  且 gl701 把它们从 `rom_gnss_start()` 删掉换成 ESW/bri 路线后**再没发过**；
- 从 `gpsd.bin` 反汇编确认正确格式：
  - `GlPePexHostEncoder::SendMicroNavConfig(u32, u16)`：id 0x8183，len 16，payload 10 字节
    `[u16 0][u32 arg1][u16 arg2][u16 0]`（arg1=flags 17，arg2=0）；
  - `SendGeofenceInfo`：id 0x818e，len 28（无 geofence 点时），payload 22 字节
    `[reqInfo 10 字节][4 zero][reqInfo+0xc u32][count u16=0][2 zero]`（request 1、period 1 s）；
- gl763：在 `PVT gnss_start acknowledged`、`enable_log_to_host`、log facilities 之后、常驻读取循环之前，
  用 `meif_send_ms` 发 0x8183（10 字节 payload）和 0x818e（22 字节 payload），打印 ACK；串口/hub 诊断保持 gl762。

## 151f. gl764：低信号强度模式（CONFIG_SET 0x0105）

- 用户反馈另一部三星手机室内 `view 50+ / used 40+`；我们日志 `SIGAID(32): ... 32 GPS, 0 SBAS, 0 GLNS, 0 QZSS 0 GAL.`
  只有 GPS 单星座 L1，原厂 gps.xml 的 `EnableBeidou="true"`、`EnableGalileo="true"`、`MultiCarrLnaMask="L1_EXT_ON"`、
  `MultiCarrRFMode="GL_MULTI_CARR_RF_MODE_L1"` 还没下发（多星座/多频是下一步）；
- 从 gpsd 反汇编 `GlPe_MeIfImpl::SetLowSignalStrengthMode(bool)`：发 CONFIG_SET（id 6），payload 10 字节
  `[u16 count 1][u16 0x0105][u16 8][u16 value][u16 0]`（MEIF len 16）；
- gl764：在六项 CONFIG_SET 之后、EXT_LNA 之前发送 `meif_low_signal(true)`（串口打印 ACK），打开低信号强度模式。

## 151g. gl764 抓取结果（低信号模式破坏 PEX 握手）与 gl765 回退

- gl764 抓取（`logs/usb-console-gps764.txt`）：`CONFIG_SET low signal strength mode ON acknowledged`（5803 行）、
  0x8183/0x818e 也 ACK（7285/7327 行），但之后**没有** `UpdateHostRequest : REQ_TYPE_BATCHING`，UTC 回退：
  `GlMicroNavFixStatusUtc(F)` 52 条、`Utc(T)` 0 条，NMEA 全是 `$GPGGA,000000.00`，无 `Ephemeris Decode` 行，
  `sats` 只有 3 颗（G7 30dB; G8 19dB; G16 30dB）；说明追加的 CONFIG_SET 子项 0x0105 被传输层 ACK 但扰乱了
  MEIF/PEX 配置状态（或子项格式与芯片期望不符），使 gl763 的时间/握手效果消失；
- gl765：回退 `meif_low_signal`（删除函数与调用），恢复到 gl763 的流程（0x8183/0x818e + 0x8181 + gl762 诊断）。

## 151h. gl765 抓取结果与 gl766（S10 四段 ESW）

- gl765 抓取（`logs/usb-console-gps765.txt`）：回退生效，`0x8183`/`0x818e` ACK、`UpdateHostRequest : REQ_TYPE_BATCHING` 出现；
  但这次 `GlMicroNavFixStatusUtc(T)` 0 条、`Utc(F)` 43 条，GGA 仍 `000000.00`；`PEX UTC time aiding 1797319075.575731 sent`
  （15:17:55）也没让 UTC 变 T；星历解码失败率高：`Ephemeris Decode Parity Fail Rate=100.0% (3 out of 3) sv8 ss=24.`、
  `=75.0% (3 out of 4) sv7`、`=80.0% (4 out of 5)`；`sats: G2 12dB; G7 16dB; G8 21dB; G16 32dB; G27 29dB;`，无 fix。
  说明 gl763 的 Utc(T) 是当时星历解码部分成功（失败率 11.8%）带来的，并不稳定；
- ESW 检查：seg2（117 KB）里的字符串是 S10 ME 的搜索/跟踪代码（`rm_request_track2..`、`dump_sat_trk_state`、
  `E1B_results`、`Acq_window1`、`###_AR_` 等），seg3 69 KB；gl716 之后只写了 seg0+seg1（S9 的 26 KB 布局），
  没有在 gl734+ 的成熟流程（0x30 fallback、mcu_ready/重试、0x8183/0x818e 等）下试过 S10 的完整 4 段；
- gl766：`bri_esw_load()` 的段循环 0..2 改为 0..4，加载 gpsd 的四段 ESW（213 KB），其余与 gl765 相同。

## 151i. gl766 抓取结果（四段 ESW 可运行）与 gl767（去掉 0x8181）

- gl766 抓取（`logs/usb-console-gps766.txt`）：S10 完整四段 ESW 全部写入并成功启动：
  `ESW seg 0 (528 bytes) written`、`ESW seg 1 (25844 bytes) written`、`ESW seg 2 (117480 bytes) written`、
  `ESW seg 3 (69136 bytes) written`、`ESW loaded; GetOutOfLegacy sent`、`MCU_RESP came back after the second RESET`、
  `MEIF CONTROL(IDLE) sent (serial 4)`（8169 行）；之后引擎在运行（`sats: G2 19dB; G7 25dB; G8 11dB; G14 16dB; G16 12dB;`、
  `Ephemeris Decode Parity Fail Rate=11.4% (4 out of 35) sv27 ss=25.0`）——gl716 的“S9 ME 不接受 seg2/3”结论不成立；
- 但仍 `SIGAID(32): ... 32 GPS, 0 SBAS, 0 GLNS, 0 QZSS 0 GAL`、`GlMicroNavFixStatusUtc(T)` 0 条、`Utc(F)` 27 条、
  `$GPGGA,000000.00`、无 fix；抓取窗口开始前的 ON/PVT/PEX 日志段不在文件中（IDLE 在 15:27:58，抓取 15:28:22 开始），
  但从 hub log `MeIfStateOn, MeEngLoaded, Asic On` 可知引擎已 ON；
- gl767：去掉 gl759/gl761 添加的 PEX 0x8181 UTC 时间注入（`pex_time_aid` 与常驻循环里的 5 秒时间检查），
  因为 gl763（未发 0x8181）出现过 `GlMicroNavFixStatusUtc(T) Y:2026...`，而 gl765/766 发了 `0x8181 flags 0` 后 UTC 一直 F，
  怀疑自造的 flags=0 时间辅助反而把 UTC 置无效；其余保持 gl766（四段 ESW + 0x8183/0x818e + 0x8181 之外的诊断）。

## 152. 事实来源

- 原厂 AP：`d:\adb\s10\AP_G973NKSU7HXJ2_...tar.md5` 的 `dt.img.lz4` / `dtbo.img.lz4` / `vendor.img.lz4`。
- 三星 GPL 内核（exynos9820）：`drivers/sensorhub/brcm/`、`arch/arm64/boot/dts/samsung/exynos9820-beyond1lte_kor_26.dts`、
  `drivers/soc/samsung/cal-if/exynos9820/cmucal-sfr.c`、`include/dt-bindings/clock/exynos9820.h`、
  `drivers/pinctrl/samsung/pinctrl-exynos-arm64.c`。
- 时钟/GPIO 的既有序号（USI16/USI17、`gph0` 的 bank 偏移）与 S10 扬声器驱动
  （`drivers/audio/codec/hakios.cs35l40.c`）一致。

## 153. gl768：补发 MEIF 0x17 SetOnChipConfigParameters

- gl767c 抓取确认去掉 0x8181 后 UTC 恢复（`GlMicroNavFixStatusUtc(T) Y:2012 M:7 D:1 H:0 M:4 S:40..50`），但只有 2-3 颗 14-20 dB 的 GPS 星，
  `SIGAID(32): ... 32 GPS, 0 SBAS, 0 GLNS, 0 QZSS 0 GAL` 仍只有 GPS。
- 静态分析原厂 gpsd：`GlPe_MeIfImpl::meif_state_report_msg`（0x44d3d4）在发完 CONFIG_SET 后，先发
  SW_UPLOAD 字符串 `lte_band_13:%d;%s`（`%s`=MeConfigParameters），再调用虚函数
  `GlPe_MeIfImpl::SetOnChipConfigParameters`，后者（0x450e38）用 MEIF id 0x17 发出：
  `[u16 strlen][str][padding]`，其中 str 由
  `snprintf("%s;lna_mask:%d;rf_mode:%d;gps_carrier_type:", OnChipConfigParameters, GetOnChipLnaMask(), GetOnChipRfMode())`
  再追加 `GetOnChipGpsCarrierType()` 的 32 字节（每字节 +0x30，变成 32 个 '0'/'1' 字符）组成。
- 由 gps.xml 的数值：`OnChipConfigParameters` 为空；`ApplyGllConfigToGlEngine` 把
  `MultiCarrLnaMask=L1_EXT_ON` 解析为 1 → `SetOnChipLnaMask(1)`；`MultiCarrRFMode=GL_MULTI_CARR_RF_MODE_L1`
  解析为 1 → `SetOnChipRfMode(1)`；`OnChipMultiCarrRFMode`/`OnChipGpsCarrierType`/`GpsCarrierType` 未配置，
  carrier type 保持 GlSettingsImpl 构造函数的 32 字节默认 0x01 → 32 个 '1'。
  另外 `RfType=GL_RF_4755_BRCM_EXT_LNA`(35) 在 ProcessGllAttr（0x5bab58）会被强制改成 0x22=34
  (`GL_RF_4755_BRCM`)；`GlMeSrdAsicConfig::SetRfType(34)` 走 0x33cfec 分支，把 +0x360 星座位图设为 0x5555（全星座），
  说明 RfType 本身不是只有 GPS 的原因。
- 由此得到原厂会发的字符串：
  `;lna_mask:1;rf_mode:1;gps_carrier_type:11111111111111111111111111111111`
  （长度 71；gpsd 的 MEIF 帧长度字段为 10+strlen+pad）。
- gl768：`meif_onchip_config()` 在 CONFIG_SET 之后、EXT_LNA 之前补发 MEIF 0x17；后续 serial 顺延为
  EXT_LNA 4、IDLE 5、ON 6。验证是否 ACK、搜星数量/SIGAID 星座是否变化、RF 灵敏度是否提升。

## 154. gl768b 抓取结果与 gl769：恢复原厂 7 项 CONFIG_SET（含 item 10）

- gl768 首次抓取（`logs/usb-console-gps768.txt`）系统在 launchd 后 0.7 s 起大面积用户态
  `SIGSEGV`（232 次、36 次 `crashed into the shared cache area`，SpringBoard/backboardd 崩溃循环），
  卡在开机画面；重新刷入同一 gl768 后第二次抓取（`logs/usb-console-gps768b.txt`，300 s）
  仅 3 次 SIGBUS、shared cache 0、SpringBoard 只启动 1 次，系统正常，`locinfo -w` 仍写两份
  `.GlobalPreferences.plist`（99 字节）。说明前一次是偶发启动不稳定，不是 gl768 逻辑必现。
- gl768b 的 GPS 结果：`MEIF 0x17 ... acknowledged`、`0x8183` 与 `0x818e` 都 ACK；但
  `SIGAID(32): 32 GPS, 0 SBAS, 0 GLNS, 0 QZSS 0 GAL` 不变；300 s 内 `SetPeMeas` 的 MeMeas 平均 4.6、最多 6；
  `$GPGSV` 去重只出现 7 颗 GPS（PRN 1,2,8,14,17,22,30），最高 G30 31 dB；无 `Ephemeris Decode`、
  `Utc(T)` 0 条、无 fix；AGC 与 gl766/767 相同（GPS_GAL AAGC 24.12 dB，GLO/BDS 34.58 dB），
  说明 0x17 的 lna_mask/rf_mode/carrier_type 没有改变接收增益。另一部手机同环境单 GPS view 15、used 12~15。
- 重新对照原厂 gpsd `meif_config_set_msg`（0x44fef0）与 `SetFrequencyPlan`（0x52ea44）：
  gps.xml 的 `FRQ_PLAN_26MHZ_2PPM_49_152MHZ_300PPB` 是枚举 47（跳表 0x52eea0），设置
  [0x60]=0x02ee0000 (49,152,000 Hz)、[0x58]=2e-6 (2 ppm)、[0x68]=3e-7 (300 ppb)、[0x70]=1；
  因此原厂 CONFIG_SET 是 **7 项**：item 5 的 u16[6]=7，且总带 item 10
  `0a 00 0c 00 | 00 00 ee 02 4c 00 01 00`（49152000 Hz、76=300ppb×256、present=1）。
  gl768 仍是 6 项、不带 item 10、item5=6（gl757 的推测）；gl729-756 虽带 item 10，但当时只有 S9 的
  两段 ESW 且缺 0x8183/0x818e，从未与四段 ESW 一起测过。
- gl769：`meif_config_set_full` 恢复 7 项与原厂字节一致（item5 +6→07，item 10 插在 item5 与 item8 之间）；
  其余保持 gl768（四段 ESW、0x8183/0x818e、MEIF 0x17、无 0x8181）。验证是否提升搜星/星历/UTC/fix。

## 155. gl769b 抓取结果与 gl770：回退 item 10 + 开启 MicroNav 多星座（0x8183 flags 0x00580011）

- **gl769b 实测结果（`logs/usb-console-gps769b.txt`，300 秒）**：
  - 系统正常开机（`SIGSEGV 0`、`SIGBUS 2`、shared cache 崩溃 0、SpringBoard 稳定、Wi-Fi 关联、locinfo 正常），
    已补打 `bootable-gl769` tag（主 `d149b64` / XNU `c9ba910`）。
  - 确认生效：第 7068 行 `CONFIG_SET (seven items, item10 49.152MHz/300ppb present) sent (serial 2)`、
    第 7498 行 `MEIF 0x17 ... acknowledged`、四段 ESW 与 0x8183 均 ACK（第 14501 行 0x818e 单次发送 NACK）。
  - **但 item 10 严重恶化搜星**：对比 gl768b（6 项无 item 10），`AddSatCarr` 从 **200 次**（2 秒内起跟）暴跌至 **17 次**
    （前 206 秒 0 次跟踪），`MeMeas` 均值从 **4.6（最高 6）** 暴跌至 **0.81（最高 2）**，`$GPGSV` 去重仅 **2 颗 GPS**
    （PRN 6 / 17，对比 gl768b 7 颗），无星历解码、无 fix。实证 HakiOS 未启 Exynos CP/基带时确实无 49.152 MHz CNTIN
    外部参考钟，宣告 `item 10 present=1 / 300 ppb` 会严重拖垮捕获。
- **反汇编 `bcm_sensorhub_a1` 固件（`patch_glpe_onchip_pex_decoder.cpp`，SRAM `0x0082644e..0x00826512`）查明始终只有 GPS 单星座的根因**：
  - `0x8183`（`SendMicroNavConfig`）的 `u32 flags`（`[r5, #0x8]`）：
    - `bit 17`（`0x00020000`）：置 1 时强制纯 GPS（跳过其他星座）；
    - `bit 20`（`0x00100000`）：`lsls r1, r0, #0xb` → 开启 **GLONASS**（constellation 1，打印 `Set GLONASS constellation`）；
      若 bit 20 为 0，仅在 `flags == 0` 时走 `0x8264a2 cbnz` 的默认 GLONASS 分支；之前发 `flags = 17`（非零且 bit 20=0）
      直接把 GLONASS 关掉了；
    - `bit 19`（`0x00080000`）：`lsls r0, r0, #0xc` → 开启 **GALILEO**（constellation 2，打印 `Set GALILEO constellation`）；
    - `bit 22`（`0x00400000`）：`lsls r0, r0, #0x9` → 置位 **BDS** 标志（打印 `Set BDS constellation`）。
- **gl770 改动**：
  1. 回退 `gl769` 的 `item 10`，`meif_config_set_full` 恢复 6 项（item5 +6 改回 `06 00`）；
  2. `0x8183` 的 `flags` 由 `17` 改为 **`0x00580011`**（`17 | (1u<<19) | (1u<<20) | (1u<<22)`），同时为 `0x8183` 与 `0x818e`
     增加最多 3 次重试与读包排空，避免日志流淹没 ACK；
  3. hub log 过滤补充 `constellation` / `GLONASS` / `GALILEO` / `Pike`，便于直接观察固件打印的星座启用日志。

## 156. gl770 抓取结果与 gl771：去掉崩溃的 GALILEO 位（0x8183 = 0x00100011）并截断旧 AR 表

- **gl770 实测结果（`logs/usb-console-gps770.txt`，300 秒）**：
  - 系统正常开机（`SIGSEGV 0`、`SIGBUS 0`、SpringBoard 稳定），已补打 `bootable-gl770` tag（主 `1eb543b` / XNU `57f1f7c`）。
  - 前半段启动与 `gl768b` 一致：4 段 ESW、6 项 `CONFIG_SET`（L7646）、`MEIF 0x17`（L7904）、`IDLE`/`ON`、
    `RPC 0x2B` 四个 log facilities 全 ACK（L14062）。
  - 发出 `0x8183 (flags = 0x00580011)` 后 MCU 立即死机：L14538–L15148 全部变为 `status 56, len 128` 全 `00` 字节，
    L14850 `0x8183 not acknowledged`，无 hub log；约 10 秒后看门狗复位（L15336 `HOST_REQ 0, MCU_RESP 0`，
    L15369 `MEIF 0x818e: MCU_RESP stayed low for 3 s`），全程 0 条 NMEA。
- **反汇编根因与射频 AR 表发现**：
  1. **GALILEO (`bit 19`) 导致 ROM 越界/崩溃**：对比 `bcm_sensorhub_a1` 的 MicroNav 构造函数（`0x008162f4`）与
     `0x8183` 处理函数（`0x0082644e..0x00826512`），构造函数仅调用 `ROM 0x000360f9(0x91e228, id)` 的 `id=0`（GPS）
     与 `id=1`（GLONASS），从未调用 `id=2`（GALILEO）。`gl770` 置位 `bit 19` 触发 `id=2` 导致 MCU 卡死并看门狗复位。
  2. **2017 年 104 项旧 AR 表覆写新 ESW 射频配置**：反汇编 S10 原厂 `gpsd.bin` 的
     `GlMeSrdRfInit4755::ProgramArRegs()`（`0x35ac78..0x35acc0`），在 RF version 4、`rf_mode=1`（mask `0x26` 含 mode 1/2/5）
     下原厂 **0 条 AR 寄存器写入**，完全保留 4 段 ESW `@394878` 自身的模拟射频配置；而 2017 年 `bcm_sensorhub_a1` 的
     `ProgramArRegs`（`0x008626a0`）在 mode 1 下仍通过 ROM 加载器 `0x000d5a61` 写入 `0x00831744` 的 104 项旧 AR 表
     （终止符 `0x0000ffff, 0x0000ffff` @ `0x00831a84`）。
- **gl771 改动**：
  1. `0x8183` `flags` 改为 **`0x00100011`**（`17 | (1u<<20)`，仅开 GPS + GLONASS，去掉崩溃的 GALILEO 位），
     同时修复 `0x8183`/`0x818e` 重试循环内误递增 `bri_serial++` 的问题（3 次重试固定同一 serial）；
  2. 在 `rom_download()` 写完 486 条补丁后、启动 `0x00800161` 前，发一条 `RPC 0x05` 往 `0x00831744` 写入 8 字节
     `ff ff 00 00 ff ff 00 00` 截断 mode 1 旧 AR 表，让 4 段 ESW `@394878` 保留自身射频参数（与原厂 `gpsd` 一致）。
- **gl771 实测结果（`logs/usb-console-gps771.txt`，300 秒，已打 `bootable-gl771` tag：主 `38e56d0` / XNU `662cf91`）**：
  - 系统稳定开机（`SIGSEGV 0`、`SIGBUS 3`、shared cache 0、Wi-Fi 关联、`gnssd` 正常）。
  - L4038 `AR table cut applied at 00831744 (mode 1 -> 0 writes, matching stock gpsd)` ACK；`GPS_GAL` AAGC 24.12 dB、DAGC 25.21（正常）。
  - L13819 `Set GLONASS constellation.`、L13820 `0x8183 (flags 0x00100011)` ACK、L13950 `0x818e` ACK，彻底消除 `gl770` 的 `status 56` / MCU 复位。
  - **GLONASS 首次真正入池、跟踪并解星历**：L14230 起全程 `SIGAID(46): 32 GPS, 0 SBAS, 14 GLNS, 0 QZSS 0 GAL`；
    `AddSatCarr` 233 次，首次出现 GLONASS 通道 `Sat 32/34/36/37/39`；`SetPeMeas` 的 `MeMeas` 峰值升至 **8 颗**（L26264，末期稳定 6–8 颗）；
    L30775 首次出现 GLONASS 星历解码 `Ephemeris Decode Parity Fail Rate=40.0% (2 out of 5) sv37 ss=27`。
  - 仍为 `0 PeMeas` / `fix 0D`，且 `ONCHIP_NMEA` 只输出 `$GPGSV`（未输出 `$GLGSV`），导致 `gnssd` 仅显示 GPS 可见星。
- **阶段暂停备忘（2026-12-16，暂转屏幕亮度控制开发，日后继续 GPS 时的入口）**：
  1. 室外/窗边实测 `gl771` 纯冷启动 2–3 分钟，验证强信号解完 4 颗广播星历后能否直接 `fix 3D`；
  2. 反汇编 S10 `gpsd.bin` 的 `UpdateSensorHubConfig()`（`0x4e81d0..0x4e82c4`）补齐 `0x8183` 剩余位（`bit 1/2/3/9/21`），并查 `bcm_sensorhub_a1` 中 `$GLGSV` 输出与 BDS 开关；
  3. 反汇编 S10 `gpsd.bin` 的 `SendAsstTime`（`0x4516dc`）/ `SendUtcTimeAiding`（`0x450ffc`）/ `SendAsstPos`（`0x4519d0`）/ `SendMicroNavLto`（`0x4510f8`），以原厂精确格式注入时间/位置/LTO 辅助解决室内冷启动难解星历问题。
