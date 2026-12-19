# Galaxy S10 (`beyond1lte`) 蓝牙（BCM4375B1）打通笔记

## 结论与可用里程碑
- **可用里程碑**：`bootable-gl784`
  - 镜像：`D:\project\hakios\dist\boot-beyond1lte-batt-c8-gpu-gl784.tar`
  - SHA-256：`20bf18056cff640c6316148ef4eb3ded6632830e814096555aa08fcceb91db23`
  - 主仓库 (`scion-kernel`)：`d343b55`（tag `bootable-gl784`）
  - XNU 仓库 (`xnu-8796.121.2`)：`a5438da`（tag `bootable-gl784`）
- **实机验证**：设置中蓝牙开关正常，可扫描、配对、连接索尼蓝牙耳机（含 Wireless iAP 特性）且不卡 UI，A2DP 音频稳定播放有声音。

---

## 问题 1：蓝牙显示“不可用”（`gl782` 修复）

### 根因
- 硬件、UART_BT（`0x10840000`）、`BT_EN`（`CMGP gpm8-0`）、`BT_WAKE`（`gpg2-0`）及 `bt=1..5`（`HCI_Reset`、`Read Local Version`、识别 `BCM4375B1`）均正常。
- 但在 `bt=6` 加载固件补丁和 `bt=7` 读取本机 MAC 地址时，[hakios.bcm4361_bt.c](file:///D:/project/hakios/src/scion-kernel/drivers/bluetooth/bcm4361/hakios.bcm4361_bt.c) 硬编码了 S9 的大写 GPT 分区名 `"VENDOR"` 和 `"EFS"`。
- S10 的 GPT 分区名为小写 `"vendor"` / `"efs"`，导致 `ext4: VENDOR: cannot be read (5)`，所有 `.hcd` 查找失败，驱动主动给芯片下电，未注册 `"bluetooth"` IORegistry 服务，`bluetoothd` 报 `No bluetooth on this device.` 退出。

### 修复（`gl782`，`bootable-gl782` = `3482a8f` / `4f04340`）
- 在 `EXYNOS_GPIO_CMGP_PA`（S10）编译条件下：
  - `module_patch()` 默认固件分区改为 `"vendor"`（仍支持 `bt_vendor_part=` 覆盖），成功加载 `vendor:/firmware/bcm4375B1_murata.hcd`（1260 条记录，`"BCM4375B1 Beyond 1RH Ant0 [Baseline: 0173]"`）。
  - `set_own_address()` 优先读取 `efs:/bluetooth/bt_addr`（失败再回退 `EFS`），成功通过 `Write_BD_ADDR (0xFC01)` 写入真实蓝牙 MAC，并稳定提速至 `4000000` baud。

---

## 问题 2：连接索尼蓝牙耳机瞬间 UI 卡死、20 秒后蓝牙无限转圈（`gl783` → `gl784` 修复）

### 根因（串口日志 `usb-console-bl782.txt` / `usb-console-bl783.txt` + `bluetoothd` 反汇编实锤）
1. 索尼蓝牙耳机支持 Wireless iAP，`bluetoothd` 在建立连接时触发 Wireless iAP 路径，因本机没有 `accessoryd`（`com.apple.accessories.transport-server` 不存在）且 `openpty` 被 `libhakios.bluetoothd.dylib` 拒绝，进入错误分支 `bluetoothd+0x4eaa7c`（`"Could not establish connection to IAP"`）。
2. **苹果 `iOS 16.5` `bluetoothd` 自身存在非递归锁自死锁 Bug**：
   - `bluetoothd+0x4eaa9c` 调用 `0x100208dc0` 锁住全局非递归互斥锁 `StackMutex`（位于 `bluetoothd + 0x84b010`）；
   - 紧接着在持锁状态下于 `0x1004eaab0` 调用虚函数 `0x1004ea24c` 清理 IAP；
   - `0x1004ea24c` 在 `0x1004ea26c` 又调用 `0x100208dcc` **在同一线程内第二次加锁同一把非递归 `StackMutex`**，导致 100% 必现自死锁（`ustacks` 显示 `thread 0xc09`/`0xc0c` 自身为 owner 却卡在 `psynch_mutexwait`）。
3. `StackLoop` / `RxLoop` / `TxLoop` 及所有 IPC 线程全部阻塞在 `StackMutex` 上 → 设置 UI 瞬间卡死 → 20 秒后看门狗（`bluetoothd+0x5d7e1c`）触发 `SIGABRT` 强杀 `bluetoothd`，蓝牙开关进入无限转圈。

### 修复（`gl783` → `gl784`）
- 在 [inject_bluetoothd.c](file:///D:/project/hakios/src/scion-kernel/userland/src/inject_bluetoothd.c)（`libhakios.bluetoothd.dylib`）中通过 `__DATA,__interpose` 拦截 `pthread_mutex_lock` / `pthread_mutex_trylock` / `pthread_mutex_unlock`：
  - 仅针对 `bluetoothd` 的全局 `StackMutex`（`bluetoothd_base + 0x84b010`）维护 `_Thread_local int stack_lock_depth` 实现线程级可重入保护；
  - 不修改原生 `pthread_mutex_t` 结构类型，因此 `TxLoop` 的 `pthread_cond_wait` 与看门狗的跨线程 `pthread_mutex_trylock` 均保持原生行为。
- **踩坑记录（`gl783` → `gl784`）**：`gl783` 误用 `_dyld_get_image_header(0)` 获取主镜像基址，在 `DYLD_INSERT_LIBRARIES` 注入下拿到了 dylib 自身基址导致地址错位；`gl784` 改为遍历 `_dyld_image_count()` 按 `filetype == MH_EXECUTE` 精确匹配 `bluetoothd` 主镜像基址，一次验证通过。
## 问题 3：普通重启后蓝牙不可用（`gl885` 修复，待实机验证）

- **现象（用户反馈）**：Odin 刷机/断电后的第一次开机蓝牙可用；之后普通重启开机特别快（像安卓软重启），但蓝牙变成不可用。gl884 的 `logs/usb-console-gl884.txt` 中 BlueTool 没有成功记录（`marconi-bt: Unable to match bluetooth service in device tree.` / `Not a valid MAC address (all 00s).`），且 bt 驱动日志当时被 `hakios_noop_say` 静音，看不到卡在哪一步。
- **原因分析**：S10 的 loader（`xnuloader/platforms/beyond1lte.c`）没有 `recovery_pmu`/`pmu_swreset`，重启走 `loader_return()` → `platform_restart()` → UEFI `ResetSystem(EfiResetCold)`；`xnu-src/.../osfmk/arm64/loader_return.c` 的 quiesce 序列有 Wi-Fi/Modem/audio/camera/PCIe 等，但**没有蓝牙**，重启时 `BT_EN`（CMGP gpm8-0）保持高，BCM4375 继续运行已下载 patch 的 4 Mbaud 固件。下次启动 `hakios.bcm4361_bt.c` 的 `bt_thread` 把 UART 设回 115200，`power_on()` 只把 `BT_EN` 拉低 10 ms 再拉高（不足以让芯片掉电复位），`identify("5")` 在 115200 发 `HCI_Reset` 无应答 → `bt_thread` 走 `done:` 关掉芯片并放弃，`HakiosBTNodeStart` 未调用，`bluetoothd` 报无蓝牙；而 Odin 刷机/第一次开机前芯片已断电，回到 ROM 默认 115200，所以首次可用。
- **修复（gl885）**：
  1. `drivers/bluetooth/bcm4361/hakios.bcm4361_bt.c`：新增 `hakios_bcm4361_bt_quiesce()`（S10：`BT_EN_OUTPUT_LOW()`、`BT_WAKE` gpg2-0 拉低、`powered=false`；S9 分支空函数不动 expander）；`BT_EN` 低电平时间 `10 ms` → 新增 `#define BT_EN_OFF_MS 500`（`power_on()` 拉低 500 ms 后再拉高）；`bt_thread` 中首次 `identify("5", &rom)` 失败时 `power_off()` → `sleep_ms(1000)` → `uart_set_baud(BAUD)`/`link_baud=BAUD`/`fifo_reset()` → `power_on()` 再试一次；临时恢复 `bt:` 诊断日志（去掉 `#undef say`/`hakios_noop_say`，`say` 使用 `hakios_say`，验证后按规矩恢复静音）。
  2. `drivers/core/hakios.stubs.c`：`#ifndef HAKIOS_BCM4361_BT` 下补 `void hakios_bcm4361_bt_quiesce(void) {}`。
  3. XNU `osfmk/arm64/loader_return.c`：声明 `extern void hakios_bcm4361_bt_quiesce(void);` 并在 quiesce 序列 `hakios_wifi_quiesce()` 之后调用 `hakios_bcm4361_bt_quiesce();`（重启前给 S10 蓝牙芯片断电）。
- **产物**：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl885.tar`，SHA-256 `f8d37471b615f48865bb39d075b8cc0744c33c32b986daf110d40c9ed688a8b9`；kernel 16916768 字节；基底 `gl884-base.tar`（ramdisk/loader 与 gl884 相同）；cmdline 519 字节（`cp=5 cp_nv=2 cp_rfs=1 cp_apn=ctnet cp_delay=10`，无 `autounlock`）。
- **验证**：刷 gl885 后①第一次开机确认蓝牙可用；②普通重启 2–3 次，确认每次开机都很快且蓝牙仍可用；串口日志中每次启动应出现 `bt: 4: BT_EN an output, low; 500 ms ...`、`bt: 7: the chip's address ... kept powered`，若有 `bt: 5: no answer at 115200` 应能看到 1 s 重试后成功。验证通过后清理 `bt:` 诊断打印、恢复 `hakios_noop_say`，再打包提交。

- **gl885 实机反馈（首次可用、强制重启后不可用）**：`gl885` 实机反馈（2026-12-19）：Odin 刷入后第一次开机很快（COM 口出现不到 20 s 就进桌面，以前约 1 分钟），蓝牙不是不可用——起初显示关闭，转圈一会儿后打开可用；用户说明蓝牙开、关都要转圈一会儿是已知问题，现在不修，记录在此。用户一直用“音量下+电源 10 秒强制重启”（iOS 系统内的重启点完后黑屏转圈完圈就不动、COM 口也不掉，故不用它，记为已知问题）。**强制重启后开机照样快，但蓝牙变成不可用；多次强制重启仍不可用。** 用户还澄清：从 Odin 刷 boot 后开机也很快，且每次强制重启进 download 模式 userdata 卷都不会坏、117 GB 储存空间保留；重刷 gl884 后 Odin 自动重启也很快且蓝牙照样不可用——“开机快”可能与 userdata 卷顺利保留有关，跟蓝牙不一定相关，不作为蓝牙判断依据。分析：用户实际用的是硬件强制重启，不经过内核 `halt_all_cpus`/`loader_return()`，所以 gl885 加在 `loader_return.c` 中的 `hakios_bcm4361_bt_quiesce()` 在强制重启时不会执行；gl885 已恢复 `bt:` 诊断日志（`bt: 4/5/6/7`），需抓一次强制重启后蓝牙不可用时的串口日志确认卡在哪一步（如 115200 HCI_Reset 无应答且 1 s 重试仍失败、还是 patch/地址/用户态阶段），再针对性做 gl886（强制重启场景下在开机时把芯片从旧的 4 Mbaud/已 patch 状态恢复，而不能只依赖重启前 quiesce）。
