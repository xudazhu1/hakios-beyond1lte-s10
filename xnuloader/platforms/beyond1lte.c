/*
 * The Exynos 9820 in the Galaxy S10 (SM-G973N, beyond1lte), under Project Silicium's UEFI.
 *
 * Facts and where they come from:
 *   - memory: Mu-Silicium Resources/DTBs/beyond1lte.dts (memory@ nodes) and TECHSTACK.md, Memory layout.
 *   - cores: cpu@0000-0005, cpu@0100-0101 in the same DTS: four Cortex-A55 (MPIDR 0x000-0x003),
 *     two Cortex-A75 (0x004-0x005) and two Exynos M4 (0x100-0x101).
 *   - GIC-400: interrupt-controller@10100000, reg 0x10101000/0x10102000.
 *   - timer: arch timer, clock-frequency 0x18CBA80 = 26 MHz.
 *   - framebuffer: S-Boot sets s3cfb.bootloaderfb=0xCA000000 and the panel is 1440x3040x32.
 *   - pstore: debug_snapshot/log_pstore 0xEB308000 + 0x8000 (two 16 KiB halves: dmesg then pmsg).
 *   - UFS: ufs@13D60000, PHY 0x13D50000, UniPro 0x13D70000.
 *
 * The payload is left at 0xF0000000 for the first bring-up: that is inside modem_if (0xF0000000 + 0xB900000), and the
 * CP is not started before XNU. Once the modem driver is brought up, give the platform a payload_home outside it and
 * the CP's and ABOX's ranges to keep_out, as starlte.c does.
 */
static const struct platform platform_beyond1lte = {
	.name = "beyond1lte", .io_base = 0x10000000, .io_size = 0x10000000,
	.gic_dist = 0x10101000, .gic_cpu = 0x10102000, .uart = 0,
	.cores = 8,
	.core_mpidr = (const uint32_t[]){ 0x000, 0x001, 0x002, 0x003, 0x004, 0x005, 0x100, 0x101 },
	.small_cores = 0x0f,
	.timer_hz = 26000000,
	.fb_base = 0xCA000000,
	/*
	 * The ALIVE GPIO block is at 0x15850000 in the phone's device tree (pinctrl@15850000); the volume-down pin is
	 * GPA0-4 on the S10, as it is on the S9. The loader reads it only when splash=1 (hold Volume Down for the log).
	 */
	.vol_down_reg = 0x15850000 + 0x020 + 0x04, .vol_down_bit = 4,
	/* debug_snapshot's log_pstore, split as starlte's: the dmesg record first, the pmsg half after it. */
	.ram_dump = 0xEB308000, .ram_dump_size = 0x4000,
	.ram_log = 0xEB30C000, .ram_log_size = 0x4000,
	/* The first bring-up comes back through UEFI's ResetSystem (recovery_pmu 0); a PMU SWRESET is added once the
	 * phone's INFORM/SWRESET words have been checked on this board. */
	.ufs_hc = 0x13D60000,
	.data_part = "USERDATA",
};
