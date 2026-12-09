#define HAKIOS_SOC_FIXED
/*
 * The Exynos 9820's CPU power-up, the part PSCI CPU_ON expects to be done first.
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
 * 4-5 at 0x1344/0x13c4, 6-7 at 0x1544/0x15c4.  Nothing else of the PMU is touched.
 *
 * Boot-arg cpu9820_prep=0 turns it off (the first run without it hung with cpus=4);
 * cpu9820_prep=1 (the default) writes the three fields and logs the readback.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

#define PMU_PA                  EXYNOS_PMU_PA
#define PMU_SIZE                0x3000
#define GRP2_PA                 0x15870000UL
#define GRP2_SIZE               0x1000

#define GRP2_BID_ENABLE         0x0200u
#define GRP2_BID_CLEAR          0x020Cu
#define GRP2_BID_CLEAR_PEND     0x0208u
#define CORE_INT_EN_BIT         (1u << 3)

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
		say("cpu9820: the CPUCL0/1/2 fields of Samsung's pmucal_lpm_init (mux %u stop %u drcg %u qch %u)\n",
		    mux, stop, drcg, qch);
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
				say("cpu9820: %s skipped (a cpu9820_lpm_* is 0)\n", lpm[i].name);
				continue;
			}
			{
				vm_offset_t at = ml_io_map(lpm[i].pa & ~0xfffULL, 0x1000);

				if (at == 0) {
					say("cpu9820: %s at 0x%llx cannot be mapped\n", lpm[i].name, lpm[i].pa);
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
					say("cpu9820: %s 0x%08x -> 0x%08x%s\n", lpm[i].name, old, *(volatile uint32_t *)at,
					    old == want ? " (already)" : "");
				}
			}
		}
	}
	if (0) for (unsigned i = 0; i < sizeof(lpm) / sizeof(lpm[0]); i++) {
		vm_offset_t at = ml_io_map(lpm[i].pa & ~0xfffULL, 0x1000);

		if (at == 0) {
			say("cpu9820: %s at 0x%llx cannot be mapped\n", lpm[i].name, lpm[i].pa);
			continue;
		}
		at += lpm[i].pa & 0xfff;
		uint32_t old = *(volatile uint32_t *)at;
		uint32_t want = (old & ~lpm[i].mask) | (lpm[i].value & lpm[i].mask);

		if (old != want) {
			*(volatile uint32_t *)at = want;
			__builtin_arm_dsb(0xF);
		}
		say("cpu9820: %s 0x%08x -> 0x%08x%s\n", lpm[i].name, old, *(volatile uint32_t *)at,
		    old == want ? " (already)" : "");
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
hakios_psci_cpu_on_done(int cpu, uint32_t mpidr)
{
	int core = core_index(mpidr);
	uint32_t before, after;

	if (steps == 0 || core < 0 || pmu == 0) {
		return;
	}
	before = rd(pmu, core_int_en[core]);
	wr(pmu, core_int_en[core], before | CORE_INT_EN_BIT);
	__builtin_arm_dsb(0xF);
	after = rd(pmu, core_int_en[core]);
	say("cpu9820: cpu %d (MPIDR 0x%x): INT_EN %08x -> %08x (after CPU_ON)\n", cpu, mpidr, before, after);
}

/*
 * S-Boot's own log: the debug_snapshot/log_pstore region (0xEB308000, 32 KiB). The loader zeroes only its
 * first four bytes at start, so the text S-Boot wrote during the boot before this one -- why it reset the AP
 * among it -- is still there. Print the printable runs, and the first 64 bytes in hex, once.
 */
static void
dump_sboot_log(void)
{
	const uint64_t base = 0xEB308000ULL, bytes = 0x8000;
	vm_offset_t va = ml_io_map(base, bytes);
	char line[160];
	unsigned n = 0, printed = 0;

	if (va == 0) {
		say("sboot: cannot map %#llx\n", base);
		return;
	}
	say("sboot: %#llx, %u bytes, first 64: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
	    base, (unsigned)bytes,
	    *(volatile unsigned char *)(va + 0), *(volatile unsigned char *)(va + 1),
	    *(volatile unsigned char *)(va + 2), *(volatile unsigned char *)(va + 3),
	    *(volatile unsigned char *)(va + 4), *(volatile unsigned char *)(va + 5),
	    *(volatile unsigned char *)(va + 6), *(volatile unsigned char *)(va + 7),
	    *(volatile unsigned char *)(va + 8), *(volatile unsigned char *)(va + 9),
	    *(volatile unsigned char *)(va + 10), *(volatile unsigned char *)(va + 11),
	    *(volatile unsigned char *)(va + 12), *(volatile unsigned char *)(va + 13),
	    *(volatile unsigned char *)(va + 14), *(volatile unsigned char *)(va + 15));
	for (uint64_t i = 0; i < bytes && printed < 1500; i++) {
		unsigned char c = *(volatile unsigned char *)(va + i);

		if (c == '\n' || c == '\r' || (c >= 0x20 && c < 0x7f)) {
			if (n < sizeof(line) - 1) {
				line[n++] = (char)(c == '\n' || c == '\r' ? ' ' : c);
			}
		} else {
			if (n >= 8) {
				line[n] = 0;
				say("sboot: %s\n", line);
				printed++;
			}
			n = 0;
		}
		if (c == '\n' || c == '\r') {
			if (n >= 8) {
				line[n] = 0;
				say("sboot: %s\n", line);
				printed++;
			}
			n = 0;
		}
	}
	if (n >= 8 && printed < 1500) {
		line[n] = 0;
		say("sboot: %s\n", line);
		printed++;
	}
	say("sboot: done, %u lines\n", printed);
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
hakios_psci_cpu_on_prepare(int cpu, uint32_t mpidr)
{
	uint32_t bit, en, clear, pend, inten;

	if (!looked) {
		looked = true;
		steps = 1;
		(void)PE_parse_boot_argn("cpu9820_prep", &steps, sizeof(steps));
		pmu = ml_io_map(PMU_PA, PMU_SIZE);
		grp2 = ml_io_map(GRP2_PA, GRP2_SIZE);
		if (pmu == 0 || grp2 == 0) {
			say("cpu9820: cannot map the PMU (%#lx/%#lx); CPU_ON is left as it was\n", PMU_PA, GRP2_PA);
			steps = 0;
		} else {
			say("cpu9820: PMU at %#lx, GRP2 at %#lx, steps %u\n", pmu, grp2, steps);
			/*
			 * The PMU keeps why it reset: RST_STAT +0x404 (bit 29 a software reset, a bit per watchdog),
			 * INFORM2/3 +0x808/+0x80C (Samsung's own restart marker: a watchdog reset clears them) and
			 * WDT_DISABLE +0x408.
			 */
			say("cpu9820: the last reset: RST_STAT %08x INFORM2 %08x INFORM3 %08x WDT_DISABLE %08x\n",
			    rd(pmu, 0x404), rd(pmu, 0x808), rd(pmu, 0x80C), rd(pmu, 0x408));
			dump_sboot_log();
			/*
			 * Reset-marker test: the control word for this session. The loader writes 44414f4c ("LOAD") right
			 * before it resets the phone; if this 544f4f42 ("BOOT") is what the next boot reads, no loader/write
			 * from this image made the reset, which came from the firmware (EL3/ACPM/PMIC).
			 */
			wr(pmu, 0x80C, 0x544f4f42u);
			say("cpu9820: reset marker: INFORM3 now %08x ('BOOT' 544f4f42, 'LOAD' 44414f4c from the loader)\n",
			    rd(pmu, 0x80C));
			{
				vm_offset_t w0 = ml_io_map(0x10050000, 0x1000), w1 = ml_io_map(0x10060000, 0x1000);

				if (w0 != 0 && w1 != 0) {
					say("cpu9820: watchdog: wdt0 WTCON %08x WTDAT %08x WTCNT %08x; wdt1 WTCON %08x WTDAT %08x WTCNT %08x\n",
					    rd(w0, 0), rd(w0, 4), rd(w0, 8), rd(w1, 0), rd(w1, 4), rd(w1, 8));
				} else {
					say("cpu9820: watchdog: the blocks cannot be mapped\n");
				}
			}
		}
	}
	if (steps == 0) {
		return 0;
	}
	{
		uint32_t lpm = 1;

		if (PE_parse_boot_argn("cpu9820_lpm", &lpm, sizeof(lpm)) && lpm == 0) {
			static bool said;

			if (!said) {
				said = true;
				say("cpu9820: cpu9820_lpm=0: the CPUCL/short-stop/Q-channel writes are skipped\n");
			}
		} else {
			cpu9820_lpm_init();
		}
	}
	int core = core_index(mpidr);

	say("cpu9820: cpu %d (MPIDR 0x%x): prepare\n", cpu, mpidr);
	delay_for_interval(1000, NSEC_PER_MSEC);       /* let the USB console drain this line */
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

	uint32_t en2 = rd(grp2, GRP2_BID_ENABLE);
	uint32_t inten2 = rd(pmu, core_int_en[core]);

	say("cpu9820: cpu %d (MPIDR 0x%x): GRP2 %08x/%08x/%08x -> %08x/%08x/%08x; INT_EN %08x -> %08x\n",
	    cpu, mpidr, en, clear, pend, en2, rd(grp2, GRP2_BID_CLEAR), rd(grp2, GRP2_BID_CLEAR_PEND),
	    inten, inten2);
	if ((en2 & bit) != 0 || (inten2 & CORE_INT_EN_BIT) != 0) {
		say("cpu9820: cpu %d: the PMU did not take the three writes; not starting it\n", cpu);
		return -1;
	}
	return 0;
}
