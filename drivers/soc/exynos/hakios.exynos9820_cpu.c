#define HAKIOS_SOC_FIXED
/*
 * The Exynos 9820's CPU power-up, the part PSCI CPU_ON expects to be done first, and the chip's power off / restart.
 *
 * Samsung's kernel writes these before every CPU_ON (pmucal_lpm_init's core entries in
 * flexpmu_cal_cpu_exynos9820.h): the core's INT_EN bit in the PMU, and its bit in the
 * GRP2 interrupt bank.  S-Boot leaves them in a state where PSCI CPU_ON can accept the
 * call and then never release the core; the A55s then stay off and the machine hangs
 * once more than one processor is registered.  The S9's M3 driver does the equivalent
 * for the big cluster (hakios.exynos_m3.c); this is the 9820's per-core form.
 *
 *   GRP2_INTR_BID_ENABLE      0x15870000 + 0x0200, bit core     -> 0
 *   GRP2_INTR_BID_CLEAR       0x15870000 + 0x020C, bit core     -> 1 (then the same at +0x0208)
 *   CLUSTERn_CPUm_INT_EN      0x15860000 + the core's offset, [3] -> 0
 *
 * The offsets are the vendor header's: cores 0-3 at 0x1044/0x10c4/0x1144/0x11c4,
 * 4-5 at 0x1344/0x13c4, 6-7 at 0x1544/0x15c4.
 *
 * halt_all_cpus() calls hakios_exynos_halt_off() on the way to a halt or a restart. Samsung's exynos-reboot.c for
 * the 9820 (the #else of CONFIG_SOC_EXYNOS9810) restarts with the PMU's SWRESET +0x3A00, bit 1 written, after
 * RST_STAT +0x0404 = 0, and powers off by stopping the APM and clearing bit 8 of PS_HOLD_CONTROL +0x030C. The
 * phone's device tree (exynos9820.dts, exynos,reboot) gives that PMU as pmu_base = 0x15860000 = EXYNOS_PMU_PA.
 * INFORM2/3 (+0x808/+0x80C) are set to Samsung's "normal restart" words before SWRESET: S-Boot keeps them across
 * a software reset and reads INFORM3 0x12345670 as a normal boot (xnuloader/sboot/hw.h, sec_reboot.c).
 *
 * Boot-arg cpu9820_prep=0 turns the CPU_ON preparation off; cpu9820_lpm=0 skips the CPUCL/short-stop/Q-channel
 * writes and cpu9820_lpm_{mux,stop,drcg,qch}=0 skip their groups.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#define PMU_PA                  EXYNOS_PMU_PA
#define PMU_SIZE                0x4000          /* through SWRESET +0x3A00 */
#define GRP2_PA                 0x15870000UL
#define GRP2_SIZE               0x1000

#define GRP2_BID_ENABLE         0x0200u
#define GRP2_BID_CLEAR          0x020Cu
#define GRP2_BID_CLEAR_PEND     0x0208u
#define CORE_INT_EN_BIT         (1u << 3)

#define PMU_RST_STAT            0x0404u
#define PMU_INFORM2             0x0808u
#define PMU_INFORM3             0x080Cu
#define PMU_PS_HOLD_CONTROL     0x030Cu
#define PMU_PS_HOLD_EN          (1u << 8)
#define PMU_SWRESET             0x3A00u
#define PMU_SWRESET_TRIGGER     (1u << 1)
#define PMU_INFORM2_NORMAL      0x12345678u
#define PMU_INFORM3_NORMAL      0x12345670u

static const uint32_t core_int_en[8] = {
	0x1044, 0x10C4, 0x1144, 0x11C4,         /* A55 0-3 */
	0x1344, 0x13C4,                         /* A75 0-1 */
	0x1544, 0x15C4,                         /* M4 0-1 */
};

static vm_offset_t pmu, grp2;
static bool looked, lpm_done;
static uint32_t steps;

/*
 * The CPUCLx part of Samsung's pmucal_lpm_init (flexpmu_cal_system_exynos9820.h), read and written
 * only when it differs. S-Boot may leave these at their reset values; a core cannot be released with
 * CPUCL0's clock mux and short-stop still shut.
 */
static const struct {
	uint64_t pa;
	uint32_t mask, value;
	const char *name;
} lpm[] = {
	{ 0x1A240850, 0x1u,         0x1u,        "CMU_HCHGEN_CLKMUX" },
	{ 0x1A030850, 0x1u,         0x1u,        "CORE_HCHGEN_CLKMUX" },
	{ 0x1D020850, 0x7fu,        0x01u,       "CPUCL0_HCHGEN_CLKMUX" },
	{ 0x1D020840, 0x3fffffu,    0x3FF000u,   "CPUCL0_CLKDIV2PH" },
	{ 0x1D030840, 0x7fu,        0x01u,       "CPUCL1_HCHGEN_CLKMUX" },
	{ 0x1D030830, 0x3fffffu,    0x3FF181u,   "CPUCL1_CLKDIV2PH" },
	{ 0x1D120838, 0x3fffffu,    0x3FF181u,   "CPUCL2_CTRL_EXT_EVENT" },
	{ 0x1D020834, 0xffffffffu,  0x1u,        "CPUCL0_SHORTSTOP_DBG" },
	{ 0x1D030820, 0xffffffffu,  0xffffffffu, "CPUCL1_SHORTSTOP" },
	{ 0x1D020820, 0xffffffffu,  0xffffffffu, "CPUCL0_SHORTSTOP" },
	{ 0x1A030820, 0xffffffffu,  0x1u,        "CORE_SHORTSTOP" },
	{ 0x1D100104, 0xffffffffu,  0xffffffffu, "SYSREG_CPUCL2_DRCG" },
	{ 0x1D000104, 0xffffffffu,  0xffffffffu, "SYSREG_CPUCL0_DRCG" },
	{ 0x1A020104, 0xffffffffu,  0xffffffffu, "SYSREG_CORE_DRCG" },
	{ 0x1D020000 + 0x30B4, 0x7u, 0x6u,        "QCH_CPUCL0_SCLK" },
	{ 0x1A030000 + 0x30B4, 0x7u, 0x6u,        "QCH_PPC_CPUCL0_0" },
	{ 0x1A030000 + 0x30B8, 0x7u, 0x6u,        "QCH_PPC_CPUCL0_1" },
	{ 0x1A030000 + 0x30BC, 0x7u, 0x6u,        "QCH_PPC_CPUCL2_0" },
	{ 0x1A030000 + 0x30C0, 0x7u, 0x6u,        "QCH_PPC_CPUCL2_1" },
	{ 0x1A030000 + 0x30E0, 0x7u, 0x6u,        "QCH_PPMU_CPUCL0_0" },
	{ 0x1A030000 + 0x30E4, 0x7u, 0x6u,        "QCH_PPMU_CPUCL0_1" },
	{ 0x1A030000 + 0x30E8, 0x7u, 0x6u,        "QCH_PPMU_CPUCL2_0" },
	{ 0x1A030000 + 0x30EC, 0x7u, 0x6u,        "QCH_PPMU_CPUCL2_1" },
};

static void
cpu9820_lpm_init(void)
{
	if (lpm_done) {
		return;
	}
	lpm_done = true;
	{
		uint32_t mux = 1, stop = 1, drcg = 1, qch = 1;

		(void)PE_parse_boot_argn("cpu9820_lpm_mux", &mux, sizeof(mux));
		(void)PE_parse_boot_argn("cpu9820_lpm_stop", &stop, sizeof(stop));
		(void)PE_parse_boot_argn("cpu9820_lpm_drcg", &drcg, sizeof(drcg));
		(void)PE_parse_boot_argn("cpu9820_lpm_qch", &qch, sizeof(qch));
		for (unsigned i = 0; i < sizeof(lpm) / sizeof(lpm[0]); i++) {
			int on;

			if (strncmp(lpm[i].name, "QCH_", 4) == 0) {
				on = qch != 0;
			} else if (strncmp(lpm[i].name, "SYSREG_", 7) == 0) {
				on = drcg != 0;
			} else if (strnstr(lpm[i].name, "SHORTSTOP", 32) != NULL) {
				on = stop != 0;
			} else {
				on = mux != 0;
			}
			if (!on) {
				continue;
			}
			{
				vm_offset_t at = ml_io_map(lpm[i].pa & ~0xfffULL, 0x1000);

				if (at == 0) {
					continue;
				}
				at += lpm[i].pa & 0xfff;
				{
					uint32_t old = *(volatile uint32_t *)at;
					uint32_t want = (old & ~lpm[i].mask) | (lpm[i].value & lpm[i].mask);

					if (old != want) {
						*(volatile uint32_t *)at = want;
						__builtin_arm_dsb(0xF);
					}
				}
			}
		}
	}
}

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
}

static int
core_index(uint32_t mpidr)
{
	if ((mpidr & ~3u) == 0x000) {
		return (int)(mpidr & 3);
	}
	if ((mpidr & ~1u) == 0x004) {
		return 4 + (int)(mpidr & 1);
	}
	if ((mpidr & ~1u) == 0x100) {
		return 6 + (int)(mpidr & 1);
	}
	return -1;
}

/*
 * After PSCI CPU_ON: the core's INT_EN bit goes back. The prepare clears it so that the firmware releases the core;
 * the PMU's own power-down handshake for an idle core wants it enabled again (a core that enters WFI with it clear
 * leaves that handshake waiting, and the PMU ends the AP instead).
 */
void
hakios_psci_cpu_on_done(__unused int cpu, uint32_t mpidr)
{
	int core = core_index(mpidr);
	uint32_t before;

	if (steps == 0 || core < 0 || pmu == 0) {
		return;
	}
	before = rd(pmu, core_int_en[core]);
	wr(pmu, core_int_en[core], before | CORE_INT_EN_BIT);
	__builtin_arm_dsb(0xF);
}

/* the PMU registers through the driver's mapping, for the console: offsets below PMU_SIZE only */
uint32_t
hakios_pmu_read(uint32_t off)
{
	if (pmu == 0 || off >= PMU_SIZE) {
		return 0xffffffffu;
	}
	return rd(pmu, off);
}

int
hakios_psci_cpu_on_prepare(__unused int cpu, uint32_t mpidr)
{
	uint32_t bit, en, clear, pend, inten;

	if (!looked) {
		looked = true;
		steps = 1;
		(void)PE_parse_boot_argn("cpu9820_prep", &steps, sizeof(steps));
		pmu = ml_io_map(PMU_PA, PMU_SIZE);
		grp2 = ml_io_map(GRP2_PA, GRP2_SIZE);
		if (pmu == 0 || grp2 == 0) {
			steps = 0;
		}
	}
	if (steps == 0) {
		return 0;
	}
	{
		uint32_t lpm = 1;

		if (!(PE_parse_boot_argn("cpu9820_lpm", &lpm, sizeof(lpm)) && lpm == 0)) {
			cpu9820_lpm_init();
		}
	}
	int core = core_index(mpidr);

	if (core < 0) {
		return 0;               /* not one of the 9820's eight: leave it to the firmware */
	}
	bit = 1u << core;
	en = rd(grp2, GRP2_BID_ENABLE);
	clear = rd(grp2, GRP2_BID_CLEAR);
	pend = rd(grp2, GRP2_BID_CLEAR_PEND);
	inten = rd(pmu, core_int_en[core]);

	wr(grp2, GRP2_BID_ENABLE, en & ~bit);
	wr(grp2, GRP2_BID_CLEAR, clear | bit);
	wr(grp2, GRP2_BID_CLEAR_PEND, pend | bit);
	wr(pmu, core_int_en[core], inten & ~CORE_INT_EN_BIT);
	__builtin_arm_dsb(0xF);

	if ((rd(grp2, GRP2_BID_ENABLE) & bit) != 0 || (rd(pmu, core_int_en[core]) & CORE_INT_EN_BIT) != 0) {
		return -1;
	}
	return 0;
}

static void
pmu_swreset(void)
{
	say("gl972: pmu_swreset: write SWRESET 0x%x = 3\n", PMU_SWRESET);
	delay(50000);
	wr(pmu, PMU_SWRESET, 3u);       /* bit 0 | bit 1: the word the S10's uH writes to reset the SoC */
	__builtin_arm_dsb(0xF);
	say("gl972: pmu_swreset: SWRESET written\n");
}

/*
 * halt_all_cpus() / reboot_kernel() on the Galaxy S10: a halt releases PS_HOLD (the PMIC drops PWRHOLD), a restart
 * writes SWRESET. Both ask the APM to stop first, as Samsung's exynos_acpm_reboot() does. Should the phone still be
 * running a second after PS_HOLD went low (a charger feeds the system, or it did not take), it is restarted instead,
 * which is what Samsung's sec_power_off() does with a cable attached: S-Boot shows its charging screen. That also
 * keeps a failed halt from leaving the last frame on the panel. Never returns: the reset takes effect, or the CPU waits.
 *
 * RST_STAT (+0x404) is NOT touched: on this board reading PMU 0x400-0x43F at run time hangs (docs/BUG-EL2-EARLYMEM-SRESET.md).
 */
void
hakios_exynos_halt_off(boolean_t reboot)
{
	say("gl972: halt_off enter reboot=%d\n", reboot);
	if (pmu == 0) {
		pmu = ml_io_map(PMU_PA, PMU_SIZE);
		if (pmu == 0) {
			say("gl972: halt_off: PMU map failed\n");
			return;
		}
		say("gl972: halt_off: PMU mapped %#lx\n", (unsigned long)pmu);
	}
	{
		int error = hakios_acpm_stop();

		say("gl972: halt_off: acpm_stop -> %d\n", error);
	}
	if (!reboot) {
		uint32_t v = rd(pmu, PMU_PS_HOLD_CONTROL);

		say("gl972: halt_off: PS_HOLD_CONTROL %08x -> clear bit 8\n", v);
		wr(pmu, PMU_PS_HOLD_CONTROL, v & ~PMU_PS_HOLD_EN);
		__builtin_arm_dsb(0xF);
		say("gl972: halt_off: PS_HOLD low, wait 1 s\n");
		delay(1000 * 1000);
		say("gl972: halt_off: still running after 1 s, PS_HOLD %08x\n", rd(pmu, PMU_PS_HOLD_CONTROL));
	}
	pmu_swreset();
	say("gl972: halt_off: after SWRESET, wfi forever\n");
	for (;;) {
		__asm__ volatile ("wfi");
	}
}
