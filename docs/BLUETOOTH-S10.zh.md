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

## gl885 好/坏两次日志对比与 gl886（开机早期蓝牙变灰）

- **日志**：`logs/usb-console-gl885-1.txt`（好；COM8 20.2 s 打开，抓取 90 s，12753 行）与 `logs/usb-console-gl885-2.txt`（音量下+电源 10 s 强制重启后“蓝牙不可用/灰色”；COM8 19.4 s 打开，抓取 150 s，11653 行）。
- **底层完全一致**：两份日志中内核蓝牙驱动全部成功：`bt: bt=7` → `bt: 4: BT_EN an output, low; 500 ms ...` → `bt: 4: BT_EN high ...` → `bt: 4: UMSTAT 11 (CTS asserted)` → `bt: 5: HCI_Reset` / `Read Local Version` / `local name "BCM4375B1"` → `bt: 6: vendor:/firmware/bcm4375B1_murata.hcd: 176645 bytes, 1261 records`（1260 Write_RAM）→ `bt: 6: before the patch 0.17.17 build 0, after it 0.17.17 build 173` → `bt: 7: Update_UART_Baud_Rate (fc18) 4000000`（`fc45` 回 status 01 忽略）→ `bt: 7: Write_BD_ADDR (0xFC01) ..:..:..:..:1b:a9 from the phone's efs:/bluetooth/bt_addr` → `bt: 7: the chip's address ..:..:..:..:1b:a9; kept powered` → `bt: done (0 receive errors, 0 bytes not a packet)`；BlueTool 同样 `Opening com.apple.uart.bluetooth @ 4000000 baud`、`fake port: command 1001/1009`、`Bluetooth Address: ac:1f:00:b1:75:43`；bluetoothd 同样 `bt: com.apple.uart.bluetooth: connected (unit 1) by pid 217/215, the chip at 4000000 baud`、前三个 HCI 包、`Update Dynamic Store with state On	 value 1`，且 bluetoothd 一直运行无崩溃/退出。说明 gl885 已解决强制重启后的芯片复位/初始化问题（强制重启虽不经 `loader_return()` quiesce，但 `BT_EN` 500 ms + identify 重试已足够）。
- **真正差异是时间点**：两次系统都在开机约 46 s 启动设置 App（`Preferences[200]` 08:00:44.7 / `Preferences[155]` 08:00:46.4）。log1 的 `bt: done` 在 08:00:43.1 前（bt 节点已发布），`bluetoothd` 前三次 `bluetoothd: No bluetooth on this device.` 退出后 pid 217 于 08:00:52.2 成功、BlueTool 52.36 s、connected/`state On value 1` 在 08:01:23.1（约系统 83 s）；log2 设置打开时 bt 驱动仍在下载 patch（第 3 次 `No bluetooth on this device.` 在 08:00:51.78 附近，pid 215 于 08:01:03.2 才成功），BlueTool 63.35 s、connected/`state On value 1` 在 08:01:34.1（约系统 94 s）。log2 中设置 App 在蓝牙节点出现前打开，蓝牙项显示“不可用（灰色）”且不自动刷新；即使用户看到的是开机几分钟后的灰色，底层 bluetoothd 已在 94 s 前 `state On value 1`，用户“把设置划掉、重新进入设置，蓝牙好了”证实是**蓝牙服务就绪太晚（开机 43–52 s 才发布 `"bluetooth"` 节点）+ 设置页早期灰不刷新**，不是芯片/驱动不可用。
- **耗时来源**：`patch()` 在 115200 波特率下发送 `.hcd` 的 1261 条记录（约 176 KB，传输下限 ~15.3 s，加上每条 HCI 命令/响应，`bt: 6:` 每 100 条约 1.6 s），直到 `stage7()` 才 `raise_baud(4000000)`；`bluetoothd` 前三次启动时节点尚未发布而 `No bluetooth on this device.` 退出，launchd 延后重试，把最终 `state On` 推到 83–94 s。
- **gl886 修复**：`drivers/bluetooth/bcm4361/hakios.bcm4361_bt.c` 在 `Download Minidriver (fc2e)` + 50 ms 之后、发送 1261 条记录之前调用新增 `early_baud_try(4000000)`：尝试 `Update_UART_Baud_Rate (fc18) 4000000`，若芯片接受（status 0）则切 UART 到 4 Mbaud，后续 1261 条记录以 4 Mbaud 发送（传输 <1 s）；若被拒/无应答（如 `status 01` 或超时）则 `early_baud_try` 返回 0，保持 115200 原流程不动。新增 `identify_after_patch()`：`Launch_RAM` 后先按当前速率 `identify()`，失败且 `link_baud != BAUD` 时切回 115200 再试（兼容 patch 固件保持 4M 或 ROM 回 115200 两种情况）；`stage7()` 改为 `link_baud != baud` 时才再 `raise_baud()`，回退与 `chip_reinit()` 的速率判断改 `link_baud`；若 fc18 被接受但 4M 无应答（返回 -1、`early_baud_failed`），`bt_thread` 断电 1 s 后以 `early_baud_disabled=true` 禁掉提前升速、重新 `power_on()`/`identify("5")`/`patch()`。`link_baud` 定义提前到 `patch()` 之前；保留 gl885 的 BT_EN 500 ms、`identify("5")` 1 s 重试、临时 `bt:` 诊断日志、XNU `loader_return.c` 的 `hakios_bcm4361_bt_quiesce()` 与 cellular 诊断。
- **产物**：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl886.tar`，SHA-256 `7d8fe8f82e9458fb51c0cf648c5b825351d5fa37df3b4fbc56aec33cb9b5365d`；kernel 16916880 字节；基底 `gl884-base.tar`（ramdisk/loader 与 gl885 相同）；cmdline 519 字节（`cp=5 cp_nv=2 cp_rfs=1 cp_apn=ctnet cp_delay=10`，无 `autounlock`）。
- **验证**：刷 gl886 后看日志 `bt: 6: trying Update_UART_Baud_Rate (fc18) 4000000 before the patch records`：若下一行是 `bt: 6: early fc18 took: the patch records go at 4000000 baud ...` 则提前升速成功，`bt: 6: 100 of 1261` 到 `bt: done` 耗时大减、`HakiosBTNodeStart`/`bluetoothd` 首次启动（约 21–32 s）即成功且不再有 3 次 `No bluetooth on this device.`，强制重启进桌面后打开设置蓝牙不再变灰；若是 `bt: command fc18: status 01` / 无应答则芯片不支持提前升速（本版安全退回 115200 原流程），需另做提前发布 `"bluetooth"` 节点并让 BlueTool 等待的 gl887 方案。
