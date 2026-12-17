# Galaxy S10 (beyond1lte / Exynos 9820) 振动马达 / 触觉反馈适配笔记

- **固化版本**：`bootable-gl807`（主仓库 `696d574`，xnu-src `04332db`）
- **验证状态**：实机验证通过（开机 35 ms 自检短震 + iOS 系统触觉反馈/开关/长按/设置振动正常）

## 硬件架构（核对自三星 Exynos 9820 源码）

1. **驱动芯片**：MAX77705 Haptic Block（I2C `TOP 0x66`，位于 CMGP HSI2C 总线上）
   - `MAINCTRL1 (0x02)` bit 7：`BIASEN`（马达偏置使能）
   - `MCONFIG (0x10)`：`0x82`（bit 7 `MOTOR_LRA`、bit 1 `DIVIDER_128`、bit 5=0 外部 PWM）；启停控制 bit 7 & bit 6（`0xC0`）
2. **PWM 控制器**：Exynos 9820 `pwm@10510000` Channel 1（`EXYNOS_PWM_PA = 0x10510000`）
   - 时钟源：`OSCCLK` 26 MHz
   - `CMU_PERIC0` (`0x10400000`) 寄存器（来源：`cal-if/exynos9820/cmucal-sfr.c`）：
     - `CLK_CON_GAT_GOUT_BLK_PERIC0_UID_PWM_IPCLKPORT_I_PCLK_S0` = **`0x2020`**（S9 为 `0x2044`；清 bit 28 自动门控，置位 bit 20/21 手动使能）
     - `QCH_CON_PWM_QCH` = **`0x3014`**（S9 为 `0x3010`；置位 `0x3`）
3. **GPIO 引脚**（`pinctrl@10430000` PERIC0，来源：`pinctrl-exynos-arm64.c`）：
   - `gpp3-1`（bank `+0x060`，pin 1，func 2）：`TOUT1` PWM 输出
   - `gpg1-7`（bank `+0x0A0`，pin 7，output high）：`motor-boost-en`（`VDD_MOTOR_3P3` 升压使能）
4. **马达参数**（来源：`exynos9820-beyond1lte_kor_26.dts` `LINEAR_1040`）：
   - 周期：`48828 ns`（`0xbebc`，20.48 kHz / 128 = 160 Hz）
   - 最大占空比：`36621 ns`（`0x8f0d`，75% `normal_ratio = 0x4b`；S9 为 70% `34179 ns`）

## 内核与 iOS 对接路径

- 内核：[hakios.max77705.c](../drivers/power/max77705/hakios.max77705.c) 与 [hakios.exynos9820_soc.h](../socs/exynos9820/include/hakios.exynos9820_soc.h)
  - `beyond1lte` 默认启用 `/dev/hakios-haptic` 与 `haptic_thread`（仍可通过 `max77705_haptic=0` 禁用）
  - 开机初始化后执行 35 ms 短震自检（strength 6000）
- 用户态：`HakiosAudio.driver`（[audio_plugin.c](../userland/src/audio_plugin.c)）的 `OBJECT_ACTUATOR` 接收 iOS Taptic Engine 波形并写入 `/dev/hakios-haptic`。
