# 蜂窝网络与 VoLTE（S10 / Exynos 9820 / Shannon S5000AP）调研与计划

> 开始：2026-12-18。当前状态：阶段 0 `gl857` 与阶段 1 `gl859-diag` 均已实机通过（`bootable-gl857`、`bootable-gl859`）；
> `gl860-diag` 走通 9820 `cp_init`/BOOT，`gl861-diag` 确认 MAIN 的 256 KB 块 EIO，`gl862-diag` 定位为单块尾部请求 `OCS 27`，
> `gl863-diag` 对齐 32 块读取后所有块读成功但 MAIN 回读 CRC 不符；`gl864-diag` 实机证明 UFS 读出的 MAIN 数据完全正确且稳定。
> `gl866-diag` 证实每片写入立即正确、整段 MAIN 之后被持续改写；`gl867-diag` 改在 CP 复位时加载后仍被改写，且立即比较抓到
> 一处差异：`RADIO 字节 0x1ff2460: wrote 44, read 00` → 对应 CP 物理地址 **0xF2000040**，正好落在 HakiOS 原生 UFS own 模式的
> 4 MB 私有内存 `0xF2000000`（`ufs: own: memory: 4096 KB at f2000000`）内——**根因是该 UFS 缓冲区位于 S10 CP 的 `modem_if`
> （0xF0000000..0xFB900000）之中，加载 CP 镜像写到此处时覆盖了 UFS 自己的槽缓冲/描述符**（也解释此前 OCS 27 与 CRC 漂移）。
> `gl868-diag` 把 exynos9820 UFS own 模式内存移到低端库空档 **0xE8000000**（4 MB）后，**实机阶段 2 完全通过**：
> 启动日志 `ufs: own: memory: 4096 KB at e8000000`；BOOT/MAIN/VSS 的 RADIO 读出、CP 内存回读与 TOC CRC 三者完全一致
> （MAIN `0x86a61c5e`，100 ms 后不变）；`cp_init`（`CP_CTRL_S 0 -> 0x8`、`CP_STATUS 0x1`、`CP_CONFIGURATION 0x1`、`CP_IN 0x10`）后
> SMC mode 2 回答 `0xb`、签名检查 `0x100` 经 76 次 mode 8 续跑后回答 0、mode 0 安全校验回答 0 → `state=2`、`stage 2 done`
> （`bootable-gl868` tag 已打）。`gl869-diag` 在镜像已通过安全校验的前提下首次启动 CP（`cp=3`），**实机阶段 3 完全通过**：
> `AP2CP_CFG 0→1` 后 5 ms 出现 boot loader state 1，`BOOT` 握手两问 `0x900d→0xa00d`（3 ms）/`0x9f00→0xaf00`（1 ms）均如 Android daemon 预期；
> 主程序 `INIT_START` → 写 10 通道 SBD 环表（`table ends at 36316 of 65536`，`buffers at 4374528 of 5242880`）→ `PIF_INIT_DONE` → `PHONE_START: THE CP IS UP`
> （state word `0x22`，active 1；未发 `INIT_END` 故不断重复 PHONE_START，共 201 次），观察 20 s 后 `state=3` 并安全复位 CP（`CP_STATUS 0, CP_CONFIGURATION 0`）；
> 全程未写闪存（`bootable-gl869` tag 已打）。`gl870-diag` **删除开机自动解锁**（`inject_sb.c` 去掉 `autounlock` 读取与 10 秒后自动 `unlock()`，重编 `libhakios.sb.dylib` 并用 `repack-ramdisk-file.sh` 仅替换 ramdisk 中该文件生成新基底 `gl870-base.tar`；`pack-replace-kernel.sh` 打包时去掉 cmdline 的 `autounlock=`）
> **实机验证通过**：开机正常、日志无 `hakios: unlock`/`autounlock`（未调用自动解锁），`[gl870-diag]` 阶段 3 仍完整通过（`AP2CP_CFG 0→1`、boot loader 5 ms、握手 3 ms/1 ms、`INIT_START`、10 通道环表、`PIF_INIT_DONE`、`PHONE_START: THE CP IS UP`、201 次重复、20 s 后复位；`bootable-gl870` tag 已打）。
> `gl871-diag`（`cp=4 cp_nv=2 cp_delay=10`）**实机首次走通阶段 4 的 NV 与 link 部分**：EFS 只读读取成功（`EFS 20971520 bytes, ext4 blocks of 4096; the file 1048576 bytes, CRC-32 0f3c..., 44 ms`，复制到 CP 内存 `0x5600000`）；阶段 2/3 通过，`LOW POWER MODE` 与 `INIT_END` 发出后 CP 351 ms 停止重复 `PHONE_START`（`it took it, the link is up`），`state 4`；随后 CP 发来一条 FMT 通知（channel 235 group 0x13 number 0x05 type 0x3，18 字节）和一条 RFS 请求 `command 0xb, id 1, 25 bytes`，因阶段 4 之前只应答 NV 读/写与 OPEN FILE（`cp_rfs` 未开）而未答；5 s 内未收到 `PHONE STATE` 回复，安全停止并复位 CP（`stopping the CP (it did not confirm low power mode)`）。查 `libsamsung-ipc` `rfs.h`：`cmd 0x0b` 即 `IPC_RFS_UNLINK_FILE`（`0x420b` 的低字节，与观察到的 NV read=1/write=2/open=0x11 一致）——CP 启动后先请求删除某个 EFS 文件并在等应答。
> `gl872-diag`（`cp=4 cp_nv=2 cp_rfs=1 cp_delay=10`）**实机阶段 4 完全通过**：EFS `/nv_data.bin` 只读读取成功并填 CP `0x5600000`；`LOW POWER MODE`+`INIT_END` 后 link up；CP 第一个 RFS 请求 `UNLINK FILE (id 1, 25 bytes in all)` 路径 `path_len 15`（可打印 `DELETE_ALL_VIS.`）被回 `not there` (ENOENT)（未动任何 EFS 文件），CP 随即回复 `a general response to group 0x1 number 0x7 type 0x1: result 0x8000` 与 `PHONE STATE 1 (low power mode: the radio is off)`；其后 3 个 OPEN FILE（`CP_AUDIO_SLSI_OMC_AUDIODATA.bin`、`CP_OMC_AUDIO_SLSI.bin`、`CP_AUDIO_SLSI.bin`）与 CLOSE FILE 均被回 ENOENT，CP 继续运行；版本回答 `G973NKOU7HWD1`/`MP 0.700`/`20190320`、频段 `02 ff ff ff ff ff ff ff`；CP 两次 NV WRITE（offset 0x80000/103920 字节、offset 0/76028 字节）仅写入 RAM 副本并应答成功；SIM 状态 `00 00`→`82 00`→`83 00`、`SIM card type: 02 00`；上行环 `FMT rp 3 wp 3 of 16, RFS rp 9 wp 9 of 16` 均被读走；25 s 后 `stopping the CP (the watch is over, or asked to)` → `THE CP IS IN RESET`，未写闪存、无 panic（`bootable-gl872` tag 已打）。
> 已打包 `gl873-diag`（`cp=5 cp_nv=2 cp_rfs=1 cp_delay=10`）：**进入阶段 5（网络 / SIM 注册）**——沿用驱动已有的阶段 5 逻辑，在 CP 处于低功耗模式且 SIM 状态 ready（0x82/0x83）后请求 FMT `PHONE STATE` 的 `NORMAL` 模式（数据 `02 02`，**射频开启，基带用当前 SIM 搜索并注册网络**），记录注册状态（`REGISTRATION`）、服务网络运营商代码（`SERVING NETWORK`）、信号（`SIGNAL`）、SIM 状态等；最多等 90 s 注册（注册后两分钟）然后请求回低功耗并确认后复位 CP；仍只用 EFS 只读与 RAM 副本（`cp_nv=2`、`cp_rfs=1`），不写分区、不删文件。待刷机抓日志确认能注册到网络并读到运营商/信号。

## 0. 目标与现状

- 目标：在 HakiOS（XNU on Galaxy S10 SM-G973N，`beyond1lte` / Exynos 9820）上打通蜂窝网络（SIM / 注册 / 信号 / LTE 数据）与 VoLTE（IMS）。
- 现状：
  - `CommCenter` 需要 Apple 的 `AppleBasebandPCI` / `AppleIPAppender` 驱动（PCIe + QMI），本移植没有，所以在 `userland/mkjobs.py` 的 DENY 里；
    `telephonyd`（`userland/src/telephonyd.m`）临时顶替 `com.apple.commcenter*.xpc`，回答“无 SIM/无服务”。
  - `inject_sb.c` 已把状态栏信号条接到 `kern.hakios.cellular_bars`；`drivers/modem/hakios.cell.c` 有 `en1` ARP/DHCP 方案（来自 POCO/Qualcomm MPSS 路线）。
  - 本仓库已有 S9（Exynos 9810）的 Shannon 驱动 `drivers/modem/hakios.shannon.c`（`cp=N`，7 个阶段，117 KB），但针对 9810 `ss360ap`、硬编码 S9 地址，且未给 `beyond1lte` 启用（`CONFIG_HAKIOS_SHANNON` 默认 n）。
  - S10 的 CP 是 **Samsung Shannon S5000AP**（Samsung `modem_v1` 称 `s5000ap` / `SEC_S5000AP`，`mif,modem_type=11`），集成在 Exynos 9820 内，AP/CP 共享 DRAM + mailbox + SIPC5/SBD 环形队列。

## 1. 硬件事实（来自三星 GPL 内核 + beyond1lte 设备树）

来源：`ExtremeXT/android_kernel_samsung_exynos9820`（LineageOS GPL 内核）的
`arch/arm64/boot/dts/samsung/exynos9820-beyond1lte_eur_open_26.dts`（与 `kor_26.dts` 仅 phandle/iod id 差异）、
`drivers/misc/modem_v1/{modem_ctrl_s5000ap.c,link_device_shmem.c,link_device_memory_sbd.c,modem_main.c,include/sipc5.h}`、
`drivers/misc/mcu_ipc/{mcu_ipc.c,shm_ipc.c,regs-mcu_ipc.h}`、
`drivers/soc/samsung/cal-if/{pmucal_cp.c,pmucal_cp.h,exynos9820/pmucal_cp_exynos9820.h}`。

### 1.1 保留内存与共享内存布局

| 区域 | 物理地址 / 大小 | 说明 |
|---|---|---|
| `modem_if` | `0xF0000000` + `0xB900000`（185 MB，`0xF0000000..0xFB8FFFFF`） | CP 代码/数据/VSS/L2B/IPC/Vparam，`reg = <0x0 0xf0000000 0xb900000>` |
| `cp_ram_logging` | `0xFB900000` + `0x2000000`（32 MB，`0xFB900000..0xFD8FFFFF`） | 紧接 `modem_if`；两者合起来 `0xF0000000` + `0xD900000` |
| `modem_spare` | `0xD0000000` + `0x1600000`（22 MB） | 不要用作 payload 落点 |
| `debug_snapshot` 日志 | 从 `0xFD900000` 起（header/log_kernel/...） | 紧接 CP 区之后 |
| `abox-rmem` | 动态分配，`size = 0x3C00000`，`alloc-ranges = <0xC0000000 0xE0000000>` | S10 音频目前不用 calliope/该区 |
| 低端 DDR | `0x80000000..0x100000000` | 另有高端 bank `0x8_80000000`、`0x9_00000000` 各 2 GB |

`shmem` 节点（`samsung,exynos-shm_ipc`）：`cp_size=0x7800000`（120 MB）、
`vss_offset=0x7800000, size=0x800000`（8 MB）、`l2b_offset=0x8000000, size=0x3200000`（50 MB）、
`ipc_offset=0xB200000, size=0x500000`（5 MB）、`zmb_offset=0, zmb_size=0`、`vparam_offset=0xB700000, size=0x200000`（2 MB）。
（与 S9 的 `ss360ap` 不同：S9 是 IPC `0x8000000`、ZMC 在 `0x8500000` 11 MB；S10 的 IPC 在 `0xB200000`，中间是 50 MB L2B。）

### 1.2 SIPC5 / SBD / iodevs

- `mif_pdata`（`compatible="sec_modem,modem_pdata"`）：`mif,name="s5000ap"`、`modem_net=0 (UMTS)`、`modem_type=11`、`ipc_version=50`（SIPC 5.0）、
  `link_types=0x200 (LINKDEV_SHMEM)`、`link_name="shmem"`、`link_attrs=0x7C9`（`SBD_IPC | DPRAM_MAGIC | MEM_BOOT | MEM_DUMP | BOOT_ALIGNED | DUMP_ALIGNED | XMIT_BTDLR`）。
- 共享内存区域 `shm_ipc.c` 在 probe 时会尝试读区域偏移 `0x200 + 0xA0` 的镜像自带内存表（MEMn），有效时代替 DT 值。
- SIPC5 帧（`include/sipc5.h`）：byte0 配置字（高 5 位 `11111` 起始标记；低 3 位 `PADDING`/`EXT_LEN`/`CTL` 标志），byte1 通道，byte2-3 长度（LE）；
  可选 control 字节或 2 字节扩展长度 → 头部 4/5/6 字节；`LINK_ATTR_IPC_ALIGNED` 时按 4 字节对齐。
- iodev 通道：`umts_ipc0/1` FMT ch 235/236、`umts_rfs0` RFS ch 245、`rmnet0..7` RAW ch 10..17（网络数据）、`multipdp*` ch 0（多路复用）、
  `umts_boot0` BOOT ch 215、`umts_ramdump0` DUMP ch 225、`umts_csd` ch 1、`umts_router` ch 25、`umts_dm0` ch 28、`umts_cass/smd4/umts_ciq0` 等；
  与本仓库 S9 驱动里的 SIPC5 常量一致（boot 215、fmt 235、rfs 245、data 10 起）。

### 1.3 Mailbox / AP2CP_CFG / 中断

- `mailbox_cp`：`0x15920000` + `0x180`（`samsung,exynos-shd-ipc-mailbox`，`mcu,name="mcu_ipc_cp"`，`mcu,id=0`，SPI 41）。
  寄存器布局与 `regs-mcu_ipc.h` 相同：INTGR0/INTCR0/INTMR0/INTSR0 在 `0x08..0x18`，INTGR1.. 在 `0x1C..0x2C`，ISSRn 在 `0x80+4n`。
- `ap2cp_cfg_addr = <0x15020000>`（S9 是 `0x14820000`）。
- `mif_pdata` 中断：`CP2AP_WAKEUP` SPI 375、`DIT_BUS_ERR/RX_DONE/TX_DONE` SPI 68/67/66；`mif,int_ap2cp_{msg,wakeup,status,active}=0,1,2,3`，
  `mif,irq_cp2ap_{msg,status,active}=0,2,3`，`perf_req_cpu/mif/int=5/6/7`，`wakelock=8`，`ratmode=9`。
- mailbox 字：`mbx_ap2cp_msg=0`、`mbx_cp2ap_msg=1`、`mbx_ap2cp_united_status=2`、`mbx_cp2ap_united_status=3`、
  `mbx_cp2ap_dvfsreq_{cpu,mif,int}=5/6/7`、`mbx_ap2cp_kerneltime=9`（与 S9 一致）。
- 状态位（`sbi_*`）：`cp_status` mask `0xF` pos 1、`lte_active` pos 5、`cp_wakelock` pos 6、`cp_evs_mode` pos 7、`cp_rat_mode` mask `0x3F` pos 26；
  `pda_active` pos 5、`ap_status` mask `0xF` pos 1、`sys_rev` mask `0xFF` pos 6（默认 `cp_rev=26`）、`ds_det` mask `3` pos 14、
  `crash_type` mask `0xF` pos 23、`device_type` mask `0x1F` pos 18、`ext_backtrace` pos 17、`kerneltime` sec mask `0xFFF` pos 20 / usec mask `0xFFFFF` pos 0。

### 1.4 PMU / SMC（9820 与 9820 的序列在 `pmucal_cp_exynos9820.h` / `pmucal_cp.c`）

- PMU 基址：**`0x15860000`**（S9 是 `0x14060000`）。
- 安全寄存器经 **SMC `0x82000700`**：`READ_CTRL=3`（`x2=0` 低半部、`x2=1` 高半部，`x3=REG`），`WRITE_CTRL=4`（`x2=值`，`x3=REG`）；
  `REG: 0=CP_CTRL_S, 1=CP_CTRL_NS`；读回值高 16 位是数据、低 16 位为错误码。9820 的 PMU 偏移：`CP_CTRL_NS=0x3010`、`CP_CTRL_S=0x3014`（S9 是 `0x30/0x34`）。
- `cp_init` 序列（`pmucal_cp_exynos9820.h`）：
  1. SMC 写 `CP_CTRL_S` 置 `bit3`（`0x8`）；
  2. 写 `CP_CONFIGURATION (0x3000)` 置 `bit0`；
  3. 等 `CP_STATUS (0x3004)` 的 `bit0 == 1`；
  4. 等 `CP_IN (0x3024)` 的 `bit4 == 1`。
- `reset_assert`：`CP_CONFIGURATION` bit0=0，等 `CP_STATUS` bit0==0。
  `reset_release`：`CP_CONFIGURATION` bit0=1，等 `CP_STATUS` bit0==1，再等 `CP_IN` bit4==1。
  `dump_pc_no_pg`：`CP_OUT (0x3020)` bit16=1。
- `SMC_SSS_CLK=0x82001011`、`SMC_CP=0x82000700`、模式 `2`（开内存）/`0`（校验加锁）等与 S9 一致；`link_device_shmem.c` 在
  `cal_cp_status()==0` 时会先 `cal_cp_init()` 再发 SMC。
- `modem_ctrl_s5000ap.c`：`s5000ap_on` 清 mailbox → 写 `ds_det/hw_rev/device_type` 到 `ap2cp_united_status` → 置 `pda_active`；
  若 DT 有 `ap2cp_cfg_addr`（本机有），对 `AP2CP_CFG` 写 1 并回读（S9 走 `cal_cp_init()/reset_release()` 分支）；
  `boot_on` 等 `cp_status != 0`（100 次 × 10–20 ms）；`off/shutdown`：`int_cp_wakeup` 中断 → 等 5–10 ms → `dump_pc_no_pg` → `reset_assert`；
  `reset`：若 `shmem + 0xF80 == 0xDEB` 则直接返回，否则唤醒 → dump_pc → reset_assert → 延时 → reset_release → `mbox_sw_reset`。
- 三星 `SEC_MODEM_S5000AP` 选择的特性：`UMTS_MODEM_S5000AP`、`LINK_DEVICE_SHMEM`、`CP_SECURE_BOOT`、`CP_RAM_LOGGING`、`LINK_DEVICE_NAPI`、`CP_ZEROCOPY`、`MODEM_IF_NET_GRO`、`CP_LINEAR_WA`、`CP_ETDAC_OTP_WA`。

### 1.5 对现有 S9 `hakios.shannon.c` 的影响（移植要点）

- 驱动中硬编码的 S9 常量需按 SoC 区分：`CP_PMU_PA`（0x14060000→0x15860000）、PMU 偏移/位、`CP_MBOX_PA`（0x14170000→0x15920000）、
  `CP_CFG_PA`（0x14820000→0x15020000）、`CP_MEM_BYTES`（0x09200000→0x0B900000）、`CP_IPC_OFFSET/BYTES`（0x8000000/0x500000→0xB200000/0x500000），
  S10 还有 `l2b`（50 MB）与 `vparam`；SMC 的 ID/参数布局与 `secure_read/update` 写法可直接沿用（仅 PMU 正常寄存器序列变化）。
- 运行时选择平台（S9 9810 vs S10 9820）建议通过设备/SoC 判断或编译期宏；`CONFIG_HAKIOS_SHANNON` 目前只对 S9 开放，需给 `beyond1lte` 打开并整理成 S5000AP 变体。
- 现有 S9 驱动七个阶段（1 look、2 load/check、3 start+handshake、4 link/RFS、5 网络注册、6 数据上下文、7 三个包验证）可直接作为 S10 的阶段表；
  先做 **阶段 1（只看寄存器/内存/TOC，不写任何硬件状态）** 验证地址与 SMC 可通，再做后续阶段。

## 2. 参考项目与资料（已核对）

1. **Scion-Project/scion-starlte `docs/modem-plan.md`**（同源上游的 S9 规划，研究非常详细）：
   - 9810 Shannon `ss360ap` 的 CP 启动、SMC 参数、TOC 布局（`TOC`/`BOOT`/`MAIN`/`VSS`/`NV`/`OFFSET`）、boot 握手值（`0x900D→0xA00D`、`0x9F00→0xAF00`）、SIPC5/SBD/RFS 说明；
   - 关键安全规则：**不写 EFS/SEC_EFS/CPEFS/nv_data**、NV/RFS 写入只进内核 RAM overlay、不打印 IMEI/IMSI/ICCID/手机号、`modem.bin` 只在运行时从只读 RADIO 分区读取、不放进仓库/镜像；
   - 架构结论：现有 POCO `en1`（`hakios.cell.c`）可作过渡数据路径；若走 stock CommCenter 需补齐 `AppleBasebandPCI`/`AppleIPAppender` + QMI server + 私有服务，估计 2–4 个月且高风险；自研守护进程 + App 更便宜但非 stock（与本项目 `telephonyd` 路线一致）。
2. **Nuxel（`illdynamics/nuxel`，RikkeTik 的 Samsung Galaxy S10+ Linux 项目）**：在 **同款 Exynos 9820 / Shannon S5000AP（beyond2lte）** 上用下游 Linux 4.14 内核 + 自研 userspace 打通了 SIPC5 SHMEM、RFS、LTE 数据、IMS 注册、IMS SMS、VoLTE 呼叫（主叫已通，RTP/双向音频持续修复）。仓库含
   `SHANNON_ARCHITECTURE.md`、`reports/S5000AP-07-TELEPHONY.md`、`tools/s10plus/s5000ap-05/docs/VOICE_MEDIA_REPAIR_STAGE06.md` 等架构/排障记录（SIP、AKA/IPsec、AMR-WB、RFC 4733 DTMF、抖动缓冲、ABOX 路由），是 S5000AP 协议与 IMS 实现的最直接同类项目；注意主板 `main` 不携带其部署版 radio 源码，但其文档与设计可作事实参考。
3. **三星开源内核（9820）**：`ExtremeXT/android_kernel_samsung_exynos9820`（GPL）—— 上述 `modem_v1`/`mcu_ipc`/`cal-if` 源码与 `beyond1lte` DTS 的直接来源；另有 `grant-h/SM-G973F-Kernel`、`LineageOS/android_kernel_samsung_exynos9820`。
4. **Shannon 安全/逆向**：hardwear.io 2020《Reversing & Emulating Samsung's Shannon Baseband》（以 S10 SM-G973F 为目标，讲 `modem_v1` ioctl、`cbd`、boot 流程、Shannon 仿真）；`grant-h/ShannonBaseband`（ShannonLoader/Ghidra）；`haehet/Shannon-Baseband`（设备 SM-G973N，CP 固件 G973NKOU7HVL3 的 RTOS/任务/IPC 分析）；FirmWire。
5. **VoLTE/IMS 参考**：`phhusson/ims`、`krazey/ims`、`ProjectCiRCLE-ROM/packages_apps_PhhIms`（开源 SIP/IMS：AKA/IPsec、P-CSCF、REGISTER、VoLTE 呼叫、AMR-NB/WB、IMS SMS；已覆盖 Exynos9810/9830）；iodé 社区报告 S10 系列 LineageOS 23.x 通过 phh IMS 在 beta 中启用 VoLTE/VoWiFi。
6. **postmarketOS / Nura wiki**：Exynos 9820 的 S10 主线内核 Modem/Calls/SMS/Data 均 Broken，无现成方案；本项目的 S5000AP XNU 驱动需自行移植（S9 已有基础）。

## 3. 路线计划

原则：沿用项目当前做法（不依赖 stock CommCenter 的 Apple 私有 baseband 驱动）：**内核驱动 S5000AP + 发布 `kern.hakios.cellular_*` sysctl + `telephonyd` / `inject_sb` 接入**；数据先经 `hakios.cell.c` 的 `en1`（configd ARP/DHCP）打通；VoLTE/IMS 以同源开源 SIP/IMS 实现为参考，逐步推进。安全硬约束始终遵守：不写 EFS/RADIO/NV 到闪存、敏感标识不落日志。

- **M0（CP 启动，进行中）**
  - ✅ `gl857`：loader 把 XNU payload 从 `0xF0000000` 搬到 `0xE0000000`，并将 S10 的 CP 内存 `0xF0000000 + 0xD900000`（`modem_if + cp_ram_logging`）以及 uH `el2_earlymem` 加入 `keep_out`；`pack-replace-kernel.sh` 支持 `LOADER=` 等长替换 `loader.efi`。已实机确认开机，打 `bootable-gl857` tag。
  - ✅ `gl858-diag` → `gl859-diag`：`drivers/modem/hakios.shannon.c` 同时编译 S9（9810/ss360ap）与 S10（9820/S5000AP，`HAKIOS_DEVICE_IS_BEYOND1LTE`）：9820 的 PMU 寄存器/电源序列（`CP_CONFIGURATION 0x3000`、`CP_STATUS 0x3004`、`CP_IN 0x3024`、`CP_OUT 0x3020`，`CP_CTRL_S 0x3014` 经 SMC）、mailbox `0x15920000`、`AP2CP_CFG 0x15020000`、CP 内存 `0xF0000000 + 0xB900000`、IPC `0xB200000`、SMC 校验的 `0x100 → mode 8` 续跑、内存表上限 10 项；S10 的 SBD 环表 10 通道（前 7 个 + `ipc_loopback0` ch244 + 两个 `multipdp` ch10/11，`RING_HIPRIO=8`/`RING_DATA=9`；`modem_if` 5 MB IPC 内共 4,300,800 字节缓冲区）。`beyond1lte.config` 与 `.config` 开启 `CONFIG_HAKIOS_SHANNON=y`；cmdline 追加 `cp=1 cp_delay=10`（503 字节）。`gl859-diag` 修复了 `hakios_ufs_read_partition()` 分区名大小写（`RADIO`/`radio`）并让内存表按 RADIO 分区偏移读取。阶段 1 实机完成：PMU/SMC/mailbox/CP 内存首字、RADIO 6 项 TOC 与 MEM 表 6 项均读出，`stage 1 done`。
  - ✅/🔶 `gl860-diag`：阶段 2（`cp=2`）镜像加载 + SMC 校验（9820 `cal_cp_init` 电源序列 + 复制 BOOT/MAIN/VSS/TOC 与 NV 填零 + SMC mode 0 校验，含 `0x100 → mode 8` 续跑）；**不写 AP2CP_CFG、不启动 CP、不写闪存**；新增把 TOC 表项（entry 0）复制到 CP 内存 0x8000。实机：9820 `cp_init` 成功、SMC mode 2 返回 `0xb`（正常继续）、BOOT 拷贝 CRC 一致；MAIN 读 RADIO 31 MB 后 EIO（`0x1f02420`），安全退出（state=102，无校验/无启动）。
  - ✅/🔶 `gl861-diag`：阶段 2 重试诊断（仍 `cp=2`，不启动 CP）：`copy_entry()` 对 S10 改为每块 256 KB（等于原生 UFS 一个 64-block 请求/槽缓冲大小）并在失败时最多重试 3 次（间隔 20 ms）。实机：9820 `cp_init` 与 BOOT CRC 正常；第 128 个 256 KB 块（RADIO `0x1fc2420..0x2002420`）每次重试都 EIO，安全退出 `state=102`；与 gl860 的 1 MB 块 `0x1f02420..0x2002420` 中最后一个 256 KB 子块是同一范围。
  - ✅/🔶 `gl862-diag`：UFS 错误可见性诊断（仍 `cp=2`，256 KB × 3 次重试，不启动 CP）：`hc_say()` 在 `printf("%s", line)` 后加 `hakios_say("[gl862-diag] %s", line)`，把 UFS 驱动错误行实时输出。实机显示失败请求为 `slot 4 (read LUN 0, blocks 66050..66050): OCS 27`（4 次全同）——即非对齐读拆出的单块尾部请求在 LUN 0 LBA 66050 失败；前面的 64 块请求成功，安全退出 `state=102`。
  - ✅/🔶 `gl863-diag`：阶段 2 对齐多块读取（`cp=2`，不写 `AP2CP_CFG`、不启动 CP、不写闪存）：`radio_read_aligned(name, dst, src_off, size)` 按 4 KB 对齐、每次最多 32 块（128 KB），源偏移向下对齐并用 128 KB scratch 拷贝需求字节，每块 3 次重试。实机：MAIN 的 304 个对齐 32 块全部读取成功、无 OCS/重试，BOOT CRC 一致；但 MAIN 回读 CRC `0x6e867a71` != `0x86a61c5e`（DIFFERENT），安全退出 `state=102`。
  - ✅/🔶 `gl864-diag`：MAIN CRC 不一致诊断（`cp=2`，不启动 CP、不写闪存）。实机：BOOT 读出/CP 内存/表三者一致；MAIN 双读无 `DIFFER`，**读出数据 CRC `0x86a61c5e` == TOC（UFS 读正确且稳定）**，但 CP 内存回读 CRC `0xcdfbfdf8`（与 gl863 的 `0x6e867a71` 不同）；安全退出 `state=102`，未写 AP2CP_CFG、未启动 CP。
  - ⚠️ `gl865-diag`（未打 tag）：阶段 2 上电后读 `AP2CP_CFG` 触发 **SError panic**（`Unhandled implementation specific error`，ESR `0xbe000011`，ELR 在 `vsnprintf`，栈 `cp_thread → hakios_say → vsnprintf → ___doprnt → fleh_serror`）。确认 `AP2CP_CFG` 在此阶段（`cp_init` 后、SMC mode 0 镜像检查前）不可读；该读取已移除，只保留在将来 start()/镜像检查后按 S9/Samsung 方式操作。该版虽能开机到驱动运行但随后 panic，不算可稳定开机，未打 tag。
  - ✅/🔶 `gl866-diag`：CP 内存回读不一致定位（`cp=2`，不碰 `AP2CP_CFG`）。实机：每片写后立即比较全部一致（无 `differs right after the copy`、无重试/OCS、双读无差异），BOOT 稳定；MAIN 读出 CRC `0x86a61c5e` == TOC，但 CP 内存刚拷完 CRC `0x844b85ee`，100 ms 后 `0xb521ef90` **(IT CHANGED)** → CP 内存被外部持续改写（CP 核心此前在 `cp_init` 后已释放、在加载期间运行）。失败后安全退出 `state=102`（未写 `AP2CP_CFG`、未启动 CP）。
  - ✅/🔶 `gl867-diag`：阶段 2 顺序改为「CP 复位时加载，再上电校验」（`cp=2`，不碰 `AP2CP_CFG`、不写闪存）。实机：拷贝期间 CP 保持复位（`CP_STATUS 0, CP_CONFIGURATION 0`，BOOT 100 ms 后仍稳定），但 MAIN 立即比较抓到一处差异 `RADIO 字节 0x1ff2460: wrote 44, read 00`（CP 物理 `0xF2000040`，正是 UFS own 内存），整段 CRC `0xaa0959a4`、100 ms 后 `0x2198b643`（IT CHANGED）→ **根因不是 CP 在运行，而是 UFS 私有内存 0xF2000000 落在 CP 的 modem_if 内**；安全退出 `state=102`。
  - ✅ `gl868-diag`：修复 UFS own 内存与 CP 冲突（`cp=2`，不碰 `AP2CP_CFG`、不写闪存），**实机阶段 2 完全通过**。`hakios.ufshc.c` 把 exynos9820 `.carve_pa` 从 `0xF2000000` 改为 `UFSHC_S10_MEM_PA = 0xE8000000ULL`（`UFSHC_S10_MEM_BYTES = 0x400000`，4 MB）；启动日志 `[gl868-diag] ufs: own: memory: 4096 KB at e8000000, ...` 确认新地址生效。日志（`logs/usb-console-gl868-diag.txt`）：CP 复位时加载（`CP_STATUS 0, CP_CONFIGURATION 0`），BOOT、MAIN（39823264 字节，拷贝 9734 ms）、VSS（6159296 字节）、TOC 以及 NV 填零全部完成；各段 `the data as read from RADIO ... / the CP's memory reads back ... / the table's ...: THE SAME`（MAIN `0x86a61c5e`），100 ms 后仍相同、无任何 `differs right after`/`IT CHANGED`/重试/OCS；之后 `cp_init`（`CP_CTRL_S 0 -> 0x8, secure world answered 0`、`CP_STATUS 0x1`、`CP_CONFIGURATION 0x1`、`CP_IN 0x10`）、SMC mode 2 `0xb`、签名检查 `0x100` 延续 76 次 mode 8 后 `0 (no error)`、mode 0 安全校验 `it answered 0 (no error)`；`PMU after the check: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`、`CP_CTRL_S 0x8`；`stage 2 done: the image is loaded and accepted, the CP is not started`。`bootable-gl868` tag = 主仓库 `c8c8dd5` / XNU `bbdb080`。
  - ✅ `gl869-diag`：首次启动 CP（`cp=3`），**实机阶段 3 完全通过**（`logs/usb-console-gl869-diag.txt`）：`AP2CP_CFG was 0: writing 1` → `AP2CP_CFG is 0x1` → `THE CP'S BOOT LOADER RUNS: its state word 0x2 (state 1) 5 ms after the start` → `the magic "BOOT" written, the AP's state word now 0x6a2` → `boot_ask(0x900d, 0xa00d)` 3 ms、`boot_ask(0x9f00, 0xaf00)` 1 ms 均 `as Android's daemon expects` → `the boot loader's handshake is complete` → `the CP says INIT_START` → `the ring table written: 10 channels, the table ends at 36316 of 65536, the buffers at 4374528 of 5242880` → `told the CP PIF_INIT_DONE` → `the CP's state word is now 0x22 (state 1, active 1)` → `the CP says PHONE_START: THE CP IS UP`；未发 `INIT_END` 故 PHONE_START 重复 201 次，`state 3`，20 s 后 `stopping the CP` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`。未写闪存；`bootable-gl869` tag = 主仓库 `5208c24` / XNU `8518326`。
  - ✅ `gl870-diag`：**删除开机自动解锁**并复核阶段 3（`cp=3 cp_delay=10`，不写闪存）：`userland/src/inject_sb.c` 删除 `autounlock` 参数读取与 10 s 后自动 `unlock()`（保留 `com.hakios.unlock` 显式通知，默认流程不发送，开机停在锁屏等待上滑）；重编 `libhakios.sb.dylib`（138,688 字节，无 `autounlock` 字符串）；`scripts/repack-ramdisk-file.sh` 仅替换 ramdisk 中 `lib/libhakios.sb.dylib`（604 条目中仅该文件更新，其余 603 个逐字节一致，校验通过），生成新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl870-base.tar`（SHA-256 `d71dba24cc672ba2188745a826bc8b217815bad2af33ce955a08d4f3cbaf32eb`）；`scripts/pack-replace-kernel.sh`（根与仓库副本）打包时删除 cmdline 中 `autounlock=`；从 `docs/boot-args.md`（813→812、用户空间 284→283）、`configs/boot-args.lst`、`configs/symbols.tsv`、`configs/common_defconfig` 删除 `autounlock`/`CONFIG_AUTOUNLOCK` 条目；内核诊断前缀改 `[gl870-diag]`；S9 主机测试通过（3754 checks, 0 failed）。最终镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl870-diag.tar`，SHA-256 `c22228656ea99fa7691beea2f0eeb9912af2cf63f7c44c1bf84f25746f70380c`；kernel 16,897,152 字节；cmdline 489 字节（`cp=3 cp_delay=10`，已解析确认无 `autounlock`）；ramdisk SHA-256 `ce03d7c03f35c8c258c020b6f7f5c2c206c8021342de391835df7bc6c0d1d5b4`（APFS 12,726,272 字节补零到 12,750,848）。实机验证（`logs/usb-console-gl870-diag.txt`，COM8 打开后 60 s；开机成功）：日志无 `hakios: unlock`/`autounlock`/`lock screen stays`（未调用自动解锁）；`[gl870-diag]` 阶段 3 全部日志与 gl869 同样通过（`AP2CP_CFG 0→1`、boot loader 5 ms、握手 3 ms/1 ms、`INIT_START`、10 通道环表、`PIF_INIT_DONE`、`PHONE_START: THE CP IS UP`、PHONE_START 201 次、`state 3`、20 s 后 `CP_STATUS 0, CP_CONFIGURATION 0`；本次开机前 IPC magic 为 `0xaa access 0x1`，仍握手成功）；UFS 内存仍 `4096 KB at e8000000`。`bootable-gl870` tag = 主仓库 `961b311` / XNU `4324fad`。
  - ✅ `gl871-diag`：**进入阶段 4（`cp=4 cp_nv=2 cp_delay=10`；EFS 只读、不写任何分区）**。用 `cp_nv=2` 走 `nv_from_efs()`：`hakios_ufs_read_partition("EFS", ...)` 只读 EFS 分区 → `hakios.ext4ro.h` 读 `/nv_data.bin` 到 `cp.nv_ram`（需大小等于 NV 位置 1,048,576 字节；日志只记大小与 CRC 前 4 位）→ 复制到 CP 内存偏移 0x5600000（物理 0xF5600000），`cp.nv_loaded=true`；若 EFS/文件格式/大小不符会打印 `cp_nv=2: ... not going on` 并以 `state=102` 安全退出。阶段 2/3 仍通过后，`PHONE_START` 时阶段 4 先发 FMT `LOW POWER MODE`（0x01/0x07）再发 `INIT_END`（重复直到 CP 停止重复 `PHONE_START`），置 `cp.link`/state 4，25 s 观察窗内记录 FMT 控制消息、RFS 文件请求（NV 读/写仅以 RAM 副本应答、普通文件打开默认暂不应答）、`phone state` 等；若低功耗 5 s 未确认或 CP 报告注册状态则立即停止复位。两文件诊断前缀 `[gl871-diag]`，顶部注释更新 `cp_nv=2` 同样适用于阶段 4 与 EFS 只读说明。实机结果（`logs/usb-console-gl871-diag.txt`，COM8 打开后 60 s；开机成功、可进入系统）：`[gl871-diag] cp: NV: EFS's /nv_data.bin read READ-ONLY (EFS 20971520 bytes, ext4 blocks of 4096; the file 1048576 bytes, CRC-32 0f3c..., 44 ms): kept in RAM only`、`the RAM copy of EFS's nv_data.bin (1048576 bytes) copied to the CP's memory at 0x5600000`；阶段 2/3 通过后 `sent to the CP on channel 235: group 0x1 number 0x7 type 0x1, sequence 1, 2 bytes of data`、`"LOW POWER MODE" (the radio off) put in the ring for the CP, the first thing it will find; then told the CP INIT_END`、`the CP has stopped repeating PHONE_START 351 ms after INIT_END: it took it, the link is up`；随后 `from the CP on channel 235: group 0x13 number 0x5 type 0x3 (notification), its sequence 0 answering ours 0, 18 bytes of data (its length word 25)`、`FILE REQUEST 1 from the CP (not answered): command 0xb, id 1, 25 bytes in all`、状态字短暂 `0x23` 后回 `0x22`、`state 4; frames ... ipc0 1 ... rfs0 1 ... control messages 1, file requests 1 (0 answered: ...), PHONE_START 1 times, last phone state -1`；5 s 无 phone state：`no "low power mode" from the CP 5 s after it was asked (its last phone state: -1): it is stopped now` → `stopping the CP (it did not confirm low power mode)` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`；未写闪存、无 panic。解析：RFS 帧 6 字节头的 cmd 字节为 `libsamsung-ipc` `include/rfs.h` 命令的低 8 位（NV read 1=0x4201、write 2=0x4202、OPEN FILE 0x11=0x4211），故 `0x0b` = `IPC_RFS_UNLINK_FILE`（0x420b）；CP 请求删除一个 EFS 文件并等待应答，阶段 4 未答导致 5 s 内未发 `PHONE STATE`。`bootable-gl871` tag = 主仓库 `0725846` / XNU `480b467`。
  - ✅ `gl872-diag`：**阶段 4 继续（`cp=4 cp_nv=2 cp_rfs=1 cp_delay=10`；只读 EFS、不写/不删任何文件）**。`hakios.shannon.c` 新增 `rfs_file_cmd_name()`、`rfs_print_path()`；`rfs_received()` 在 `cp_rfs=1` 且 `cp_nv=2` 的 `nv_ram` 存在时，对通用文件级 RFS 命令族（READ/WRITE/LSEEK/CLOSE FILE、RENAME/UNLINK FILE、MAKE/REMOVE/OPEN/CLOSE DIR、FTRUNCATE FILE、GET HANDLE INFO、CREATE FILE）回 8 字节 `{ int32 ret = -1; int32 err = ENOENT }` 并打印命令名；对 RENAME/UNLINK/MAKE/REMOVE/OPEN DIR 额外打印 `path_len` 与最多 128 字节可打印路径；任何情况下都不执行文件操作。`print_state()` 增加上行环计数行 `uplink ring counters: FMT rp %u wp %u of %u, RFS rp %u wp %u of %u`。两文件诊断前缀 `[gl872-diag]`；S9 主机测试通过、S10 分支编译通过。实机结果（`logs/usb-console-gl872-diag.txt`，COM8 打开后 60 s；开机成功）：`[gl872-diag] cp: NV: EFS's /nv_data.bin read READ-ONLY (EFS 20971520 bytes, ext4 blocks of 4096; the file 1048576 bytes, CRC-32 0f3c..., 45 ms): kept in RAM only`、`the RAM copy of EFS's nv_data.bin (1048576 bytes) copied to the CP's memory at 0x5600000`；阶段 2/3 通过、`LOW POWER MODE`+`INIT_END` 后 `the CP has stopped repeating PHONE_START 351 ms after INIT_END: it took it, the link is up`；`FILE REQUEST 1 from the CP: UNLINK FILE (id 1, 25 bytes in all): answered "not there" (ENOENT), the 1th; nothing opened, created, changed or removed`、`path_len 15, first 15 bytes: "DELETE_ALL_VIS."`；随后 `a general response to group 0x1 number 0x7 type 0x1: result 0x8000`、`PHONE STATE 1 (low power mode: the radio is off)`（两次）；`OPEN FILE` 3 次（`CP_AUDIO_SLSI_OMC_AUDIODATA.bin`、`CP_OMC_AUDIO_SLSI.bin`、`CP_AUDIO_SLSI.bin`）与对应 `CLOSE FILE` 均 `answered "not there" (ENOENT)`；版本回答 `G973NKOU7HWD1`/`MP 0.700`/`20190320`、频段 `02 ff ff ff ff ff ff ff`；`SIM card type: 02 00`、`SIM status: 00 00`→`82 00`→`83 00`；`FILE REQUEST 8`/`9` 两次 `NV WRITE`（offset 0x80000/103920 字节、offset 0/76028 字节）`into the RAM copy only` 并 `kept in RAM only, answered`（共 9 个文件请求全部应答）；`state 4; ... ipc0 19 ... rfs0 96 ... control messages 19, file requests 9 (9 answered: 2 NV writes kept in RAM, 0 NV reads; 87 frames of other data dropped unread), PHONE_START 1 times, last phone state 1`；`uplink ring counters: FMT rp 3 wp 3 of 16, RFS rp 9 wp 9 of 16`；`stopping the CP (the watch is over, or asked to)` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`；未写闪存、无 panic。`bootable-gl872` tag = 主仓库 `89c2bdb` / XNU `15ecceb`。
  - ⏳ `gl873-diag`：**进入阶段 5（`cp=5 cp_nv=2 cp_rfs=1 cp_delay=10`；开启射频并用当前 SIM 搜索/注册网络）**。功能代码沿用已有阶段 5 逻辑（仅诊断前缀改 `[gl873-diag]`）：在低功耗且 SIM ready（0x82/0x83）后发送 FMT `PHONE STATE` `NORMAL` 请求 `02 02`，等待并解析 `PHONE STATE 2`、`REGISTRATION: technology/domain/state`（state 2 HOME/6 ROAMING）、`SERVING NETWORK: operator code`、`SIGNAL`、SIM 状态等；最长 90 s 注册（注册成功则两分钟）后请求回低功耗、确认并停止复位；仍只用 EFS 只读/RAM 副本与 `cp_rfs=1` 的 ENOENT 应答。待刷机抓 `[gl873-diag]` 日志确认注册与运营商/信号。
- **M1（telephonyd / 状态栏）**：内核发布 SIM/注册/运营商/信号（掩码），扩展 `telephonyd` 的 `have_subscription()`、`getSubscriptionInfo:`/`getActiveContexts:` 与 `ctserver` 回答；保持无 SIM 时兼容；状态栏信号条已有 `inject_sb` 通路。
- **M2（LTE 数据）**：S5000AP 的 PDP/SBD 数据通道 → `hakios.cell.c` `en1`（ARP/DHCP 内核应答 + configd 路由）；核对 S10 的 L2B/IPC/ZMB（`zmb_size=0`、`CP_ZEROCOPY`）数据布局与通道。先用 SIM APN/默认 profile 打通移动数据，再考虑 pdp_ip。
- **M3（SMS / 传统语音，可选）**：Samsung IPC 的 SMS/CALL 组，3GPP PDU 可直接透传。
- **M4（VoLTE/IMS）**：独立 IMS bearer（PDP）+ SIP 注册（AKA/IPsec、P-CSCF 发现/PCO）+ SMS over IMS + VoLTE 呼叫（SIP INVITE/PRACK/UPDATE、RTP AMR-WB RFC4867、抖动缓冲、DTMF RFC4733）；音频走 S10 的 ABOX/CS47L93 通路（需补通话音频路由与可能的 VSS/Calliope 路径）；用户界面与 stock Phone 的取舍待 IMS 打通后决定（参考 Nuxel/PhhIms 的开源 IMS 栈）。

## 4. 版本记录

- `gl857`：loader 平台改动（`payload_home=0xE0000000`，`keep_out` CP `0xF0000000+0xD900000` + uH `el2_earlymem`）、`scripts/pack-replace-kernel.sh` 支持 `LOADER` 等长替换；新基底 `gl857-base.tar`。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl857.tar`，SHA-256 `04d493c64845f2f7d7401b6d37df4fd32d1741aefe014b3476e13208dde75b79`。
  - loader.efi SHA-256 `0b12789897a1b9580e8404bb44e354a5ba4d8297c3462666cdda07c8604185bf`（与旧 loader 同 152,064 字节，仅平台数据与 PE 时间戳变化；cmdline 486 字节、ramdisk 与 gl856 相同）。
  - 已实机确认可开机；`bootable-gl857` tag = 主仓库 `03b9a05` / XNU `8b7e05e`。
- `gl858-diag`（诊断版，`cp=1` 只读 look）：
  - 驱动：`drivers/modem/hakios.shannon.c` 增加 S10/S5000AP 分支（`HAKIOS_DEVICE_IS_BEYOND1LTE`），保持 S9 代码路径不变。关键事实对照见第 1.5 节与本节；9820 `link_device_memory_sbd.c` 的 SBD 布局（`DESC_RGN_OFFSET=2048`、`BUFF_RGN_OFFSET=0x10000`、`sbd_global_desc` 为 version/num_channels/rbps_offset + `rb_ch[32]` + `rb_desc[32][2]`）与 S9 相同。`init_ctrl_tables()` 过滤后 S10 的 SBD 通道为 10 个（cass、ipc0、ipc1、rfs0、csd、router、dm0、`ipc_loopback0` ch244、`multipdp_hiprio` ch10、`multipdp` ch11），前 7 个与 S9 顺序一致，FMT/RFS 索引不变（1/3），数据环索引为 8/9。`cp=?` 的后续数据/零拷贝路径暂不用于 S10（`zc_offer()` 对 S5000AP 直接返回，S10 的 L2B/vparam 区不会被碰）。
  - 配置：`devices/beyond1lte/configs/beyond1lte.config` 与 `.config` 开启 `CONFIG_HAKIOS_SHANNON=y`（`HAKIOS_DRIVERS_LIST` 中加入 `shannon`）；`CONFIG_CP*` 仍不内建，靠 cmdline。
  - 诊断日志前缀 `[gl858-diag]`（`hakios.shannon.c` 的 `cp_say` 宏，正式固化前清理/移除）。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl858-diag.tar`，SHA-256 `e41c3648372245daf0e006bceaca0bca60e53f79f9437cb117ba2bb8c4f34ab0`；基底仍 `gl857-base.tar`；kernel 16,880,456 字节（因 shannon 驱动加入比 gl857 大 53,232 字节），cmdline 503 字节（原 486 + ` cp=1 cp_delay=10`），loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl858-diag.txt`，COM8 打开后 60 s；设备已刷入本镜像并成功开机）：
    - `[gl858-diag] cp: stage 1 asked for (1 a look, 2 load and check, 3 start, 4 the link, 5 the network), no non-volatile data (zeros)`
    - `CP_CONFIGURATION 0, CP_STATUS 0, CP_OUT 0x1, CP_IN 0xc`，`CP_CTRL_NS 0x1, CP_CTRL_S 0` → 9820 PMU 地址正确、SMC 秒读正常，CP 电源域尚未初始化（阶段 2 会走 9820 `cal_cp_init` 序列）。
    - mailbox 全 0（MCUCTLR 0、INTMR/INTSR 0、words 0–9 全 0）。
    - CP 内存首字 `0 0x1c67820 0x64616f6c 0x652e7265`、`0xA0 0x6b253fb7`、`0x2A0 0`；不是 bootloader 镜像，而是 loader 搬移 payload 后旧位置的 XNU/UEFI `loader.efi` 残留（`0x64616f6c` = "load"）。“下一 1 MB” 978,288 字节非零、IPC 首 64KB 全非零（magic `0xfffeffff` access `0xfff...`），`memory_is_free()` 通过（无 pmap 页面）。**后续阶段在加载/启动 CP 前需要清空 IPC 区域（至少 0..64 KB 控制区）**，避免残留进入 SBD 环表/队列；BOOT/MAIN/VSS/NV 由阶段 2 覆写或填零。
    - 日志停在 `the CP's memory as found: ... IPC magic ...`，没有 RADIO TOC 条目：`read_toc()` 中 `hakios_ufs_read_partition("RADIO", ...)` 一直失败并静默重试（240×500 ms = 120 s，60 s 抓取未到超时打印）。根因：loader 传入的分区名是小写（`/dev/ufs_radio`、`/dev/ufs_efs` 由 `snprintf("ufs_%s", part.name)` 生成），而 `hakios_ufs_read_partition()` 用大小写敏感 `strcmp("RADIO")` 查不到，返回 `ENOENT`。
  - 阶段 1 后半（TOC + MEM 表）待 `gl859-diag` 验证。
- `gl859-diag`（诊断版，`cp=1` 只读 look，修复分区名与内存表读取）：
  - `drivers/storage/ufs/hakios.ufs.c`：新增 `ufs_entry_ci()` 大小写不敏感分区名匹配（支持 `_a`/`_b` 槽后缀），`hakios_ufs_read_partition()` 改用它（`radio`/`RADIO` 均可，`EFS` 等同理）；`ufs_entry()` 原样保留给其他调用。
  - `drivers/modem/hakios.shannon.c`：`read_toc()` 的镜像内存表改为直接调用 `hakios_ufs_read_partition("RADIO", BOOT 偏移 + 0xA0, tab, 136 字节)`，不再要求 BOOT 偏移在前 4 KB 内（S10 的 BOOT 可能更靠后）；等待 RADIO 10 秒时打印一次 `still waiting for the RADIO partition after 10 s (error %d)`；诊断前缀改为 `[gl859-diag]`（`cp_say` 宏）。
  - S9 主机测试 `tools/modem/shannon-test.sh`（3000 次变异输入，共 3810 项检查）通过；S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl859-diag.tar`，SHA-256 `006e804eedfce88c8034cb7ff2d1ff15ac565009ecb783dc9890ba4ce0b8475a`；基底仍 `gl857-base.tar`；kernel 16,880,456 字节，cmdline 503 字节（`cp=1 cp_delay=10`），loader/ramdisk/kernel.ver 与 gl857 相同。驱动日志带 `[gl859-diag]` 前缀（146 处字符串，无 `gl858-diag` 残留）。
  - 实机日志（`logs/usb-console-gl859-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功并完成阶段 1）：
    - `[gl859-diag] cp: RADIO (52428800 bytes) entry 0: TOC at 0 in the partition, for the CP at 0x40008000, 1040 bytes, CRC 0`
    - `entry 1: BOOT at 0x420 in the partition, for the CP at 0x40000000, 8176 bytes, CRC 0x61f2df69`
    - `entry 2: MAIN at 0x2420 in the partition, for the CP at 0x40010000, 39823264 bytes, CRC 0x86a61c5e`
    - `entry 3: VSS at 0x25fcbc0 in the partition, for the CP at 0x47800000, 6159296 bytes, CRC 0xe8f575e3`
    - `entry 4: NV at 0 in the partition, for the CP at 0x45600000, 1048576 bytes, CRC 0`
    - `entry 5: OFFSET at 0x7aa00 in the partition, for the CP at 0, 546304 bytes, CRC 0`
    - MEM 表：`VSS at 0x7800000, 0x800000 bytes`、`L2B at 0x8000000, 0x3200000 bytes`、`IPC at 0xb200000, 0x500000 bytes`、`ZMC at 0x50000000, 0x1600000 bytes`、`VPA at 0xb700000, 0x200000 bytes`、`LOG at 0xb900000, 0x2000000 bytes`（IPC 项与 `CP_IPC_OFFSET/CP_IPC_BYTES` 一致，`cp.mem_table=true`，SMC mode 0 将带 `CP_MEM_PA=0xF0000000`）。
    - `[gl859-diag] cp: stage 1 done: looked, nothing changed`（state=1）。
    - 关键新事实：MAIN 大小 `0x25FA7A0`，其 RADIO 偏移 0x2420 + 0x25FA7A0 = 0x25FCBC0 正好等于 VSS 的 RADIO 偏移；VSS 的 TOC 二进制为 6,159,296 字节（`0x5E0000`，DT 保留区 `0x800000` 更宽）；NV 在 CP 偏移 0x5600000（相对基址，大小 1 MB）；TOC 自身体 1040 字节在 CP 0x8000（BOOT 结束 0x1FF0 与 MAIN 起始 0x10000 之间的空隙）；`ZMC at 0x50000000, 0x1600000` 对应 AP 的 `modem_spare 0xD0000000 + 0x1600000`（CP 视角 0x5000_0000，尚未使用）。
  - 已实机确认可开机并完成阶段 1；`bootable-gl859` tag = 主仓库 `011c9c2` / XNU `30a49e0`。
- `gl860-diag`（诊断版，阶段 2 `cp=2`：加载镜像 + SMC 校验，不启动 CP）：
  - `drivers/modem/hakios.shannon.c`：S5000AP 的 `load_and_check()` 在 BOOT/MAIN 复制成功后把 TOC 表项（entry 0，CP 0x40008000，1040 字节，CRC 0 不校验）也复制到 CP 内存 0x8000，避免该空隙保留旧 payload 残留；诊断前缀改为 `[gl860-diag]`（`cp_say` 宏，148 处字符串）。
  - 流程：`cp_power_first()` 读 `CP_STATUS=0` → 9820 `cal_cp_init`（SMC 写 `CP_CTRL_S` bit3，写 `CP_CONFIGURATION` bit0=1，等 `CP_STATUS` bit0=1 与 `CP_IN` bit4=1）→ SMC mode 2（`param2=0,param3=0`，SSS 时钟开/关）→ 复制 TOC 1040 B 到偏移 0x8000、BOOT 8176 B 到 0、MAIN 39,823,264 B 到 0x10000、VSS 6,159,296 B 到 0x7800000 → NV 位置（偏移 0x5600000，1 MB）填零（不写 EFS/闪存）→ SMC mode 0（`0xF0000000, boot.size=8176, main.size=39823264`，SSS 时钟开/关，含 `0x100 → mode 8` 续跑）→ 打印安全世界结果。**不写 `AP2CP_CFG`，不启动 CP**；stage 2 成功后进程返回，CP 电源域保持已初始化但未运行。
  - S9 主机测试通过；S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl860-diag.tar`，SHA-256 `4b77029092b9bd4fe639f3c4272f0180262a696a3abaf4b8b0a5fa191b347cfd`；基底仍 `gl857-base.tar`；kernel 16,880,456 字节，cmdline 503 字节（`cp=2 cp_delay=10`），loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl860-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `[gl860-diag] cp: the CP's power domain has never been started in this boot: starting it (Samsung's 9820 "cp_init")`
    - `[gl860-diag] cp: CP_CTRL_S 0 -> 0x8 (start), the secure world answered 0`
    - `[gl860-diag] cp: the CP's power domain is up (CP_STATUS 0x1, CP_CONFIGURATION 0x1, CP_IN 0x10)`
    - `[gl860-diag] cp: the secure world asked to open the CP's memory for loading (mode 2): it answered 0xb (CP not working)`（与 S9 相同：从未运行的 CP 给出的正常回答，继续复制）
    - `[gl860-diag] cp: BOOT: 8176 bytes of RADIO at 0x420 copied to the CP's memory at 0 in 1 ms; read back, their CRC is 0x61f2df69, the table's 0x61f2df69: THE SAME`
    - `[gl860-diag] cp: MAIN: RADIO could not be read at 0x1f02420 (error 5)`：MAIN 起始 0x2420，每块 1 MB，前 31 块（31 MB）读完后第 32 块在 RADIO 偏移 `0x1f02420` 处返回 `EIO`（错误 5）。且当 `cp_say` 日志前后只有 launchd 行，没有 `hc_say` 实时输出（`hakios.ufshc.c` 用 `printf`，不实时进 USB 控制台，错误详情看不到）。失败后驱动安全返回：`cp: the image in the CP's memory is not the image in RADIO: the secure world is not asked, nothing started`、`PMU after the failed load: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`、`CP_CTRL_NS 0x1, CP_CTRL_S 0x8`；`scion-celld: stage=2 state=102`。系统正常运行；未写 AP2CP_CFG、未启动 CP。
    - 结论：9820 `cp_init` 序列、安全字 SMC 写入、PMU 寄存器读写、UFS 读小数据（BOOT）全部正确；唯一阻塞点是原生 UFS (`ufs_native=4`，`hc_rw`) 在连续读 31 MB 后对某个 256 KB/64-block 请求返回 EIO（`hc_scsi_result` 的 CHECK CONDITION/EAGAIN 会映射为 EIO，而 `ufs_own` 模式无重试/回退；`hc_say` 的详情用 `printf` 不进 USB 控制台）。`bootable-gl860` tag = 主仓库 `6b5f561` / XNU `8eca68d`。
- `gl861-diag`（诊断版，阶段 2 `cp=2` 重试；仍不启动 CP）：
  - `drivers/modem/hakios.shannon.c`：S5000AP 的 `copy_entry()` 每块从 1 MB 改为 **256 KB**（与原生 UFS 驱动 `hc_slot_buffer` 256 KB 的一个 64-block 请求一致，单次 `hc_rw` 只挂一个请求），失败时最多 **重试 3 次**（每次间隔 20 ms），每次失败打印 `RADIO read at 偏移 (字节数) failed (error %d): trying again (n of 3)`，最终仍失败打印 `... after 3 retries`；诊断前缀改为 `[gl861-diag]`（149 处字符串）。S9 路径保持原 1 MB 单次读。
  - S9 主机测试通过；S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl861-diag.tar`，SHA-256 `da3deed493e40239611f9ffe8f15ad4db9c7c7818bfe68a76cbe7b677f77ae56`；基底仍 `gl857-base.tar`；cmdline 503 字节（`cp=2 cp_delay=10`），loader/ramdisk/kernel.ver 与 gl857 相同；内核因重试代码/日志字符串略增。
  - 实机日志（`logs/usb-console-gl861-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `gl860` 相同的 9820 `cp_init`/BOOT 成功后：
    - `[gl861-diag] cp: MAIN: RADIO read at 0x1fc2420 (262144 bytes) failed (error 5): trying again (1 of 3)`（第 2、3 次同）
    - `[gl861-diag] cp: MAIN: RADIO could not be read at 0x1fc2420 (262144 bytes, error 5) after 3 retries`
    - 即 MAIN 前 127 个 256 KB 块成功（`0x1FC0000` 字节），第 128 块 RADIO 范围 `[0x1fc2420, 0x2002420)` 连续 4 次（原读 + 3 次重试）都 EIO；该范围与 gl860 的 1 MB 块 `[0x1f02420, 0x2002420)` 中最后一个 256 KB 子块完全一致（两次都是同一 UFS 范围，非偶发）。之后安全退出：`the image ... is not the image in RADIO: the secure world is not asked, nothing started`，`PMU after the failed load: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`，`state=102`，未写 `AP2CP_CFG`、未启动 CP。
    - 缺失信息：UFS 层的具体错误原因（`hc_say` 用 `printf`，不实时到 USB 控制台）。
  - `bootable-gl861` tag = 主仓库 `68e23cf` / XNU `2aee3fb`。
- `gl862-diag`（诊断版，阶段 2 `cp=2`，UFS 错误可见性；仍不启动 CP）：
  - `drivers/storage/ufs/hakios.ufshc.c`：新增 `extern int hakios_say(...)` 声明，`hc_say()` 在 `printf("%s", line)` 后调用 `hakios_say("[gl862-diag] %s", line)`（所有 UFS 驱动 `hc_say` 行实时进串口并带前缀；正式清理时删除）。`hakios.shannon.c` 前缀改为 `[gl862-diag]`。其余不变（`cp=2`、256 KB 块 × 3 次重试、复制 TOC/BOOT/MAIN/VSS、NV 填零、SMC 校验）。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl862-diag.tar`，SHA-256 `6abe4d2f52cb92b8af8b27133fceba470923ce2d0f217c4ce1965d1a8f687fc1`；基底仍 `gl857-base.tar`；kernel 16,896,840 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl862-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `[gl862-diag] ufs: own: 4 slots of 256 KB, command descriptors of 3200 bytes, PRDT entries of 16 bytes and 4 KB at most, offsets in bytes, all below 4 GB`
    - `[gl862-diag] cp: MAIN: RADIO read at 0x1fc2420 (262144 bytes) failed (error 5): trying again (1 of 3)`（重试 2、3 相同）
    - `[gl862-diag] ufs: native: slot 4 (read LUN 0, blocks 66050..66050): OCS 27`（原读 + 3 次重试共 4 次，每次 slot 4、同 LBA）
    - 解析：`copy_entry` 的 256 KB 读取以 RADIO 偏移 `0x1fc2420`（非 4 KB 对齐，余 0x420）开始，原生 UFS 驱动 `hc_rw()` 把它拆成 64 块请求（LUN 0 LBA 65986..66049，成功）+ **1 块尾部请求**（LBA 66050，即 RADIO 偏移 `0x2002000..0x2003000`）；失败的是单块尾部请求，OCS 为非常规的 `0x27`（标准 OCS 0x0–0xA/0xF，低 4 位为 7 = fatal error）。此前 127 个 256 KB 块也同样有 1 块尾部请求且都成功，说明是 LBA 66050 这个单块请求的确定性问题。失败后仍安全退出：`state=102`，未 SMC mode 0 校验、未写 `AP2CP_CFG`、未启动 CP，PMU/secure 状态同前。
    - `bootable-gl862` tag = 主仓库 `b4273d0` / XNU `4bb2de6`。
- `gl863-diag`（诊断版，阶段 2 `cp=2` 对齐多块读取；仍不启动 CP）：
  - `drivers/modem/hakios.shannon.c`：新增 `radio_read_aligned(const char *name, uint8_t *dst, uint32_t src_off, uint32_t size)`（S5000AP）：把 `[src_off, src_off+size)` 按 4 KB 向下对齐的块切成每片最多 32 块（128 KB）的读请求，经 `hakios_ufs_read_partition("RADIO", chunk_off, scratch, chunk_len)` 读入 128 KB `kalloc_data` scratch（每片失败最多重试 3 次，打印 `[gl863-diag] cp: <name>: RADIO read at <off> (<len> bytes, <blocks> aligned blocks) failed (error %d): trying again (n of 3)`，最终失败打印 `... after 3 retries`），只把所需交集字节 `memcpy` 到 `dst`。`copy_entry()` 的 S5000AP 路径与 TOC 表拷贝都改用它（不再有非对齐读或单块尾部请求；32 块小于 64 块槽缓冲，必是一条 SCSI 请求；对齐块使 LBA 66050 成为以其为首的 32 块请求的一部分）。S9 路径保持原 1 MB 单次读。
  - `drivers/storage/ufs/hakios.ufshc.c`：OCS 非 0 的错误行扩展为 `OCS %x (UTRD2 %08x, IS %08x, HCS %08x, response 8 字节)`（`hc_say` 经 `hakios_say` 已可见），前缀改 `[gl863-diag]`；`hakios.shannon.c` 前缀改 `[gl863-diag]`。
  - S9 主机测试通过；S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl863-diag.tar`，SHA-256 `355d788e34e6d2c48a3a2ba8b933117e70489e94f4a872a91127167e8750ea13`；基底仍 `gl857-base.tar`；kernel 16,897,024 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl863-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `[gl863-diag] cp: BOOT: 8176 bytes of RADIO at 0x420 copied to the CP's memory at 0 in 1 ms; read back, their CRC is 0x61f2df69, the table's 0x61f2df69: THE SAME`
    - `[gl863-diag] cp: MAIN: 39823264 bytes of RADIO at 0x2420 copied to the CP's memory at 0x10000 in 4699 ms; read back, their CRC is 0x6e867a71, the table's 0x86a61c5e: DIFFERENT`
    - `[gl863-diag] cp: the image in the CP's memory is not the image in RADIO: the secure world is not asked, nothing started`
    - `PMU after the failed load: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`；`CP_CTRL_NS 0x1, CP_CTRL_S 0x8`；`scion-celld: stage=2 state=1 ...`（失败前状态）；失败后安全退出 `state=102`。
    - 32 块对齐读取使 LBA 66050 成功通过：MAIN 的 304 片全部读取成功、无任何 OCS 或重试日志。新的问题只是 MAIN 拷贝后的 CRC 与 TOC 不符（BOOT 一致）。可能：① 原生 UFS 在长读/并发（root 在 UFS 上运行）中某片数据损坏或不稳定（32 块读取仍有静默错误）；② scratch→CP 内存（写合并映射）写入/回读问题（缺屏障等）；③ 确定性数据错误。`bootable-gl863` tag = 主仓库 `0872f9b` / XNU `795e6f9`。
- `gl864-diag`（诊断版，阶段 2 `cp=2` 的 MAIN CRC 不一致定位；仍不启动 CP）：
  - `radio_read_piece(name, chunk_off, blocks, buf)`：30 块/片（32 块 = 128 KB）的 RADIO 读 + 最多 3 次重试与日志；`radio_read_aligned(name, dst, src_off, size, crc_out)`：每片先读入 scratch，再读入 scratch2，若两片需求区间 `memcmp` 不同则打印 `RADIO piece at <off> (<len> bytes): the two reads DIFFER (first CRC ..., second CRC ..., first difference at byte <RADIO off>)` 与总差异片数，仍使用第一次读；用 `crc32_feed` 流式计算按顺序的 RADIO 读出数据 CRC，写入 `*crc_out`；仍只 memcpy 需求区间到 `dst`。
  - `crc32_of` 拆为文件级 `crc32_nibble[16]` + `crc32_feed(c,p,n)` + `crc32_of`（算法不变）。
  - `copy_entry()`（S5000AP）在拷贝完成后加 `__builtin_arm_dsb(0xf)`，然后对 CP 内存 `dst` 计算 CRC，并额外打印：`cp: MAIN: the data as read from RADIO has CRC %#x; the CP's memory reads back as CRC %#x; the table's is %#x: %s`（BOOT/MAIN/VSS 均打印）。
  - 诊断前缀 `[gl864-diag]`（两文件）。S9 路径不变；S9 主机测试通过，S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl864-diag.tar`，SHA-256 `eb57ad2b301d61359209a88e8528f87d139f8f78cb12c0d86516dbe275772322`；基底仍 `gl857-base.tar`；kernel 16,897,200 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。每片双读使 MAIN 拷贝约 2 倍时间（约 10 s）。
  - 实机日志（`logs/usb-console-gl864-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `[gl864-diag] cp: BOOT: the data as read from RADIO has CRC 0x61f2df69; the CP's memory reads back as CRC 0x61f2df69; the table's is 0x61f2df69: THE SAME`
    - `[gl864-diag] cp: MAIN: 39823264 bytes of RADIO at 0x2420 copied to the CP's memory at 0x10000 in 5139 ms; read back, their CRC is 0xcdfbfdf8, the table's 0x86a61c5e: DIFFERENT`
    - `[gl864-diag] cp: MAIN: the data as read from RADIO has CRC 0x86a61c5e; the CP's memory reads back as CRC 0xcdfbfdf8; the table's is 0x86a61c5e: DIFFERENT`
    - 没有 `DIFFER` 行（每片 32 块两次读相同），没有重试/OCS 行：**UFS 读出的数据正确且稳定**（read CRC == TOC `0x86a61c5e`）。加 DSB 后 CP 内存回读 CRC 仍不对（`0xcdfbfdf8`，与 gl863 无 DSB 时的 `0x6e867a71` 不同）→ 数据在写入 CP 内存的 `memcpy` 之后/对外可见时就不一致，且在不同运行间变化。失败后安全退出 `state=102`，未 SMC mode 0、未写 `AP2CP_CFG`、未启动 CP。`bootable-gl864` tag = 主仓库 `1841e31` / XNU `a5b6219`。
- `gl865-diag`（诊断版，阶段 2 `cp=2` 的 CP 内存回读不一致定位；仍不启动 CP）：
  - `load_and_check()`：`cp_power_first()` 成功后读取 `AP2CP_CFG`（`cp.cfg` 0x15020000）并打印 `cp: AP2CP_CFG is %#x after the power domain is up`；若 bit0 为 1 则写回 `cfg & ~1u`、等 5 ms、打印 `cp: AP2CP_CFG had bit 0 set; cleared to %#x and waited 5 ms`（假设：S-Boot 留下 1 时 CP 在 `cp_init` 释放后提前运行改写自身内存）。此前从未读过/写过这个寄存器。
  - `radio_read_aligned`：每片 `memcpy` 到 CP 内存后 `__builtin_arm_dsb(0xf)` 并立即 `memcmp(dst, scratch, want_len)`；不一致时（前 5 片）打印 `cp: <name>: piece at <chunk_off>: the CP's memory differs right after the copy (RADIO byte <off>: wrote %02x, read %02x)`，并统计差异片总数，结尾与双读差异一起打印 `cp: <name>: %u pieces differed between their two reads; %u pieces' CP memory differed right after the copy`。
  - `copy_entry()`：拷贝后立即算第一次 CP 内存 CRC 并按原格式打印 `read-back ... CRC ... table ...` 与 `data as read from RADIO has CRC ...; CP's memory reads back as CRC ...; table's is ...`；`IOSleep(100)` + DSB 后再算一次并打印 `cp: <name>: the CP's memory's CRC 100 ms later is %#x[ (IT CHANGED)]; AP2CP_CFG %#x, CP_CONFIGURATION %#x, CP_STATUS %#x, CP_OUT %#x`；返回要求两次 CRC 都等于 TOC CRC。
  - 其余保持 gl864（每片双读比较、对齐 32 块、3 次重试）；诊断前缀 `[gl865-diag]`（两文件）。S9 主机测试通过、S10 分支主机编译通过（S10 host 测试运行时按旧布局/缺映射会崩，仅作编译检查）。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl865-diag.tar`，SHA-256 `4f8ab78574b3cb2293bfdd3f3f056ee68328dc0c809d330868e5814e2eff0d95`；基底仍 `gl857-base.tar`；kernel 16,897,200 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl865-diag.txt`，COM8 打开后 60 s）：开机与阶段 2 前半正常：
    - `[gl865-diag] cp: CP_CTRL_S 0 -> 0x8 (start), the secure world answered 0`；`[gl865-diag] cp: the CP's power domain is up (CP_STATUS 0x1, CP_CONFIGURATION 0x1, CP_IN 0x10)`。
    - 紧接着（下一次访问即新加的 `rd(cp.cfg, 0)` 读 `AP2CP_CFG`）panic：
      `--- panic on MPIDR 0x0000000000000400: Unhandled implementation specific error`；
      `--- the last exception: ESR_EL1 0x00000000be000011 FAR_EL1 0x0000000100e50000 ELR_EL1 0xfffffff00793d890`；
      栈帧（用 `llvm-nm -n` 对 `mach.development.bcm2837.unstripped` 解析）：`_cp_thread` → `_hakios_say` → `_snprintf_func`/`_vsnprintf` → `___doprnt` → `_fleh_serror` → `_Assert` → `_panic_trap_to_debugger`。
    - 结论：`AP2CP_CFG` 在此时（`cp_init` 后、SMC mode 0 检查前）读写会触发异步外部错误 SError（与 S9 驱动注释里的警告一致；“touched once, at the start, as Samsung's driver does” 发生在镜像加载与 SMC 检查之后的 start 阶段）。因此本版读 `AP2CP_CFG` 导致 panic；已移除该读取；`gl865-diag` 不打 `bootable` tag。
- `gl866-diag`（诊断版，阶段 2 `cp=2` 的 CP 内存回读不一致定位，不碰 `AP2CP_CFG`；仍不启动 CP）：
  - 恢复 `load_and_check()`：移除 `AP2CP_CFG` 读取/清零块，仅保留注释提醒该寄存器在 SMC 镜像检查前不可读、只在 `start()` 阶段按 S9/Samsung 方式读写。
  - 保留 gl865 新增的其余诊断：`radio_read_aligned` 每片 `memcpy` 后 `__builtin_arm_dsb(0xf)` 并立即 `memcmp(dst, scratch)`（不一致前 5 片打印 `piece at ... the CP's memory differs right after the copy (RADIO byte ...: wrote %02x, read %02x)`，结尾打印总差异片数）；`copy_entry()` 拷贝后立即算 CP 内存 CRC，`IOSleep(100)` + DSB 后再算一次，打印 `the CP's memory's CRC 100 ms later is %#x%s; CP_CONFIGURATION %#x, CP_STATUS %#x, CP_OUT %#x, CP_IN %#x`（`%s` 为 ` (IT CHANGED)` 或空）；移除了日志里对 `AP2CP_CFG`（`rd(cp.cfg,0)`）的读取。其余同 gl864（每片双读比较、对齐 32 块、3 次重试、TOC/BOOT/MAIN/VSS、S9 路径不变）。
  - 诊断前缀 `[gl866-diag]`（两文件）。S9 主机测试通过、S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl866-diag.tar`，SHA-256 `a0bd2025697edc76977f296a1e6e458d223ccb0dde6951a5ccb30b36075ea466`；基底仍 `gl857-base.tar`；kernel 16,897,200 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl866-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - BOOT：`the data as read from RADIO has CRC 0x61f2df69; the CP's memory reads back as CRC 0x61f2df69; the table's is 0x61f2df69: THE SAME`，100 ms 后仍 `0x61f2df69`，`CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`。
    - MAIN 拷贝耗时 9428 ms，无任何 `differs right after the copy`、无 `pieces differed`、无重试/OCS：`the data as read from RADIO has CRC 0x86a61c5e; the CP's memory reads back as CRC 0x844b85ee; the table's is 0x86a61c5e: DIFFERENT`；随后 `the CP's memory's CRC 100 ms later is 0xb521ef90 (IT CHANGED); CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`。
    - 解析：每个 128 KB 片写入 CP 内存后立即比较都等于读到的数据；但整段 MAIN 的 CRC 不一致，且 100 ms 后又变了 → 写入本身正确，**CP 内存在拷贝期间/之后被另一个执行者持续改写**。最可能：`cp_power_first()` 在拷贝**之前**完成了 9820 `cp_init`（`CP_CTRL_S=0x8`、`CP_CONFIGURATION=1`、`CP_STATUS=1`），CP 核心已开始运行并修改自身内存（BOOT 区未被改到、MAIN 区被改）。失败后安全退出 `state=102`，未写 `AP2CP_CFG`、未启动 CP。`bootable-gl866` tag = 主仓库 `b028794` / XNU `af80450`。
- `gl867-diag`（诊断版，阶段 2 `cp=2` 改为“CP 复位时加载，再上电校验”；仍不碰 `AP2CP_CFG`、不写闪存）：
  - `load_and_check()`（仅 S5000AP）：开头不再调用 `cp_power_first()`/SMC mode 2，改为打印 `cp: the image is loaded while the CP is held in reset: CP_STATUS %#x, CP_CONFIGURATION %#x`（若 `CP_STATUS & 1` 则再打印 `ALREADY up before the load ... a warm boot?` 警告），然后照常复制 BOOT/MAIN/TOC/VSS、NV 填零（此时 CP 应保持复位，不能运行改写内存）；全部拷贝完成后才 `if (!cp_power_first()) return false;`（9820 `cp_init`）→ SMC mode 2（SSS 时钟开/关）并打印回答 → SMC mode 0 镜像校验（`mode = cp.mem_table ? CP_MEM_PA : 0;`、`0x100 → mode 8` 续跑）。S9 路径保持原顺序（`cp_power_first` → mode 2 → 拷贝 → mode 0）。
  - 保留全部 gl866 诊断（每片双读比较、每片写后 DSB 立即比较、拷贝后立即与 100 ms 后两次 CP 内存 CRC、BOOT/MAIN/VSS 三值 CRC、PMU 寄存器日志）；不再读取 `AP2CP_CFG`。诊断前缀 `[gl867-diag]`（两文件）。S9 主机测试通过、S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl867-diag.tar`，SHA-256 `bcdd829fba181e5aca6b126ad890818515f15d13a80c03a120fcbbc741a38073`；基底仍 `gl857-base.tar`；kernel 16,897,200 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl867-diag.txt`，COM8 打开后 60 s；刷入本镜像后开机成功）：
    - `[gl867-diag] cp: the image is loaded while the CP is held in reset: CP_STATUS 0, CP_CONFIGURATION 0`；BOOT 三值一致、100 ms 后仍 `0x61f2df69`。
    - `[gl867-diag] cp: MAIN: piece at 0x1fe2000: the CP's memory differs right after the copy (RADIO byte 0x1ff2460: wrote 44, read 00)`；`0 pieces differed between their two reads; 1 pieces' CP memory differed right after the copy`。
    - 整段：`the data as read from RADIO has CRC 0x86a61c5e; the CP's memory reads back as CRC 0xaa0959a4; the table's is 0x86a61c5e: DIFFERENT`；100 ms 后 `0x2198b643 (IT CHANGED); CP_CONFIGURATION 0, CP_STATUS 0, CP_OUT 0x1, CP_IN 0xc`。
    - 定位：差异字节在 MAIN 偏移 `0x1fe2000 - 0x2420 + 0x420` 附近，换算到 CP 物理地址 = `0xF0000000 + 0x10000 + (RADIO 0x1ff2460 - 0x2420)` = **0xF2000040**（或按片首 0x1fe2000 得 0xF1FD0000..0xF2010000 跨入 0xF2000000）。启动日志 `[gl867-diag] ufs: own: memory: 4096 KB at f2000000, physical memory outside XNU's RAM...` 表明 HakiOS 原生 UFS own 模式的 4 MB 私有内存（列表/描述符 512KB + 槽缓冲 3584KB）就在 `0xF2000000..0xF23FFFFF`，**完全落在 S10 CP 的 `modem_if`（0xF0000000..0xFB8FFFFF）内**。加载 CP 的 MAIN 写到 `0xF2000000` 时覆盖了 UFS 自己的槽缓冲和传输结构（同一进程正在读 UFS），于是：每个 128KB 片刚写完时多半正确、个别字节已变 0；之后 CRC 持续变化（UFS 还在用它/清理它）；也解释了 gl860–862 在 LBA 66050 的 OCS 27（先覆写了 UFS 缓冲导致后续请求失败）和 gl863/864/866 的 CRC 漂移。CP 在此过程中一直保持复位（`CP_CONFIGURATION 0, CP_STATUS 0`），并非 CP 运行。
    - 失败后安全退出 `state=102`，未写 `AP2CP_CFG`、未启动 CP。`bootable-gl867` tag = 主仓库 `9730977` / XNU `a222dd9`。
- `gl868-diag`（修复 UFS own 内存与 CP 重叠；仍 `cp=2`，沿用 gl867 的加载顺序与全部诊断；不碰 `AP2CP_CFG`、不写闪存）：
  - `drivers/storage/ufs/hakios.ufshc.c`：新增 `UFSHC_S10_MEM_PA 0xE8000000ULL`、`UFSHC_S10_MEM_BYTES 0x400000ULL`，exynos9820 的 `.carve_pa/.carve_size` 从 `0xF2000000/0x400000` 改为这两个宏；注释说明 0xF2000000 位于 S10 CP `modem_if` 内、加载 CP 时覆盖 UFS 槽与列表（gl860–867 的 OCS 0x27 与 CRC 漂移根因），0xE8000000 位于低端库空档：loader payload 块 `0xE0000000..0xE4000000` 之后、pstore `0xEB308000` 之前，避开 ABOX ring `0xC1000000`、显示 `0xD4..`（scan/pool）/相机 `0xD8.../0xDC...`、CP `0xF0000000..0xFD900000` 与 XNU RAM（0x880000000 高库）。
  - `drivers/modem/hakios.shannon.c` 保持 gl867 的顺序与诊断（CP 复位时拷贝 TOC/BOOT/MAIN/VSS/NV → `cp_power_first()`/9820 `cp_init` → SMC mode 2 → mode 0/`CP_MEM_PA`/`0x100→mode 8`；每片双读/立即比较、立即与 100 ms 后 CRC、PMU 寄存器）；两文件诊断前缀改 `[gl868-diag]`。
  - S9 主机测试通过、S10 分支主机编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl868-diag.tar`，SHA-256 `d696a9eb6386bc6cf44f07367a48b7d828acfa45ecfe67fa375b1819a3ae0a25`；基底仍 `gl857-base.tar`；kernel 16,897,152 字节，cmdline 503 字节（`cp=2 cp_delay=10`）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl868-diag.txt`；刷入本镜像后开机成功）：
    - `[gl868-diag] ufs: own: memory: 4096 KB at e8000000, physical memory outside XNU's RAM: 512 KB mapped write-combined, 3584 KB cached`。
    - `[gl868-diag] cp: the image is loaded while the CP is held in reset: CP_STATUS 0, CP_CONFIGURATION 0`；BOOT 稳定 `0x61f2df69`。
    - MAIN 拷贝 9734 ms：`the data as read from RADIO has CRC 0x86a61c5e; the CP's memory reads back as CRC 0x86a61c5e; the table's is 0x86a61c5e: THE SAME`；100 ms 后仍 `0x86a61c5e`（无 `differs right after`/`pieces differed`/`IT CHANGED`/重试/OCS）。
    - VSS 1433 ms：`the data as read from RADIO has CRC 0xe8f575e3; the CP's memory reads back as CRC 0xe8f575e3; the table's is 0xe8f575e3: THE SAME`；100 ms 后仍相同。
    - `[gl868-diag] cp: CP_CTRL_S 0 -> 0x8 (start), the secure world answered 0`；`the CP's power domain is up (CP_STATUS 0x1, CP_CONFIGURATION 0x1, CP_IN 0x10)`；`the secure world asked to open the CP's memory for loading (mode 2): it answered 0xb (CP not working)`；`the signature check answered 0x100 and was continued 76 times with mode 8: it then answered 0 (no error)`；`THE SECURE WORLD'S CHECK of the image (mode 0, memory 0xf0000000, BOOT 8176 bytes, MAIN 39823264 bytes): it answered 0 (no error)`。
    - `PMU after the check: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0x10`、`CP_CTRL_NS 0x1, CP_CTRL_S 0x8`；`stage 2 done: the image is loaded and accepted, the CP is not started`；未写 `AP2CP_CFG`、未启动 CP。`bootable-gl868` tag = 主仓库 `c8c8dd5` / XNU `bbdb080`。
- `gl869-diag`（诊断版，首次启动 CP：`cp=3 cp_delay=10`；镜像已通过安全校验后才读写 `AP2CP_CFG`，不写闪存）：
  - `drivers/modem/hakios.shannon.c` 保持阶段 2 顺序/诊断与阶段 3 的 `start()` 实现（清 mailbox 与 AP state、打印 IPC 现状、读 `AP2CP_CFG` 并写 1 再读回、3 s 等 CP boot loader state、清 raw 队列并写 magic `BOOT`、AP state 置 status 1、`boot_ask(0x900d, 0xa00d)` 与 `boot_ask(0x9f00, 0xaf00)`、15 s 等主程序、写 SBD 环表、响应 `INIT_START`/`PIF_INIT_DONE`/`PHONE_START`）；启动后轮询 mailbox 状态/中断与 ring，`cp_wait` 20 s 后 `dump_pc_no_pg` + 清 `CP_CONFIGURATION` 复位 CP；S9 路径不变。
  - `drivers/storage/ufs/hakios.ufshc.c` 保持 `UFSHC_S10_MEM_PA 0xE8000000`；两文件 `hc_say`/`cp_say` 诊断前缀改 `[gl869-diag]`。
  - S9 主机测试通过（3754 checks, 0 failed）、S10 分支主机编译通过。镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl869-diag.tar`，SHA-256 `2d2ba85284e079b5ef1fc781726f0d381a02f26e1fc820d50c7b287314c965c4`；基底仍 `gl857-base.tar`；kernel 16,897,152 字节，cmdline 503 字节（`cp=3 cp_delay=10`，镜像内已确认）；loader/ramdisk/kernel.ver 与 gl857 相同。
  - 实机日志（`logs/usb-console-gl869-diag.txt`，COM8 打开后 60 s；开机成功）：
    - `[gl869-diag] cp: AP2CP_CFG was 0: writing 1, the CP's processor may run`；`[gl869-diag] cp: AP2CP_CFG is 0x1`。
    - `[gl869-diag] cp: THE CP'S BOOT LOADER RUNS: its state word 0x2 (state 1) 5 ms after the start`；`the IPC memory with the boot loader running: magic 0xfffeffff access 0xffff7fff, queue words 0xffffffff 0xfffdffff 0xffffffff 0xffffffff`。
    - `[gl869-diag] cp: the magic "BOOT" written, the AP's state word now 0x6a2 (its state field 1: boot confirmed)`；`the boot loader was asked 0x900d and answered 0xa00d after 3 ms (as Android's daemon expects)`；`the boot loader was asked 0x9f00 and answered 0xaf00 after 1 ms (as Android's daemon expects)`；`the boot loader's handshake is complete; waiting for the CP's main program`。
    - `[gl869-diag] cp: the CP says INIT_START (it runs its main program)`；`the ring table written: 10 channels, the table ends at 36316 of 65536, the buffers at 4374528 of 5242880`；`told the CP PIF_INIT_DONE`；`the CP's state word is now 0x22 (state 1, active 1)`；`the CP says PHONE_START: THE CP IS UP (its state word 0x22: state 1, active 1)`。
    - 阶段 3 未发 `INIT_END`，PHONE_START 每约 100 ms 重复（日志只打印第 20、40…200 次，最后一次计数 `PHONE_START 201 times, last phone state -1`）；`state 3; frames from the CP by ring: ... 0 ...; control messages 0, file requests 0`；`mailbox now: ... words 0-9: 0xcd 0xc8 0x6a2 0x22 0 0 0 0 0 0 (CP's state 1, active 1)`；`PMU now: CP_CONFIGURATION 0x1, CP_STATUS 0x1, CP_OUT 0x1038, CP_IN 0`。
    - 20 s 观察结束：`stopping the CP (the watch is over, or asked to)` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`；`PMU after the stop: CP_CONFIGURATION 0, CP_STATUS 0, CP_OUT 0x18021, CP_IN 0xc`。未写闪存。`bootable-gl869` tag = 主仓库 `5208c24` / XNU `8518326`。
- `gl870-diag`（诊断版，删除开机自动解锁并复核阶段 3：`cp=3 cp_delay=10`；不写闪存）：
  - `userland/src/inject_sb.c`：删除 `autounlock` 参数读取、对应日志与 10 s 后 `dispatch_after` 自动 `unlock()`；保留 `com.hakios.unlock` 显式通知（默认启动流程不发送），开机停在锁屏等待上滑；`unlock()` 与 `UNLOCK_SOURCE_COVER_SHEET` 仍供该通知使用。
  - 重编 `libhakios.sb.dylib` 为 138,688 字节（`strings` 无 `autounlock`）；`scripts/repack-ramdisk-file.sh lib/libhakios.sb.dylib /root/hakios-build/scion-kernel/userland/obj/libhakios.sb.dylib boot-beyond1lte-batt-c8-gpu-gl870-base boot-beyond1lte-batt-c8-gpu-gl857-base.tar` 校验 604 条目中仅 `lib/libhakios.sb.dylib` 更新、其余 603 个逐字节一致（新 APFS 12,726,272 字节 ≤ 原 12,750,848，slack=240，补零 24,576），生成新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl870-base.tar`（SHA-256 `d71dba24cc672ba2188745a826bc8b217815bad2af33ce955a08d4f3cbaf32eb`）并更新 `dist/base-image.txt`。
  - `scripts/pack-replace-kernel.sh`（仓库与根副本相同）：cmdline 条目去掉 `autounlock=` token（打印 `cmdline: 去掉 autounlock=（不再开机自动解锁）`）；从 `docs/boot-args.md`（813→812、用户空间 284→283）、`configs/boot-args.lst`、`configs/symbols.tsv`、`configs/common_defconfig` 删除 `autounlock`/`CONFIG_AUTOUNLOCK` 条目；`docs/USB-INSTALL-S10.zh.md` 同步说明；两驱动诊断前缀改 `[gl870-diag]`。S9 主机测试通过（3754 checks, 0 failed）、S10 分支编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl870-diag.tar`，SHA-256 `c22228656ea99fa7691beea2f0eeb9912af2cf63f7c44c1bf84f25746f70380c`；基底 `gl870-base.tar`；kernel 16,897,152 字节（157 个 `gl870-diag`、0 个 `gl869-diag`/`autounlock`）；cmdline 489 字节（解析确认无 `autounlock`、含 `cp=3 cp_delay=10`）；ramdisk SHA-256 `ce03d7c03f35c8c258c020b6f7f5c2c206c8021342de391835df7bc6c0d1d5b4`（12,750,848 字节）。
  - 实机日志（`logs/usb-console-gl870-diag.txt`，COM8 打开后 60 s；开机成功）：无 `hakios: unlock`、`autounlock` 或 `lock screen stays` 行（`unlock()` 的日志没有出现 → 自动解锁未被调用）；`[gl870-diag] cp: AP2CP_CFG was 0: writing 1, the CP's processor may run`、`AP2CP_CFG is 0x1`、`THE CP'S BOOT LOADER RUNS: its state word 0x2 (state 1) 5 ms after the start`、两次握手 `0xa00d`（3 ms）/`0xaf00`（1 ms）、`INIT_START`、`the ring table written: 10 channels, the table ends at 36316 of 65536, the buffers at 4374528 of 5242880`、`told the CP PIF_INIT_DONE`、`PHONE_START: THE CP IS UP`、`state 3`、`THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`；`[gl870-diag] ufs: own: memory: 4096 KB at e8000000`。`bootable-gl870` tag = 主仓库 `961b311` / XNU `4324fad`。
- `gl871-diag`（诊断版，进入阶段 4：`cp=4 cp_nv=2 cp_delay=10`；EFS 只读，不写任何分区）：
  - `drivers/modem/hakios.shannon.c`：两文件诊断前缀改 `[gl871-diag]`；顶部注释更新 `cp_nv=2` 同样可用于阶段 4、EFS 仅在 `cp_nv=2` 时只读（不挂载、不写）。阶段 4 逻辑未变（沿用 S9 已验证的 link 流程与 S10 10 通道 SBD 环表）：`fill_nv()` 在 `cp_nv=2` 时调用 `nv_from_efs(1,048,576)` → `hakios_ufs_read_partition("EFS", ...)` 只读分区 → `hakios.ext4ro.h` 打开 ext4、`ext4ro_read_file("/nv_data.bin")` 读入 `cp.nv_ram`（日志只输出大小/CRC 前 4 位）→ 复制到 CP 内存偏移 0x5600000（物理 0xF5600000），`cp.nv_loaded = true`；若 EFS/NV 读取失败会打印 `cp_nv=2: ... not going on` 并以 `state=102` 安全退出，不启动 CP。阶段 2 校验、阶段 3 启动仍通过后，`PHONE_START` 时（`nv_loaded` 为真）阶段 4 先发 FMT `LOW POWER MODE`（0x01/0x07，数据 `{0x01,0x00}`）再发 `INIT_END`（重复直到 CP 停止重复 `PHONE_START`），置 `cp.link`/`set_state(4)`；25 s 观察窗内记录 FMT 控制消息（phone state 等）、RFS 文件请求（NV 读/写仅用 RAM 副本应答；未开 `cp_rfs` 时普通文件打开仅记录不答）、状态变化；若 CP 未确认低功耗 5 s 或报告注册状态则立即停止复位。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl871-diag.tar`，SHA-256 `0801bd00de325947bc75c10b037c7c712f7128597fdc1a46643f7a1fa7d72b0f`；基底仍 `gl870-base.tar`；kernel 16,897,152 字节（157 个 `gl871-diag`、0 个 `gl870-diag`/`autounlock`）；cmdline 497 字节（`cp=4 cp_nv=2 cp_delay=10`，已解析确认无 `autounlock`）；loader/ramdisk 与 gl870-base 相同。S9 主机测试通过（3754 checks, 0 failed）、S10 分支编译通过。
  - 实机日志（`logs/usb-console-gl871-diag.txt`，COM8 打开后 60 s；开机成功、可进入系统）：
    - `[gl871-diag] cp: NV: EFS's /nv_data.bin read READ-ONLY (EFS 20971520 bytes, ext4 blocks of 4096; the file 1048576 bytes, CRC-32 0f3c..., 44 ms): kept in RAM only`；`the RAM copy of EFS's nv_data.bin (1048576 bytes) copied to the CP's memory at 0x5600000`。
    - 阶段 2/3 照常通过；阶段 4 `sent to the CP on channel 235: group 0x1 number 0x7 type 0x1, sequence 1, 2 bytes of data`、`"LOW POWER MODE" (the radio off) put in the ring for the CP, the first thing it will find; then told the CP INIT_END`、`the CP has stopped repeating PHONE_START 351 ms after INIT_END: it took it, the link is up`。
    - `from the CP on channel 235: group 0x13 number 0x5 type 0x3 (notification), its sequence 0 answering ours 0, 18 bytes of data (its length word 25)`；`FILE REQUEST 1 from the CP (not answered): command 0xb, id 1, 25 bytes in all`；状态字短暂 `0x23` 后回 `0x22`；`state 4; frames from the CP by ring: ... ipc0 1 ... rfs0 1 ... control messages 1, file requests 1 (0 answered ...), PHONE_START 1 times, last phone state -1`；`no "low power mode" from the CP 5 s after it was asked (its last phone state: -1): it is stopped now` → `stopping the CP (it did not confirm low power mode)` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`。未写闪存、无 panic。`bootable-gl871` tag = 主仓库 `0725846` / XNU `480b467`。
    - 解析：RFS 帧 6 字节头的 cmd 字节是 `libsamsung-ipc` `include/rfs.h` 16-bit 命令的低 8 位（NV read 1=0x4201、write 2=0x4202、OPEN FILE 0x11=0x4211），所以 `0x0b` = `IPC_RFS_UNLINK_FILE`（0x420b）：CP 请求删除一个 EFS 文件并等待应答（`struct ipc_rfs_unlink_file_request_header { int path_len; }` + 路径）。阶段 4 原来只答 NV 读/写与（开 `cp_rfs` 时）OPEN FILE，未答此请求；gl872 只回 `{ret=-1, err=ENOENT}`，绝不真正删除任何文件。
- `gl872-diag`（诊断版，阶段 4 继续：`cp=4 cp_nv=2 cp_rfs=1 cp_delay=10`；只读 EFS、不写任何分区、不删除任何文件）：
  - `drivers/modem/hakios.shannon.c`：两文件诊断前缀改 `[gl872-diag]`；新增 `rfs_file_cmd_name()` 与 `rfs_print_path()`；`rfs_received()` 在 `cp_rfs=1` 且 `cp.nv_ram != NULL` 时对通用文件级 RFS 命令族（READ/WRITE/LSEEK/CLOSE FILE、RENAME/UNLINK FILE、MAKE/REMOVE/OPEN/CLOSE DIR、FTRUNCATE FILE、GET HANDLE INFO、CREATE FILE；不含需要专用响应结构的 PUT/GET FILE、GET_FILE_INFO、READ_DIR、NV_WRITE_ALL）回 8 字节 `{ int32 ret = -1; int32 err = ENOENT }`，打印命令名与 `the %uth`；对 RENAME/UNLINK/MAKE/REMOVE/OPEN DIR 额外解析并打印 `path_len` 与前最多 128 字节可打印路径（不可打印以 `.` 代替）。原有 OPEN_FILE `cp_rfs=1` 回 `{-1, 2}` 与 NV 读/写 RAM 副本逻辑不变。`print_state()` 增加上行环计数行 `uplink ring counters: FMT rp %u wp %u of %u, RFS rp %u wp %u of %u`（判断 CP 是否读走 LPM/应答帧）。S9 主机测试通过（3754 checks, 0 failed）、S10 分支编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl872-diag.tar`，SHA-256 `a40898744620816a193bb9ca98844b5d040e453a578b18aae4679d07f59ee4d1`；基底仍 `gl870-base.tar`；kernel 16,897,408 字节（160 个 `gl872-diag`、0 个 `gl871-diag`/`autounlock`）；cmdline 506 字节（`cp=4 cp_nv=2 cp_rfs=1 cp_delay=10`，已解析确认无 `autounlock`）；loader/ramdisk 与 gl870-base 相同。
  - 实机日志（`logs/usb-console-gl872-diag.txt`，COM8 打开后 60 s；开机成功、可进入系统）：
    - `[gl872-diag] cp: NV: EFS's /nv_data.bin read READ-ONLY (EFS 20971520 bytes, ext4 blocks of 4096; the file 1048576 bytes, CRC-32 0f3c..., 45 ms): kept in RAM only`；`the RAM copy of EFS's nv_data.bin (1048576 bytes) copied to the CP's memory at 0x5600000`。
    - 阶段 2/3 通过；`sent to the CP on channel 235: group 0x1 number 0x7 type 0x1, sequence 1, 2 bytes of data`、`"LOW POWER MODE" (the radio off) put in the ring for the CP, the first thing it will find; then told the CP INIT_END`、`the CP has stopped repeating PHONE_START 351 ms after INIT_END: it took it, the link is up`。
    - `FILE REQUEST 1 from the CP: UNLINK FILE (id 1, 25 bytes in all): answered "not there" (ENOENT), the 1th; nothing opened, created, changed or removed`、`path_len 15, first 15 bytes: "DELETE_ALL_VIS."`；`from the CP on channel 235: group 0x1 number 0x1 type 0x3 (notification), its sequence 1 answering ours 0, 1 bytes of data (its length word 8)` → `power group data: ab 00 00 00 (of 1)`；`a general response to group 0x1 number 0x7 type 0x1: result 0x8000`；`PHONE STATE 1 (low power mode: the radio is off)`（两次）。
    - `OPEN FILE (id 2, 46 bytes): answered "not there" (ENOENT)` 其路径 `CP_AUDIO_SLSI_OMC_AUDIODATA.bin`、`CP_OMC_AUDIO_SLSI.bin`、`CP_AUDIO_SLSI.bin`，各随一条 `CLOSE FILE ... answered "not there" (ENOENT)`；`SIM card type: 02 00`；`SIM status: 00 00` → `82 00` → `83 00`；版本问题回答 `software version "G973NKOU7HWD1"`、`hardware version "MP 0.700"`、`calibration date "20190320"`；频段 `THE MODEM ANSWERED THE BAND SELECTION QUESTION (9 bytes): 02 ff ff ff ff ff ff ff`。
    - `FILE REQUEST 8 from the CP: an NV WRITE, offset 0x80000, 103920 bytes: into the RAM copy only` → `NV write 1 ... kept in RAM only, answered`；`FILE REQUEST 9 ... offset 0, 76028 bytes` → `NV write 2 ... kept in RAM only, answered`（两次 NV 写仅入内核 RAM 副本，未写 EFS）。
    - 25 s 观察结束：`state 4; frames from the CP by ring: ... ipc0 19 ... rfs0 96 ... control messages 19, file requests 9 (9 answered: 2 NV writes kept in RAM, 0 NV reads; 87 frames of other data dropped unread), PHONE_START 1 times, last phone state 1`；`uplink ring counters: FMT rp 3 wp 3 of 16, RFS rp 9 wp 9 of 16`；`stopping the CP (the watch is over, or asked to)` → `THE CP IS IN RESET (CP_STATUS 0, CP_CONFIGURATION 0)`；无 panic、未写闪存。`bootable-gl872` tag = 主仓库 `89c2bdb` / XNU `15ecceb`。
- `gl873-diag`（诊断版，进入阶段 5：`cp=5 cp_nv=2 cp_rfs=1 cp_delay=10`；开启射频并用当前 SIM 搜索/注册网络，仍 EFS 只读/RAM 副本、不写分区不删文件）：
  - 两文件诊断前缀改 `[gl873-diag]`；功能代码不变（阶段 5 逻辑沿用驱动已有实现）。S9 主机测试通过（3754 checks, 0 failed）、S10 分支编译通过。
  - 镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl873-diag.tar`，SHA-256 `a9034437c53965bfd315717eeca9c60efab98cb74a869887cfdf7ab08fed1afc`；基底 `gl870-base.tar`；kernel 16,897,408 字节（160 个 `gl873-diag`、0 个 `gl872-diag`/`autounlock`）；cmdline 506 字节（`cp=5 cp_nv=2 cp_rfs=1 cp_delay=10`，已解析确认无 `autounlock`）；loader/ramdisk 与 gl870-base 相同。
  - 待刷机抓 `[gl873-diag]` 日志：期望 `STAGE 5: the SIM is ready (status 0x83) and the CP is in low power mode: asking for NORMAL mode`、发送 `group 0x1 number 0x7 type 0x1 ... 2 bytes of data`（`02 02`）、general response `result 0x8000`、`PHONE STATE 2 (NORMAL: the radio may be on)`、`REGISTRATION: technology ..., domain ..., state 2 (HOME)` 与 `REGISTERED ... ms after normal mode was asked for`、`SERVING NETWORK: operator code ...`、`SIGNAL (...)` 报告；若 SIM 锁定（状态 1-8）不会尝试 PIN，只保持低功耗并停止。随后 `STAGE 5: registered for two minutes ... asking for LOW POWER MODE` → `PHONE STATE 1` → `the CP is in low power mode again ...` → 复位。
