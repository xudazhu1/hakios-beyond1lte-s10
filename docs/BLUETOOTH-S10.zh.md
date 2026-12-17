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
