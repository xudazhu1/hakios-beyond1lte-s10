# Galaxy S10 (beyond1lte) 真关机 / 真重启（gl971）

状态：已编译打包，待在 S10 上刷机验证。

## 问题

iOS 系统“关机 / 重启”时黑屏中间转圈 1–2 秒后停住，COM8 不掉。XNU 的关机/重启最终路径为：

`reboot_kernel()`（`bsd/kern/kern_shutdown.c`，sync / 卸载文件系统）
→ `host_reboot()`（`osfmk/kern/machine.c`）
→ `halt_all_cpus(reboot)`（`osfmk/arm64/machine_routines.c`）
→ `PEHaltRestart()`（S10 上 `PE_halt_restart` 为 NULL，无实际硬件动作）
→ `hakios_adreno_stop()`
→ `hakios_exynos_halt_off(reboot)`
→ `loader_exit_wanted(reboot)` → `loader_return()`（末尾 `for(;;) wfe`）。

gl970 及以前，S10 的 `hakios_exynos_halt_off()` 是 `drivers/core/hakios.stubs.c` 的空 stub（S9 的 `hakios.exynos_poweroff.c` 只在 boot-arg `halt_off=N` 且非 reboot 时动作），所以进程 1/BSD 侧做完 sync 后只停住 boot CPU，没有真正写复位或断电寄存器。旧日志（`logs/usb-console-gl941.txt`）中可见 `CPU halted` / `HALT: PEHaltRestartInternal(type=0)` 后再无复位、其它核与驱动继续打印。

## 原厂依据（Exynos 9820）

- `CruelKernel/samsung-exynos9820` `drivers/soc/samsung/exynos-reboot.c`，非 `CONFIG_SOC_EXYNOS9810` 分支：
  - `SWRESET = 0x3A00`，`SWRESET_TRIGGER = (1 << 1)`，写 `2` 触发软复位；
  - `RST_STAT = 0x0404`，复位前写 0；
  - `PS_HOLD_CONTROL = 0x030C`，`PS_HOLD_EN = (1 << 8)`，清 bit 8 释放 PMIC 的 PWRHOLD（断电）；
  - `exynos_reboot()` 先 `exynos_acpm_reboot()`（向 APM 发 ACPM STOP），再写 `RST_STAT`、`SWRESET`，随后 `wfi`；
  - `exynos_power_off()` 等待电源键松开后同样停 ACPM，再清 `PS_HOLD_CONTROL` bit 8。
- S10 设备树 `exynos9820.dts` 的 `exynos,reboot` 节点：`pmu_base = <0x15860000>`（即 `hakios.exynos9820_soc.h` 的 `EXYNOS_PMU_PA`）。
- `include/linux/sec_ext.h`：`EXYNOS_PMU_PS_HOLD_CONTROL = 0x030C`，INFORM2/3 = `0x808` / `0x80C`。
- `sec_reboot.c` / `sec_power_off()`：有 AC/USB/WPC 充电器或多次关机失败时改为软件复位（S-Boot 进入充电界面），无充电器才真断电。
- `xnuloader/sboot/hw.h`：`INFORM_NORMAL = 0x12345670`，`INFORM2 = 0x12345678`；软件复位保留 INFORM2/3，S-Boot 按 INFORM3 选择 normal boot。

## 实现（gl971）

`drivers/soc/exynos/hakios.exynos9820_cpu.c`：

- `PMU_SIZE` 从 `0x3000` 扩到 `0x4000`，映射覆盖 `SWRESET +0x3A00`。
- `pmu_swreset()`：`RST_STAT = 0`，`INFORM2 = 0x12345678`，`INFORM3 = 0x12345670`，`SWRESET = (1 << 1)`，每步 `DSB`。
- `hakios_exynos_halt_off(boolean_t reboot)`（被 XNU `halt_all_cpus()` 调用）：
  - 必要时映射 PMU；
  - `hakios_acpm_stop()` 停 APM；
  - `reboot == TRUE`：直接 `pmu_swreset()`，真正复位进入 S-Boot 重新开机；
  - `reboot == FALSE`：读改写 `PS_HOLD_CONTROL` 清 bit 8（PS_HOLD low）；若 1 秒后仍运行（接充电器，或 PS_HOLD 未生效）则 `pmu_swreset()`（与原厂 `sec_power_off()` 一致，接充电器时进入 S-Boot 充电界面，同时避免停在最后画面）；
  - 最后 `wfi` 等待。

`drivers/core/hakios.stubs.c`：`hakios_exynos_halt_off` 空 stub 的条件改为
`#if !defined(HAKIOS_EXYNOS_POWEROFF) && !defined(HAKIOS_EXYNOS_9820_CPU)`，使 S10 绑定真实实现；S9 仍用 `hakios.exynos_poweroff.c`，其它平台保持空 stub。

同时按固化规则清理了相关调试打印/自检：

- `hakios.exynos9820_cpu.c`：删除全部 `say`、`dump_sboot_log()`、INFORM3 `BOOT` 标记自检、PMIC/WDT dump、每次 CPU_ON 前 1 秒 `delay_for_interval` 和读回打印；保留 GRP2/INT_EN/CPUCL LPM 写序列与校验。
- `hakios.exynos_keys.c`：删除全部 `say` 按键/分钟日志、`presses` 与按键名字段；保留 `gpa2-4` 电源键与 `GPA0` 音量/Bixby 的上拉、输入兜底、10 ms 轮询与 20 ms 去抖上报。

## 验证方法

- **重启**：可插 USB；电源菜单“重新启动”应真正复位、经 S-Boot 重新开机到系统，COM8 断开后重新枚举。
- **关机**：先拔掉 USB 线再点“关机”，约 1–2 秒内黑屏断电，COM8 消失；按电源键能重新开机。
- 插着 USB 线点“关机”时，VBUS/充电器会让 PMIC 保持供电，本实现按原厂逻辑会在 1 秒后软复位进入 S-Boot 充电界面/重启，不是卡住。
- 若仍异常，按 AGENTS.md 约定先征得同意再抓 COM8 日志（先等端口出现再计时）。
