# Galaxy S10（beyond1lte / Exynos 9820）屏幕亮度控制开发记录

- 硬件面板：Samsung `S6E3HA9` AMOLED（`beyond1_a3_s0`，实测 Panel ID `a12013`），MIPI DSI command mode，4 lanes + DSC，1440×3040，挂在 `DSIM0`（`0x19080000`）。
- 目标：支持 iOS 控制中心与「设置 → 显示与亮度」滑条控制，平滑无顿挫，低中亮伽马还原准确，不破坏原有开机与外设稳定性。

## 1. 硬件与协议核验（对照三星 Exynos 9820 GPL 内核 `/root/exynos9820-src`）

- 寄存器与 FIFO：`DSIM0` 基址 `0x19080000`，`DSIM_CONFIG (0x4C)`、`DSIM_INTSRC (0x50)`、`DSIM_PKTHDR (0x58)`、`DSIM_PAYLOAD (0x5C)`、`DSIM_RXFIFO (0x60)`、`DSIM_FIFOCTRL (0x68)` 与 S9 一致。
- 调光机制（`drivers/video/fbdev/exynos/panel/s6e3ha9/s6e3ha9_beyond1_a3_s0_panel.h`）：
  - 无标准 DCS `0x51` 调光指令；采用 Level-2 Key（`F0 5A 5A` / `F0 A5 A5`）包裹 34 字节 Gamma（`0xCA`）+ 2 字节 AOR（`0xB1`）+ 更新提交（`F7 03`）。
  - 工厂 MTP 校准数据位于寄存器 `0xC8`（34 字节），实机读取稳定一致。
  - 74 档 UI 亮度（2–420 nits）映射到 0–255 级别，AOR 范围 `0x0BC9`（最暗）至 `0x0014`（最亮）。
- 24-bit 曲线标度坑（重要教训）：
  - 三星 `drivers/video/fbdev/exynos/panel/dimming_gamma.h` 内包含 `#if DIMMING_BITSHIFT == 22` 与 `#if DIMMING_BITSHIFT == 24` 两套常量，S10 面板实际编译配置为 **`DIMMING_BITSHIFT == 24`（分母 `16777216`）**。
  - 若误用 22-bit 曲线（`4194304`）配合 24-bit `SCALE = 16777216`，会导致 `V255` 恒定卡在满亮度，而中间灰阶 `V203..V11` 被压暗 4 倍，肉眼表现为低亮度画面高对比度、发灰发暗。修正为 24-bit 曲线后与三星原厂 `dimming.c` 100% 吻合。

## 2. 迭代与排障历程（`gl772` → `gl774`）

| 版本 | 主仓库提交 | 内核提交 | 镜像 SHA-256（前12位） | 关键变化与实机结果 |
|---|---|---|---|---|
| `gl772` (`bootable-gl772`) | `8747a90` | `2e709a4` | `4e58718d99a7` | 新增 `hakios.s6e3ha9.c` + `hakios.s6e3ha9_gamma.h`，并在 `pack-replace-kernel.sh` 原位注入 `brightness_bridge=1`。实机可调亮度，但步进切换生硬。 |
| `gl773` (`bootable-gl773`) | `fba33ac` | `a7b8694` | `c31e2545d449` | 加入 60Hz（16ms `thread_call`）缓动平滑过渡（`kern.hakios.panel_smooth=1`）、0..25500 细分 AOR 插值（6,276 硬件阶）及开机初始亮度反推。过渡变顺滑，但串口日志暴露低亮度 `V255` 饱和、对比度异常。 |
| `gl774` (`bootable-gl774`) | `2385ab7` | `c706312` | `0d8d49c9be09` | 修正 `hakios.s6e3ha9_gamma.h` 为 24-bit 曲线（`16777216`），实机验证低/中/高亮度色彩与过渡均正常，用户确认功能完成。 |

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
  - `kern.hakios.auto_brightness` / `auto_target` / `auto_seq`（自动亮度开关与 SpringBoard 滑条同步）
  - `kern.hakios.panel_write` / `panel_id` / `panel_failures` / `panel_read_failures`
- 串口命令：
  - `bl` / `bl N`（通过 `hakios_panel_brightness()` 实时读/写面板亮度）

## 4. 光感与自动亮度（`gl775` → `gl781`）

- **光感硬件**：实机日志 `usb-console-bl776.txt` 显示屏下光感为 AMS **TCS3407**（`Sensor_Light_TCS3407-...`），经 BCM4775 SSP 传出，S10 的 `LIGHT_SENSOR(9)` 样本为 21 字节（`lux/cct/r/g/b/w/gain/atime/brightness`）。内核在 `hakios.bcm_gps.c` 里解析，并通过 `/dev/hakios-sensors` 交给 `backboardd`（`inject.c` 的 `sensors_thread`），同时用 `PANEL_INFORMATION (0x91)` 把屏幕亮度告诉光感做漏光补偿。
- **`gl778` 现状（`bootable-gl778`，可开机、联动可用但不够流畅）**：内核做自动亮度（`kern.hakios.auto_brightness=1`），把目标写到 `kern.hakios.auto_target`/`auto_seq`，SpringBoard 每 250 ms 轮询后直接一步调用 `BKSDisplayBrightnessSet` 推给 iOS 滑条，所以滑条是跳着走的。
- **`gl779` 实验失败（已回退为 `gl780`）**：开机参数加 `backlight=2`（发布模拟的 `AppleARMBacklight`），想让 iOS 原生 `CoreBrightness` 接管。结果 `backboardd` 每次启动约 0.35 秒后 `SIGSEGV`，反复崩溃（`usb-console-bl779.txt`）。
  - 内核打印：`hakios: signal 11 at 0x1c8, pc 0x1af0a2030, lr 0x1af03a060`。
  - 用 `tmp-analysis-brightness/dscaddr.py` + capstone 反汇编本机 iOS 16.5（20F66）缓存：崩溃在 `CoreBrightness +0x128030`，指令是 `ldr x0, [x8, #0x1c8]`，`x8` 是 nil（调用者 `+0xc0060` 先从 self 的一个成员取对象再传入）。也就是 `CoreBrightness` 找到 `AppleARMBacklight` 之后，要用的某个成员对象是 nil，苹果代码没判空。
  - 推测（未证实）：`CBDisplayContaineriOS` 同时需要 `AppleARMBacklight` 下的 `IOHIDDevice`（`CBDisplayModuleHID`，字符串里有 `DisplayBrightness2Available`、`DISABLE_HID_INTERFACE`），我们没有发布这个 HID 设备。
  - 结论：只发布 `AppleARMBacklight` 不够，反而会崩；`gl780` 回到 `gl778` 的行为（不带 `backlight=2`，内核自动亮度开）。
  - **暂缓计划（以后再做）**：逆向 `CoreBrightness`（补齐 `CBDisplayContaineriOS` 缺失子服务 + MobileGestalt `ambient-light-sensor` 开关）先记下留待以后再做。
- **`gl781` 滑条平滑优化**：在 `userland/src/inject_sb.c`（`libhakios.sb.dylib`）为自动亮度同步加入 30 Hz（33 ms）缓动插值动画（步进 `0.14 * diff`，范围 `0.004..0.035`，同步更新 `BKSDisplayBrightnessSet`），手动拖动或外部改动滑条时立即停止动画不抢手；新增可复用的无损单文件重封脚本 `scripts/repack-ramdisk-file.sh`。

## 5. iOS 原生 CoreBrightness 控制（`gl975`）

- **根因（gl779 崩溃）**：`backboardd` 的 CoreBrightness（20F66）找到 `AppleARMBacklight` 后走 `setColorMitigations` → `-[CBABModuleiOS shouldMitigateHarmony:]`（`0x1af03a028`）；该模块的 `_AABC` 成员为 nil，函数直接读 `[x8+0x1c8]` 导致 `SIGSEGV`（`pc 0x1af0a2030`，fault `0x1c8`）。`refs/hackios-op8pro/docs/subsystems/display.md` 的 iOS 16.5 路线已验证：在 `inject.c` 里把该方法替换为返回 `NO` 即可，且 CoreBrightness 在该 ALS HID 服务（`0xff00/4`，lux 事件 `0xC000B` + `copyEvent`）上运行原生自动亮度。
- **改动**：
  - `drivers/display/panel/hakios.backlight.cpp`：`AppleARMBacklight` 发布 `backlight-control=true` 与 `IODisplayParameters.brightness{min 0,max 65536,value}`；接受 `backlight-level`/`brightness`/`linear-brightness`，按原 `inject_sb.c` 的 floor 8 + 平方曲线把 0–65536 映射为面板 0–255 级（0 为黑，非 0 最低 8）；`backlight=2`（S10 默认）并发布 `IOService("als")`（`PrimaryUsagePage=0xff00`、`PrimaryUsage=4`、`Built-In=true`），让 MobileGestalt 的 `ambient-light-sensor` 为真、设置里出现“自动亮度”；移除探测日志。
  - `userland/src/inject.c`：hook `-[CBABModuleiOS shouldMitigateHarmony:]` 返回 `NO`；ALS HID 服务补充 `ALSSensorType=1`、`Orientation=1`、`Placement=1`、`crgb=false`、`ColorSupport=false`。
  - `drivers/display/panel/hakios.s6e3ha9.c`：`auto_brightness` 默认 0（停止内核 ALS 自动曲线，仍保留 `auto_brightness=1`）。
  - `userland/src/inject_sb.c`：boot-arg `backlight=2` 时跳过 `brightness_bridge`，滑块与自动亮度全部由 CoreBrightness 通过 `AppleARMBacklight` 控制。
  - `scripts/pack-replace-kernel.sh`：cmdline 追加 `backlight=2`（540 字节）。
- **产物**：`libhakios.dylib` 93,864 字节 sha256 `37edb42471e92ea0c51b36e901ba41248fc8a8156cd84fae70aa3729865e9aeb`；`libhakios.sb.dylib` 157,080 字节 sha256 `7e5313ea1bc40b0723692b1dbab7c95363ae83c577c31a9549d9fe1abcf2a137`；新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl975-base.tar` sha256 `ce7bbdc2b15673e565b53531f66874d2aa005dd00e42caf2b7c28b97ee8295fd`（ramdisk 611 条目，仅替换两库，ramdisk sha256 `c3212044468dac7d4786bd22bedab781630fe4264107ec7dde98f7ce8b500338`）；镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl975.tar` 34,140,160 字节 sha256 `4bfcffcc52c352b37df631d6ffb838a7030a04e2bff47bd23a5ae160136b373a`；kernel 16,920,408 字节 sha256 `a69598142e4988dfd7971b4c71ed45445b8ebc6b042733a4675b5b4fc687ecf2`；cmdline 540 字节（`backlight=2` 与 `cp=6` 各 1 次）。
- **验证状态**：待刷机确认设置出现“自动亮度”、遮挡光感/强光下原生自动调节、控制中心滑块直接生效、`backboardd` 不崩溃。
- **gl975 实测与 gl976 修复**：gl975 实机日志 `logs/usb-console-gl975.txt`（COM8 01:57:36 打开，60 s）：可开机、无 SIGSEGV；新 userland ALS 属性已生效（无 `ALSSensorType` missing 日志），`backboardd` 有 `start ALS sync...`/`ALS sync ready`（lines 2717/2723），但 `kern.bootargs`（line 1369）长度正好 608 且止于 `cp_delay=10`，没有 `backlight=2`；line 3809 仍有 `UserEventAgent ... Error calling IOServiceAddInterestNotification for backlight service (0x10000003)`，故设置无自动亮度开关。根因：`xnuloader/loader.c` 在 `boot_args.CommandLine[608]` 先写 `debug=0x8 rd=md0 hakios_kver=...` 等约 80 字符前缀，payload cmdline 只能占 ≤527 字符；gl975 原 cmdline 已 527 字符，尾部追加的 `backlight=2` 被 loader 截掉。gl976：`scripts/pack-replace-kernel.sh` 不再追加，而是把已有 `brightness_bridge=1` token 原位替换为 `backlight=2`（并删除旧的原始 blob 补丁块），同时强制 payload cmdline ≤527 字符；gl976 payload cmdline 519 字符（`backlight=2` 与 `cp=6` 各 1 次、无 `brightness_bridge`），加前缀约 80 字符为 599 ≤607。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl976.tar` 34,140,160 字节 sha256 `1cbac7998e45629bbb2b398b63c17a7338b82edb1ffae05a4099ef9335bec33e`；kernel 16,920,408 字节 sha256 `753379728772e828525816a4a11cf83f3b0b61500933c0e1c91f32f580bb7b5a`；ramdisk/loader.efi/kernel.ver 与 gl975-base 一致（`c3212044...`/`0b127898...`/`dbec63fc...`）；`build-gl976.log` 33 条 warning 与 gl975 一致（0 新增、0 error）。待刷 gl976 验证：`kern.bootargs` 含 `backlight=2`、UserEventAgent backlight 报错消失、设置出现“自动亮度”并原生生效。

## 6. `gl977`：提前创建 ALS HID 服务（修复 `gl976` 自动亮度不工作）

- **`gl976` 实测**：`logs/usb-console-gl976.txt`（COM8 02:09:36 打开，60 s）。设置已出现“自动亮度”，`boot-args` 含 `backlight=2` 1 次（line 1381，599 字节），`UserEventAgent` backlight 报错 0 条，无 SIGSEGV；但打开自动亮度（line 3794 `BKAmbientLightSensorEnableAutoBrightness userInteractedWithUI:YES`、line 3797 `DisplayAutoBrightnessStatus Active:1`）后强光照射期间没有任何新的 `brightness change`/`DisplayBrightness` 更新（只有 line 2676 开机同步 `0.433087` 和 UFS 故障重启后 line 15571 的同步）。
- **根因**：CoreBrightness 的 ALS 初始化早于虚拟 ALS HID 服务可用。日志时间线：`start ALS sync...` line 2675 `33.381581` → `ALS sync ready in 0.00495708s` line 2681 `33.386542`；而虚拟传感器服务仍由 `sensors_thread()` 等 `input_thread()` 的 `sleep(3)` 后设置的 `hid_client` 才创建（`inject.c`），`hakios: sensors: services: light ...` 记录在 line 2786，处于 `33.424` 与 `33.692` 之间（且该日志在 5 个服务全创建后才打印；light 创建与打开仍处在 ALS sync 同一时间窗口）。`waitForALSArrival` 的 `brightness_fixes()` 保持停用（历史上启用会让 backboardd 不接收触摸屏）。
- **改动（只改 userland）**：`userland/src/inject.c` 新增 `make_light_service()`；`sensors_thread()` 启动后只等 1 s（backboardd HID system 在启动后约 0.25 s 已 ready，ALS sync 在约 3.38 s）就用自有 `IOHIDEventSystemClient` 创建/打开「HakiOS ambient light sensor」（保留 `ALSSensorType=1`、`Orientation=1`、`Placement=1`、`crgb=false`、`ColorSupport=false` 与 `copyEvent`），不再依赖 `input_thread` 的 `sleep(3)`；其余加速度计/距离/陀螺/磁力计仍等 `hid_client` 后创建，`make_sensor_services()` 在 light 未创建时仍回退到原 `hid_client` 路径。触摸屏/按钮服务时序和 `input_thread` 未改。未修改内核或 XNU 源码。
- **构建与产物**：
  - userland 构建 `0 warning / 0 error`；`/lib/libhakios.dylib` 93,896 字节 sha256 `58ea1495051432bf9cf60c86c2cb7a9096aa9d7f560c42210f087507efc35977`；`/lib/libhakios.sb.dylib` 未变 157,080 字节 sha256 `7e5313ea1bc40b0723692b1dbab7c95363ae83c577c31a9549d9fe1abcf2a137`。
  - 新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl977-base.tar` 34,119,680 字节 sha256 `2918b37b54c523205f573e0f5ec939f5bd458564aacc82a8099089135e45ed9c`（从 `gl975-base` 的 611 条目逐条目校验，仅 `lib/libhakios.dylib` 替换，其余 610 项逐字节一致；ramdisk 14,954,496 字节 sha256 `c89ac12e30613569b732b236f7fad8c363d6ef1040ac843bd1975c82b1113bbf`）。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl977.tar` 34,140,160 字节 sha256 `191373b3dcff005d8a807aa919ae760f14427933d57859b242d7d76792fe07c0`；kernel 16,920,408 字节 sha256 `4decbdc98f68e3356483e0cb2f7c2c5d33e35af97bac5129b3e8389143a484bc`；cmdline 520 字节/519 字符，`backlight=2` 1 次、`cp=6` 1 次、无 `brightness_bridge`；loader.efi/kernel.ver 与 `gl976` 一致；`logs/build-gl977.log` 33 条已知 warning、0 error。
- **验证状态**：待刷 `gl977`。预期：开机 ALS HID 服务在 CoreBrightness ALS sync 前已就绪；打开自动亮度后，强光/遮挡光感应产生新的 `brightness change`/`DisplayBrightness` 更新并驱动 `AppleARMBacklight` 改变面板亮度，同时触摸屏不被触碰。`usb-console-gl976.txt` 中的 UFS 读超时/SIGBUS/服务重启是独立遗留问题，记录见 `docs/UFS-TIMEOUT-S10.zh.md`。
- **`gl977` 实测与 `gl978` 诊断版**：用户刷 `gl977` 后反馈自动亮度仍不工作但触摸正常，因此自动亮度失败还有第二层原因，不是单纯服务创建时机。`gl978` 只为定位增加临时 `hakios: als diag:` 日志（`grep -c "als diag" libhakios.dylib` = 10）：`sensors_thread()` 输出早期 light 服务是否建立；light 服务 `copyProperty` 首次查询（看 CoreBrightness/event server 是否读 `ALSSensorType`/`Orientation`/`Placement`/`crgb`/`ColorSupport`）、`setProperty`（`ReportInterval` 等）、`copyEvent` 调用；`sensors_thread()` 的 `HAKIOS_SENSOR_LIGHT` 分支输出 lux 样本、`interval` 和事件发送（`send lux=`），以确认强光下光感读数变化、HID 事件发出并被 CoreBrightness 拉取。改动仍只在 `userland/src/inject.c`；产物：`/lib/libhakios.dylib` 94,176 字节 sha256 `12be8645c3f08f5aba107cdf745b5f41d5c3720121897b0b68e81f7c58afcbc4`（`libhakios.sb.dylib` 未变 `7e5313ea...`）；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl978-base.tar` sha256 `77dfe8e320f73895ed8f59d38028a2f91ebe98e7d815dc4f184131420449a74d`（ramdisk 14,954,496 字节 sha256 `b4d288e3f364f5949ccd6107d1d185b06f4fad651f424cc38bdc895d80bad405`，611 条目仅替换 libhakios.dylib）；镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl978.tar` 34,140,160 字节 sha256 `d9092788799906e76573575e474b2163c35abe02830ad05c1c5b55e45aaf7918`；kernel 16,920,408 字节 sha256 `99fbc6e617c180caa33fa715e19115cfce1696f4ce7ebd6274dc11d603796ffa`；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次、无 `brightness_bridge`）；userland 0 warning/0 error，`logs/build-gl978.log` 33 条已知 warning、0 error。诊断日志为临时，定位后下一版清除并修复。
- **`gl978` 诊断实抓与 `gl979` 诊断**：`logs/usb-console-gl978.txt`（1,404,098 字节，11,186 行）显示：`hakios: als diag: early light service 0x100c4e090`（line 2514，约 08:00:30.09，已在 `ALS sync` 之前）；CoreBrightness 于 line 2568-2573 查询 `ALSSensorType`/`Orientation`/`Placement`/`crgb` 均返回 value；light 样本 lux 从 25 升到 18835（强光，cct 从 0 变 2410 等）并发出 100+ 次 ALS HID 事件；但 ALS 服务的 `interval` 始终为 -1（无 `ReportInterval` 设置），`copyEvent` 仅在 line 2684 被调用一次 `type=3 -> none`，此后没有任何 ALS `copyEvent`；`DisplayBrightnessAuto` 在 line 4525/4759 被置 0/1，整个抓取期没有任何 ALS 引起的 `[Backlight] brightness change`/`DisplayBrightness` 更新（只有末尾 line 11043 的屏幕自动变暗 factor 0.05 与 line 11074 恢复到 1.0），`UserInteractedWithUI` 仅在 line 3962 被置 1 后再无归 0。结论：服务时序已修复、光感和 HID 事件发送正常，但 CoreBrightness 自动亮度模块没有消费 ALS 样本。`gl979` 为诊断版：`userland/src/inject.c` 在 `sensors_thread` 中 sleep(1) 后，等待 `CBABModuleiOS` 类出现并 dump `CBABModuleiOS`/`CBALSEvent`/`CBALSService`/`CBDisplayContaineriOS` 方法与 ivar；hook `CBABModuleiOS addHIDServiceClient:`、`handleALSEvent:`，`CBDisplayContaineriOS addHIDServiceClient:`，`CBALSEvent initWithHIDEvent:` 记录调用；`mitigate_harmony` 检查 `self+0x20` 的 AABC 指针，非空时调用原 `shouldMitigateHarmony:` 并记录返回值，为空仍返回 NO 防崩溃；`drivers/display/panel/hakios.backlight.cpp` 临时用 `hakios_say` 记录 `AppleARMBacklight::setProperties` 收到的每个 key/数值与 `take` 的 raw/level/err（上限 120 条）。所有 `als diag` 日志均为临时诊断，定位后清理。产物：`/lib/libhakios.dylib` 95,192 字节 sha256 `a840e15570cf837377413f2807c5553bcbd58e147390eb3b5b49a1230e361396`（`libhakios.sb.dylib` 未变 `7e5313ea...`）；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl979-base.tar` 34,119,680 字节 sha256 `f992908e634ade11301ee7c84f2fd7fc2069ba757cf0531aa22a1bcff8be67c2`（ramdisk 14,954,496 字节 sha256 `2c05651fbe912526ddb7139d26c8d1887ed5d426b03fb36fee81cea008e395c4`，611 条目仅替换 libhakios.dylib，其余 610 项一致）；镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl979.tar` 34,140,160 字节 sha256 `feff2b0871bcdd941665ff2853365b6d391204b9fde439a77558a7e74068374d`；kernel 16,920,440 字节 sha256 `d6332838c9c6f51ea5ebcca6057f9e1f209725057b2570f102a7ab37953b440f`；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次、无 `brightness_bridge`），loader.efi/kernel.ver 同 gl976；userland 0 warning/0 error，`logs/build-gl979.log` 33 条已知 warning、0 error。待刷 gl979 实抓定位 CoreBrightness 自动亮度未消费 ALS 的原因并验证 `AABC` 非空时恢复原方法能否恢复自动亮度。
