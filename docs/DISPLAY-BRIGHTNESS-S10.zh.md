# Galaxy S10（beyond1lte / Exynos 9820）屏幕亮度控制开发记录

> 状态：**已完成并验证通过**（基线 tag：`bootable-gl774`）  
> 更新时间：2026-12-16

---

## 1. 硬件与协议核验（对照三星 Exynos 9820 GPL 内核 `/root/exynos9820-src`）

- **面板型号**：Samsung **S6E3HA9**（`s6e3ha9_beyond1_a3_s0`，`AMB611WP01`，1440×3040 AMOLED，MIPI Command Mode 4-lane DSC；本机实测 ID `0xA12013`）。
- **控制器**：Exynos 9820 DSIM0（`EXYNOS_DSIM0_PA = 0x19080000`），命令 FIFO 与状态寄存器偏移/位定义与 Exynos 9810 完全一致（`CONFIG=0x4C`, `INTSRC=0x50`, `PKTHDR=0x58`, `PAYLOAD=0x5C`, `RXFIFO=0x60`, `FIFOCTRL=0x68`）。
- **亮度协议**：面板无 DCS `0x51` 调光命令；采用 Level-2 Key（`F0 5A 5A`）→ 34 字节 Gamma（`0xCA`）→ 2 字节 AOR（`0xB1`）→ 提交（`F7 03`）→ 关 Key（`F0 A5 A5`）。
- **与 S9（S6E3HA8）的关键差异**：
  - 12 个调节点（增加 4-bit `V0`，center `0x3`，`v0_voltage[16]`）；
  - 分母 `1200`（非 `860`），`VT/V0/V255` 使用 `VREGOUT - VREF`（`6.8V - 1.0V`，24-bit 定点）；
  - `V255` 为 10-bit（center `0x200`, num `177`, max `1023`，高 2 位打包在 `CA[0]`）；`V0` 与 `VT` 打包在 `CA[31..33]`；
  - UI 亮度表 74 档（2–420 nits），AOR 范围 `0x0BC9`（2 nit）至 `0x0014`（420 nit），`vtotal = 3064`。

---

## 2. 迭代与排障历程（`gl772` → `gl774`）

| 版本 | 主仓库提交 | XNU 提交 | 镜像 SHA-256 | 关键改动与实测结果 |
|---|---|---|---|---|
| `gl772` (`bootable-gl772`) | `8747a90` | `2e709a4` | `4e58718d...` | 新增 `hakios.s6e3ha9.c` + `hakios.s6e3ha9_gamma.h`；在 `pack-replace-kernel.sh` 原位向 cmdline 槽位加入 `brightness_bridge=1`。**首次刷机即实现控制中心/设置页亮度滑块真机调光**，但体感过渡偏生硬。 |
| `gl773` (`bootable-gl773`) | `fba33ac` | `a7b8694` | `c31e2545...` | 新增 60Hz（16ms `thread_call`）指数缓出平滑引擎（`kern.hakios.panel_smooth`，默认 `1`）、内部 0..25500（6,276 个独立硬件步进）亚级 AOR 插值（跨行按目标行斜率外推避免锯齿）、启动识别 bootloader 初始亮度。过渡完全顺滑；串口抓包（`logs/usb-console-bl773.txt`）确认 `SIGSEGV=0`、`ID a12013`、工厂 `MTP (C8)` 读取成功，同时暴露低亮度对比度异常根因。 |
| `gl774` (`bootable-gl774`) | `2385ab7` | `c706312` | `0d8d49c9...` | 修复 `hakios.s6e3ha9_gamma.h` 中 `ha9_curve_215` / `ha9_curve_220` 误提取了 `dimming_gamma.h` 首个 `#if DIMMING_BITSHIFT == 22`（`4194304`）而非 24-bit（`16777216`）的问题。此前导致低亮度白电平 `V255` 被顶满在 420 nit、中间调压黑 4 倍；修复后单测与实机低/中/高全亮度色彩与对比度完全正常。 |

---

## 3. 关键文件与接口

- 面板驱动与算法：
  - `drivers/display/panel/hakios.s6e3ha9.c`
  - `drivers/display/panel/hakios.s6e3ha9_gamma.h`
- 公共背光与休眠对接：
  - `drivers/display/panel/hakios.backlight.cpp`（`hakios_panel_register("s6e3ha9", panel_set)`）
  - `xnu-src/xnu-8796.121.2/iokit/Kernel/GenericARMPE.cpp`（`panel_sleep=1` 时调用 `hakios_s6e3ha9_power`）
- 用户态桥接：
  - `userland/src/inject_sb.c`（`brightness_bridge=1`，由 `scripts/pack-replace-kernel.sh` 原位写入 cmdline）
- 内核 sysctl：
  - `kern.hakios.brightness`（0–255 读写）
  - `kern.hakios.panel_smooth`（1 = 60Hz 平滑过渡，0 = 立即直写）
  - `kern.hakios.panel_write` / `panel_id` / `panel_failures` / `panel_read_failures`
- 串口命令：
  - `bl` / `bl N`（通过 `hakios_panel_brightness()` 实时读/写面板亮度）

## 4. 光感与自动亮度（gl775 → gl780）

- **光感硬件**：实机日志 usb-console-bl776.txt 显示屏下光感为 AMS **TCS3407**（Sensor_Light_TCS3407-...），经 BCM4775 SSP 传出，S10 的 LIGHT_SENSOR(9) 样本为 21 字节（lux/cct/r/g/b/w/gain/atime/brightness）。内核在 hakios.bcm_gps.c 里解析，并通过 /dev/hakios-sensors 交给 backboardd（inject.c 的 sensors_thread），同时用 PANEL_INFORMATION (0x91) 把屏幕亮度告诉光感做漏光补偿。
- **gl778 现状（可开机、联动可用但不够流畅）**：内核自己做自动亮度（kern.hakios.auto_brightness=1），把目标写到 kern.hakios.auto_target/auto_seq，SpringBoard 每 250 ms 轮询后用 BKSDisplayBrightnessSet 推给 iOS 滑条，所以滑条是跳着走的。
- **gl779 实验失败（已回退为 gl780）**：开机参数加 acklight=2（发布模拟的 AppleARMBacklight），想让 iOS 原生 CoreBrightness 接管。结果 ackboardd 每次启动约 0.35 秒后 SIGSEGV，反复崩溃（usb-console-bl779.txt）。
  - 内核打印：hakios: signal 11 at 0x1c8, pc 0x1af0a2030, lr 0x1af03a060。
  - 用 	mp-analysis-brightness/dscaddr.py + capstone 反汇编本机 iOS 16.5（20F66）缓存：崩溃在 CoreBrightness +0x128030，指令是 ldr x0, [x8, #0x1c8]，x8 是 nil（调用者 +0xc0060 先从 self 的一个成员取对象再传入）。也就是 CoreBrightness 找到 AppleARMBacklight 之后，要用的某个成员对象是 nil，苹果代码没判空。
  - 推测（未证实）：CBDisplayContaineriOS 同时需要 AppleARMBacklight 下的 IOHIDDevice（CBDisplayModuleHID，字符串里有 DisplayBrightness2Available、DISABLE_HID_INTERFACE），我们没有发布这个 HID 设备。
  - 结论：只发布 AppleARMBacklight 不够，反而会崩；要走这条路，得先看清 CBDisplayContaineriOS 到底要哪些子服务/属性，再补齐。gl780 回到 gl778 的行为（不带 acklight=2，内核自动亮度开）。
