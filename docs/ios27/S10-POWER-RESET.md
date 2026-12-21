# Galaxy S10 (beyond1lte) 真关机 / 真重启（gl971–gl973）

状态：gl972 实机日志确认“重启”真正复位并重新开机；gl973 为清理临时日志后的交付版（待实机确认开机、重启、关机）。

## 原问题与证据

iOS “关机 / 重启”时黑屏转圈后停住、COM8 不掉。gl971 抓取 `logs/usb-console-gl971-3.txt`：

- line 9809 `Will be calling reboot(2) with flags: 0x0`；
- line 9813 `launchd quiesce complete`；
- 之后 36 秒内核仍运行：`cpufreq_gov` 打到 60 s、`acpm: tmu 33-36 C` 持续应答、line 9827-9859 正常启动慢核 CPU1-3（`small_cores_after=28`）；APM 一直未被停止，说明还没走到 `hakios_exynos_halt_off()` 的 `hakios_acpm_stop()`。XNU 标准 `printf` 不在 USB loader_log 中，所以看不到 `syncing disks` / `MACH Reboot`。

`refs/hackios-op8pro/docs/TODO.md` 与 `xnu/files/osfmk/arm64/loader_return.c:463` 记载同类 HakiOS 移植上 XNU 自己的 unmount 序列会在 HFS 数据卷停住；`docs/BUG-EL2-EARLYMEM-SRESET.md` line 215-219 记载 S10 上运行中访问 PMU `0x400-0x43F` 会挂死整机，uH 复位写 `0x15863A00 = 3`。

## 最终实现（gl972 验证，gl973 清理日志）

XNU `bsd/kern/kern_shutdown.c` `reboot_kernel()`：对非 `RB_PANIC`/`RB_QUICK` 在进入 XNU unmount 序列前直接调用 `hakios_s10_fast_end(howto)`：

1. `sync_internal()`（有界 5 s）；
2. 对所有 `hfs` 挂载点执行 `VFS_SYNC(MNT_WAIT, vfs_context_kernel())`；
3. `hakios_adreno_stop()` / `hakios_wifi_stop()` / `hakios_adsp_stop()` / `hakios_mpss_stop()`；
4. `hakios_exynos_halt_off((howto & RB_HALT) ? FALSE : TRUE)`，成功后机器立即复位或断电，不再进入后续 unmount。

`drivers/soc/exynos/hakios.exynos9820_cpu.c`：

- `PMU_SIZE = 0x4000`，覆盖 `SWRESET +0x3A00`；
- `pmu_swreset()`：只写 `PMU SWRESET (0x3A00) = 3`（S10 uH 的复位写法）；**不写 `RST_STAT (0x404)`、不写 INFORM2/3**；
- `hakios_exynos_halt_off(reboot)`：映射 PMU、`hakios_acpm_stop()`；`reboot=TRUE` 直接 `pmu_swreset()`；`reboot=FALSE` 清 `PS_HOLD_CONTROL (0x030C)` bit 8，等 1 秒仍未断电（接充电器或未生效）则 `pmu_swreset()`（S-Boot 充电/重启）；最后 `wfi` 循环。`halt_all_cpus()` 仍调用同一函数作为兜底。

## gl972 实测（`logs/usb-console-gl972.txt`）

- line 11107 `Will be calling reboot(2) with flags: 0x0` → line 11112 `launchd quiesce complete`；
- line 11113 `gl972: reboot(2) syscall opt=0x0`、11114 checks error=0、11115 `reboot_kernel enter`、11116 `fast_end enter`、11117 `sync_internal done`、11118 `hfs sync done`；
- 11119-11137 WiFi/PCIe 有序停止；
- 11138 `calling halt_off`、11139 `halt_off enter reboot=1`、11140 `acpm_stop -> 0`、11141 `pmu_swreset: write SWRESET 0x3a00 = 3`；
- line 11143 `COM8 lost at 2026-12-22T00:48:10.0189168+08:00`（真正复位，USB 断开）；
- line 11145 `COM8 opened (#2) at 00:48:37.565`，随后重新出现 S-Boot/内核启动日志并进入 backboardd/SpringBoard 启动阶段。

gl973 删除所有 `gl972:` 临时打印和 `delay(50ms)`；逻辑不变。

## 验收

- **重启**（可插 USB）：应真正复位、经 S-Boot 重新开机回系统，COM8 先消失再重新枚举；
- **关机**：先拔掉 USB 线，清 PS_HOLD 后应真断电、COM8 消失，按电源键可重新开机；
- 插着 USB 线点关机时，VBUS 保持供电，1 秒后走 SWRESET 重启（与原厂 `sec_power_off()` 一致），不是卡住。
