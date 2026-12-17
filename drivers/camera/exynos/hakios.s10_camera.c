#define HAKIOS_SOC_FIXED
/*
 * Galaxy S10 (beyond1lte, Exynos 9820) Camera Bring-up Driver — Stage 2B-1
 * Rear Wide Main Camera: S5K2L4 (model_id 0x20c4, rev 0xa102) -> D-PHY -> CSIS0 -> WDMA -> 0xD8000000.
 *
 * All addresses verified from dt-exynos9820.dts, beyond1lte_kor_26.dts, cmucal-sfr.c,
 * flexpmu_cal_local_exynos9820.h, fimc-is-hw-csi-v5_2.h, phy-exynos-mipi.c, fimc-is-cis-2l4.c:
 *   S2MPB03 @ 0x56   hsi2c_42 (0x15D30000), I2C_CMGP1, usi_01_cmgp_i2c (0x15C22014)
 *   S2MPB02 @ 0x59   BUCK1 (0x0B/0x0C), BUCK2 (0x0D/0x0E), LDO10 (0x27), LDO14 (0x2B)
 *   I2C_CAM0         hsi2c_0 (0x10860000), usi_i2c_cam_0 (0x10821008), gpc0-0/1 func 2
 *   CIS_CLK0 (MCLK)  CMU_CMU (0x1A240000): MUX 0x1010, DIV 0x180C, GATE 0x2028, QCH 0x3008 (26 MHz), gpc1-4 func 2
 *   Reset            gpg2-6 (PERIC0 + 0x0C0, pin 6), high = running
 *   pd-isppre        PMU 0x15862500 (bit 0 on, status 0x2504 bit 0), need_smc = 0x17010204 (parent pd-dpu 0x15861E00)
 *   CMU_ISPPRE       0x17000000: BUS_USER 0x100, BUSP DIV 0x1804, QCHs 0x304C..0x3088; CMU_TOP BUS GATE 0x20A0
 *   D-PHY CSIS0      PMU iso 0x1586070C bit 0; SYSREG_ISPPRE 0x17020500 bit 0; regs 0x19160B00 (0x500), 0x05020002 DC
 *   CSIS0            0x17030000 (v5.2), WDMA0 VC0 0x170A0000, WDMA0 CMN 0x170A0400, COMMON_DMA 0x170E0000
 *   Frame buffer     0xD8000000 (4 MB low-4GB gap, WC mapped via hakios_physmap_wc)
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.physmap.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>

#include "hakios.s10_2l4_tables.h"

extern int hakios_s2mpb02_reg_get(uint8_t reg, uint8_t *val);
extern int hakios_s2mpb02_reg_put_bits(uint8_t reg, uint8_t mask, uint8_t val);

#define say hakios_say

/* S2MPB03 on CMGP hsi2c_42 (0x15D30000, I2C_CMGP1) */
#define PB03_ADDR               0x56
#define PB03_REG_ID             0x00
#define PB03_REG_STATUS         0x01
#define PB03_ON                 0x80u
#define PB03_VSEL               0x3Fu

/* S2MPB02 rails used by S5K2L4 */
#define PB02_BUCK1_CTRL1        0x0B
#define PB02_BUCK1_CTRL2        0x0C
#define PB02_BUCK2_CTRL1        0x0D
#define PB02_BUCK2_CTRL2        0x0E
#define PB02_BUCK_EN_MASK       0xC0u
#define PB02_BUCK_V1P3          0x90u
#define PB02_LDO10_CTRL         0x27
#define PB02_LDO14_CTRL         0x2B

/* GPIO banks */
#define GPG2_OFF                0x0C0u  /* PERIC0: reset pin 6 */
#define GPC0_OFF                0x060u  /* PERIC1: I2C_CAM0 pins 0, 1 */
#define GPC1_OFF                0x080u  /* PERIC1: MCLK0 pin 4 */
#define GPM6_OFF                0x0C0u  /* CMGP: hsi2c42 SCL pin 0, func 3 */
#define GPM7_OFF                0x0E0u  /* CMGP: hsi2c42 SDA pin 0, func 3 */
#define RESET_PIN               6u
#define MCLK_PIN                4u

/* CMU_CMU (0x1A240000) */
#define CIS0_MUX                0x1010u
#define CIS0_DIV                0x180Cu
#define CIS0_GATE               0x2028u
#define CIS0_QCH                0x3008u
#define ISPPRE_BUS_MUX          0x1094u
#define ISPPRE_BUS_DIV          0x1884u
#define ISPPRE_BUS_GATE         0x20A0u
#define GATE_MANUAL             (1u << 20)
#define GATE_ON                 (1u << 21)

/* PMU (0x15860000) & DTZPC SMC */
#define PMU_PA                  0x15860000UL
#define PMU_DPU_STATUS          0x1E04u
#define PMU_ISPPRE_CFG          0x2500u
#define PMU_ISPPRE_STATUS       0x2504u
#define PMU_DPHY_CSIS0_ISO      0x070Cu
#define DTZPC_SMC               0x82000410u
#define DTZPC_SAVE              0u
#define DTZPC_RESTORE           1u
#define DTZPC_ISPPRE            0x17010204u

/* ISPPRE subsystem PAs */
#define CMU_ISPPRE_PA           0x17000000UL
#define SYSREG_ISPPRE_PA        0x17020000UL
#define DPHY_BASE_PA            0x19160000UL
#define DPHY_CSIS0_OFF          0x0B00u
#define CSIS0_PA                0x17030000UL
#define WDMA0_PA                0x170A0000UL
#define COMMON_DMA_PA           0x170E0000UL

/* Low-4GB physical buffer for 32-bit WDMA (4 MB at 0xD8000000) */
#define CAM_BUF_PA              0xD8000000UL
#define CAM_BUF_SIZE            (4u * 1024u * 1024u)

/* S5K2L4 2016x1512 @ 30fps RAW10 (4-lane, 1352 Mbps, settle=67) */
#define S5K2L4_ADDR             0x10
#define CAM_W                   2016u
#define CAM_H                   1512u
#define CAM_LANES               4u
#define CAM_MIPI_MBPS           1352u
#define CAM_SETTLE              67u

struct pb03_rail {
	const char *name;
	uint8_t reg;
	uint8_t vsel;
};

static const struct pb03_rail s10_pb03_rails[] = {
	{ "LDO1 VDDD 1.05V",     0x03, 28 },
	{ "LDO2 VDDQ 1.10V",     0x04, 32 },
	{ "LDO3 VDDIO 1.80V",    0x05, 44 },
	{ "LDO4 VDDD_RET 1.025V",0x06, 26 },
	{ "LDO5 VDDA 2.40V",     0x07, 24 },
	{ "LDO6 VDDA 2.80V",     0x08, 40 },
	{ "LDO7 OIS_VM 2.80V",   0x09, 40 },
};

static struct hakios_hsi2c pb03_bus = {
	.name = "s10-s2mpb03",
	.regs_pa = 0x15D30000UL,
	.usi_mode_pa = 0x15C22014UL,
	.cmu_pa = EXYNOS_CMU_CMGP_PA, .cmu_size = 0x4000,
	.gates = { 0x201Cu, 0x2020u, 0x2040u }, .ngates = 3,
	.qch = 0x3020u, .div = 0x180Cu, .mux = 0x1008u,
	.pins_pa = 0,
	.ipclk_mhz = 200, .bus_hz = 100000,
};

static struct hakios_hsi2c cam0_bus = {
	.name = "s10-cam0",
	.regs_pa = 0x10860000UL,
	.usi_mode_pa = 0x10821008UL,
	.cmu_pa = EXYNOS_CMU_PERIC1_PA, .cmu_size = 0x4000,
	.gates = { 0x2008u, 0x2034u, 0x2038u }, .ngates = 3,
	.qch = 0x3014u, .div = 0x1800u, .mux = 0x0120u,
	.pins_pa = EXYNOS_GPIO_PERIC1_PA + GPC0_OFF,
	.pins_mask = 0xFFu, .pins_want = 0x22u,
	.ipclk_mhz = 200, .bus_hz = 400000,
};

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static inline void
upd(vm_offset_t base, uint32_t off, uint32_t shift, uint32_t width, uint32_t val)
{
	uint32_t mask = ((1u << width) - 1u) << shift;
	uint32_t cur = rd(base, off);
	wr(base, off, (cur & ~mask) | ((val << shift) & mask));
}

static uint64_t
exynos_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static void
pin_set(vm_offset_t bank, uint32_t pin, uint32_t func, uint32_t pud, int level)
{
	uint32_t con = rd(bank, 0x0);
	uint32_t p = rd(bank, 0x8);

	if (level >= 0) {
		uint32_t dat = rd(bank, 0x4);
		wr(bank, 0x4, level ? (dat | (1u << pin)) : (dat & ~(1u << pin)));
	}
	wr(bank, 0x8, (p & ~(3u << (2 * pin))) | ((pud & 3u) << (2 * pin)));
	wr(bank, 0x0, (con & ~(0xFu << (4 * pin))) | ((func & 0xFu) << (4 * pin)));
}

static int
pb03_get(uint8_t reg, uint8_t *val)
{
	uint32_t r = hakios_hsi2c_message(&pb03_bus, PB03_ADDR, false, &reg, 1, false);
	if (r != 0) {
		return -1;
	}
	r = hakios_hsi2c_message(&pb03_bus, PB03_ADDR, true, val, 1, true);
	return r == 0 ? 0 : -1;
}

static int
pb03_put_ldo(uint8_t idx, bool on)
{
	uint8_t reg = s10_pb03_rails[idx].reg;
	uint8_t want = (uint8_t)((on ? PB03_ON : 0u) | (s10_pb03_rails[idx].vsel & PB03_VSEL));
	uint8_t msg[2] = { reg, want };
	uint8_t back = 0;

	if (hakios_hsi2c_message(&pb03_bus, PB03_ADDR, false, msg, 2, true) != 0) {
		say("cam_s10: pb03 write reg %#x failed (err=%#x)\n", reg, pb03_bus.last_error);
		return -1;
	}
	if (pb03_get(reg, &back) != 0 || back != want) {
		say("cam_s10: pb03 verify reg %#x want %#x got %#x\n", reg, want, back);
		return -1;
	}
	delay(200);
	return 0;
}

static int
sensor_read8(uint16_t reg, uint8_t *val)
{
	uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, addr, 2, false) != 0) {
		return -1;
	}
	return hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, true, val, 1, true) == 0 ? 0 : -1;
}

static int
sensor_read16(uint16_t reg, uint16_t *val)
{
	uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	uint8_t buf[2] = { 0, 0 };
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, addr, 2, false) != 0) {
		return -1;
	}
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, true, buf, 2, true) != 0) {
		return -1;
	}
	*val = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
	return 0;
}

static int
sensor_write8(uint16_t reg, uint8_t val)
{
	uint8_t msg[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), val };
	return hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, msg, 3, true) == 0 ? 0 : -1;
}

static int
sensor_write16(uint16_t reg, uint16_t val)
{
	uint8_t msg[4] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), (uint8_t)(val >> 8), (uint8_t)(val & 0xFF) };
	return hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, msg, 4, true) == 0 ? 0 : -1;
}

static int
sensor_apply_table(const char *label, const struct s10_cis_op *ops, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (ops[i].size == 0xFFFF) {
			delay((uint32_t)ops[i].val * 1000u);
		} else if (ops[i].size == 1) {
			if (sensor_write8(ops[i].reg, (uint8_t)ops[i].val) != 0) {
				say("cam_s10: %s failed at [%zu] reg=%#x (err=%#x)\n", label, i, ops[i].reg, cam0_bus.last_error);
				return -1;
			}
		} else {
			if (sensor_write16(ops[i].reg, ops[i].val) != 0) {
				say("cam_s10: %s failed at [%zu] reg=%#x (err=%#x)\n", label, i, ops[i].reg, cam0_bus.last_error);
				return -1;
			}
		}
	}
	return 0;
}

/* Exynos 9820 D-PHY __set_phy_cfg_0502_0002_dphy (phy-exynos-mipi.c) for 4-lane DC combo @ 1352 Mbps */
static void
dphy_csis0_configure(vm_offset_t regs, uint32_t lanes, uint32_t speed_mbps, uint32_t settle)
{
	uint32_t settle_clk_sel = (speed_mbps >= 1500u) ? 0u : 1u;
	uint32_t skew_cal_en = (speed_mbps >= 1500u) ? 1u : 0u;
	uint32_t skew_delay_sel = 0u;
	int div_num = (int)(((3u - 1u) * speed_mbps) >> 2);
	int clk_div = 5 - ((div_num + 25) / 26);
	if (clk_div < 0) clk_div = 0;

	wr(regs, 0x0000, 0x00000001u); /* SC_GNR_CON0 */
	wr(regs, 0x0004, 0x00001450u); /* SC_GNR_CON1 */
	wr(regs, 0x0008, 0x00000004u); /* SC_ANA_CON0 */
	wr(regs, 0x000C, 0x00009000u); /* SC_ANA_CON1 */
	wr(regs, 0x0010, 0x00000005u); /* SC_ANA_CON2 */
	upd(regs, 0x0010, 8, 2, (uint32_t)clk_div);
	wr(regs, 0x0014, 0x00000600u); /* SC_ANA_CON3 */
	wr(regs, 0x0030, 0x00000301u); /* SC_TIME_CON0 */

	for (uint32_t i = 0; i < lanes; i++) {
		uint32_t off = 0x0100u + (i * 0x0100u);
		wr(regs, off + 0x00, 0x00000001u); /* SD_GNR_CON0 */
		wr(regs, off + 0x04, 0x00001450u); /* SD_GNR_CON1 */
		wr(regs, off + 0x08, 0x00000004u); /* SD_ANA_CON0 */
		wr(regs, off + 0x0C, 0x00009000u); /* SD_ANA_CON1 */
		wr(regs, off + 0x10, 0x00000005u); /* SD_ANA_CON2 */
		upd(regs, off + 0x10, 8, 2, skew_delay_sel);
		wr(regs, off + 0x14, 0x00000600u); /* SD_ANA_CON3 */
		if (i < 3u) {
			wr(regs, off + 0x24, 0x00000040u); /* SD_ANA_CON7 (DC combo lanes 0/1/2) */
		}
		upd(regs, off + 0x30, 0, 8, settle);          /* SD_TIME_CON0 settle */
		upd(regs, off + 0x30, 8, 1, settle_clk_sel);  /* SD_TIME_CON0 settle_clk_sel */
		wr(regs, off + 0x34, 0x00000003u);            /* SD_TIME_CON1 */
		upd(regs, off + 0x40, 0, 1, skew_cal_en);     /* SD_DESKEW_CON0 */
		wr(regs, off + 0x50, 0x0000081Au);            /* SD_DESKEW_CON4 */
	}
}

static void
stage2b_stream_test(vm_offset_t cmu_top)
{
	vm_offset_t pmu, cmu_isppre, sysreg_isppre, dphy, csis0, wdma0, cmn_dma;
	vm_offset_t buf_va;
	bool pd_mine = false, dphy_on = false, csis_on = false, sensor_streaming = false;
	uint32_t bus_gate_orig = 0;

	pmu = ml_io_map(PMU_PA, 0x4000);
	cmu_isppre = ml_io_map(CMU_ISPPRE_PA, 0x4000);
	sysreg_isppre = ml_io_map(SYSREG_ISPPRE_PA, 0x1000);
	dphy = ml_io_map(DPHY_BASE_PA, 0x2000);
	csis0 = ml_io_map(CSIS0_PA, 0x1000);
	wdma0 = ml_io_map(WDMA0_PA, 0x1000);
	cmn_dma = ml_io_map(COMMON_DMA_PA, 0x1000);
	if (!pmu || !cmu_isppre || !sysreg_isppre || !dphy || !csis0 || !wdma0 || !cmn_dma) {
		say("cam_s10: 2B io_map failed\n");
		return;
	}

	buf_va = hakios_physmap_wc(CAM_BUF_PA, CAM_BUF_SIZE);
	if (!buf_va) {
		say("cam_s10: 2B hakios_physmap_wc(%#lx) failed\n", CAM_BUF_PA);
		return;
	}
	memset((void *)buf_va, 0xA5, CAM_BUF_SIZE);

	/* 1. Power on pd-isppre (check parent pd-dpu first) */
	{
		uint32_t dpu_st = rd(pmu, PMU_DPU_STATUS);
		uint32_t isp_st = rd(pmu, PMU_ISPPRE_STATUS);
		say("cam_s10: 2B PMU DPU_STATUS=%#x ISPPRE_STATUS=%#x\n", dpu_st, isp_st);
		if (!(dpu_st & 1u)) {
			say("cam_s10: 2B pd-dpu is off, aborting\n");
			return;
		}
		if (!(isp_st & 1u)) {
			wr(pmu, PMU_ISPPRE_CFG, rd(pmu, PMU_ISPPRE_CFG) | 1u);
			for (int t = 0; t < 100; t++) {
				if (rd(pmu, PMU_ISPPRE_STATUS) & 1u) break;
				delay(100);
			}
			if (!(rd(pmu, PMU_ISPPRE_STATUS) & 1u)) {
				say("cam_s10: 2B pd-isppre power-on timeout (status=%#x)\n", rd(pmu, PMU_ISPPRE_STATUS));
				return;
			}
			pd_mine = true;
			uint64_t smc_r = exynos_smc(DTZPC_SMC, DTZPC_RESTORE, DTZPC_ISPPRE, 0);
			say("cam_s10: 2B pd-isppre ON, DTZPC restore SMC=%#llx\n", smc_r);
		}
	}

	/* 2. Enable CMU_TOP CLKCMU_ISPPRE_BUS gate and CMU_ISPPRE Q-channels */
	bus_gate_orig = rd(cmu_top, ISPPRE_BUS_GATE);
	wr(cmu_top, ISPPRE_BUS_GATE, (bus_gate_orig | GATE_MANUAL | GATE_ON) & ~(1u << 28));
	wr(cmu_isppre, 0x0100, rd(cmu_isppre, 0x0100) | (1u << 4)); /* MUX_CLKCMU_ISPPRE_BUS_USER = BUS */
	delay(50);
	{
		static const uint32_t qchs[] = { 0x304Cu, 0x3050u, 0x3054u, 0x3058u, 0x305Cu, 0x3064u, 0x3088u };
		for (size_t i = 0; i < sizeof(qchs) / sizeof(qchs[0]); i++) {
			wr(cmu_isppre, qchs[i], rd(cmu_isppre, qchs[i]) | 2u);
		}
	}

	/* Probe CSIS0 version to confirm bus access */
	say("cam_s10: 2B CSIS0_VERSION=%#x (CMU_ISPPRE BUS_USER=%#x BUSP_DIV=%#x)\n",
	    rd(csis0, 0x0000), rd(cmu_isppre, 0x0100), rd(cmu_isppre, 0x1804));

	/* 3. D-PHY un-isolate, reset release, configure for 4-lane 1352 Mbps */
	wr(pmu, PMU_DPHY_CSIS0_ISO, rd(pmu, PMU_DPHY_CSIS0_ISO) | 1u);
	wr(sysreg_isppre, 0x0500, rd(sysreg_isppre, 0x0500) & ~1u);
	delay(20);
	wr(sysreg_isppre, 0x0500, rd(sysreg_isppre, 0x0500) | 1u);
	delay(20);
	dphy_csis0_configure(dphy + DPHY_CSIS0_OFF, CAM_LANES, CAM_MIPI_MBPS, CAM_SETTLE);
	dphy_on = true;

	/* 4. Reset & configure CSIS0 (4-lane, VC0, RAW10 0x2B, dual pixel, 2016x1512) */
	wr(csis0, 0x0004, rd(csis0, 0x0004) | (1u << 1)); /* SW_RESET */
	for (int t = 0; t < 20; t++) {
		if (!(rd(csis0, 0x0004) & (1u << 1))) break;
		delay(10);
	}
	wr(csis0, 0x0014, 0xFFFFFFFFu); /* clear INT_SRC0 */
	wr(csis0, 0x001C, 0xFFFFFFFFu); /* clear INT_SRC1 */
	wr(csis0, 0x0010, 0x0FFFFFFFu); /* INT_MSK0 */
	wr(csis0, 0x0018, 0x0000FFFFu); /* INT_MSK1 */
	/* ISP_CONFIG_CH0: VC=0, DATAFORMAT=0x2B (RAW10 << 2), PIXEL_MODE=1 (dual << 12) */
	wr(csis0, 0x0040, (0x2Bu << 2) | (1u << 12));
	wr(csis0, 0x0044, (CAM_H << 16) | CAM_W);
	/* CMN_CTRL: LANE_NUMBER=3 ([9:8]), INTERLEAVE_MODE=2 ([11:10]) */
	upd(csis0, 0x0004, 8, 2, CAM_LANES - 1u);
	upd(csis0, 0x0004, 10, 2, 2u);
	/* Enable 4 data lanes ([4:1]=0xF) + clock lane (bit 0) */
	wr(csis0, 0x0704, (0xFu << 1) | 1u);

	/* 5. Configure COMMON_DMA & WDMA0 VC0 -> CAM_BUF_PA */
	wr(cmn_dma, 0x0000, (1u << 2) | 2u);            /* COMMON_DMA_ARB_PRI */
	wr(cmn_dma, 0x0008, 1u << 1);                   /* COMMON_DMA_CTRL: IP_PROCESSING */
	wr(cmn_dma, 0x000C, (0x140u << 16) | 0x140u);   /* COMMON_DMA_SRAM_SPLIT */
	wr(cmn_dma, 0x0010, 0u);                        /* COMMON_DMA_MATRIX = 0 */

	wr(wdma0, 0x0400, 0u);                          /* DMA_DATA_CTRL: OTF */
	wr(wdma0, 0x041C, 0u);                          /* OTF_FORMAT: RAW10 */
	wr(wdma0, 0x0408, 0xFFFFFFFFu);                 /* clear DMA_INT_SRC */
	wr(wdma0, 0x0404, 0x00F11F00u);                 /* DMA_INT_MASK */

	wr(wdma0, 0x0004, 0u);                          /* DMA0_FMT: RAW10 legacy 2D */
	wr(wdma0, 0x00A4, CAM_W);                       /* DMA0_RESOL (v5.2 offset 0xA4) */
	for (uint32_t i = 0; i < 32u; i++) {
		wr(wdma0, 0x0010u + i * 4u, (uint32_t)CAM_BUF_PA);
	}
	wr(wdma0, 0x0000, 1u);                          /* DMA0_CTRL: ENABLE */

	/* 6. Enable CSIS0 link */
	upd(csis0, 0x0004, 16, 4, 0xFu);                /* UPDATE_SHADOW */
	upd(csis0, 0x0004, 21, 1, 0u);                  /* PHY_SEL = D-PHY */
	upd(csis0, 0x0004, 20, 1, 0u);                  /* QCHANNEL_EN = 0 */
	upd(csis0, 0x0004, 0, 1, 1u);                   /* CSI_EN = 1 */
	csis_on = true;

	/* 7. Program S5K2L4 Global + 2016x1512@30fps and start streaming */
	say("cam_s10: 2B writing S5K2L4 Global (%zu ops) + 2016x1512@30fps (%zu ops)...\n",
	    sizeof(sensor_2l4_setfile_A_Global) / sizeof(sensor_2l4_setfile_A_Global[0]),
	    sizeof(sensor_2l4_setfile_A_2016x1512_30fps) / sizeof(sensor_2l4_setfile_A_2016x1512_30fps[0]));
	if (sensor_apply_table("Global", sensor_2l4_setfile_A_Global,
	    sizeof(sensor_2l4_setfile_A_Global) / sizeof(sensor_2l4_setfile_A_Global[0])) != 0) {
		goto cleanup;
	}
	if (sensor_apply_table("2016x1512", sensor_2l4_setfile_A_2016x1512_30fps,
	    sizeof(sensor_2l4_setfile_A_2016x1512_30fps) / sizeof(sensor_2l4_setfile_A_2016x1512_30fps[0])) != 0) {
		goto cleanup;
	}

	/* Stream ON (fimc-is-cis-2l4.c) */
	(void)sensor_write8(0x0104, 0x01);
	(void)sensor_write16(0x0100, 0x0103);
	(void)sensor_write8(0x0104, 0x00);
	sensor_streaming = true;

	/* 8. Poll 350 ms for frames */
	for (int k = 0; k < 7; k++) {
		uint8_t fcnt = 0xFF;
		delay(50000);
		(void)sensor_read8(0x0005, &fcnt);
		say("cam_s10: 2B t=%dms sens_fcnt=%#x csis_fcnt=%u int0=%#x int1=%#x phy=%#x wdma_int=%#x wdma_err=%#x\n",
		    (k + 1) * 50, fcnt, rd(csis0, 0x0100), rd(csis0, 0x0014), rd(csis0, 0x001C),
		    rd(csis0, 0x0700), rd(wdma0, 0x0408), rd(wdma0, 0x0418));
	}

	/* Inspect buffer for non-0xA5 pixel bytes */
	{
		const volatile uint8_t *p = (const volatile uint8_t *)buf_va;
		uint32_t non_a5 = 0;
		for (uint32_t i = 0; i < 65536u; i++) {
			if (p[i] != 0xA5u) non_a5++;
		}
		say("cam_s10: 2B buf[0..15]=%02x %02x %02x %02x %02x %02x %02x %02x | non_0xA5 in first 64KB=%u\n",
		    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], non_a5);
	}

cleanup:
	if (sensor_streaming) {
		(void)sensor_write8(0x0104, 0x01);
		(void)sensor_write16(0x0100, 0x0000);
		(void)sensor_write8(0x0104, 0x00);
		delay(40000);
	}
	if (csis_on) {
		wr(wdma0, 0x0000, 0u);
		wr(csis0, 0x0704, 0u);
		upd(csis0, 0x0004, 0, 1, 0u);
		upd(csis0, 0x0004, 20, 1, 1u);
	}
	if (dphy_on) {
		wr(sysreg_isppre, 0x0500, rd(sysreg_isppre, 0x0500) & ~1u);
		wr(pmu, PMU_DPHY_CSIS0_ISO, rd(pmu, PMU_DPHY_CSIS0_ISO) & ~1u);
	}
	wr(cmu_top, ISPPRE_BUS_GATE, bus_gate_orig);
	if (pd_mine) {
		(void)exynos_smc(DTZPC_SMC, DTZPC_SAVE, DTZPC_ISPPRE, 0);
		wr(pmu, PMU_ISPPRE_CFG, rd(pmu, PMU_ISPPRE_CFG) & ~1u);
		for (int t = 0; t < 100; t++) {
			if (!(rd(pmu, PMU_ISPPRE_STATUS) & 1u)) break;
			delay(100);
		}
		say("cam_s10: 2B pd-isppre OFF (status=%#x)\n", rd(pmu, PMU_ISPPRE_STATUS));
	}
}

void
hakios_s10_camera_probe(void)
{
	uint32_t enable = 1;
	vm_offset_t peric0, peric1, cmgp_gpio, cmu_top, cmu_apm;
	uint8_t pb02_b1 = 0, pb02_b2 = 0, pb02_l10 = 0, pb02_l14 = 0;
	uint8_t pb03_id = 0, pb03_st = 0;
	uint8_t pb03_orig[7] = { 0 };
	bool pb02_b1_mine = false, pb02_b2_mine = false, pb02_l10_mine = false, pb02_l14_mine = false;
	bool pb03_mine[7] = { false };
	uint32_t mux_orig = 0, div_orig = 0, gate_orig = 0, qch_orig = 0;
	bool clk_on = false;
	uint16_t model_id = 0, rev_id = 0;

	if (pe_arm_get_soc_base_phys() != EXYNOS_SOC_BASE_PA) {
		return;
	}
	(void)PE_parse_boot_argn("cam_s10", &enable, sizeof(enable));
	if (enable == 0) {
		return;
	}
	say("cam_s10: stage 2B-1 starting (S5K2L4 rear wide + CSIS0/D-PHY/WDMA)\n");

	peric0 = ml_io_map(EXYNOS_GPIO_PERIC0_PA, 0x1000);
	peric1 = ml_io_map(EXYNOS_GPIO_PERIC1_PA, 0x1000);
	cmgp_gpio = ml_io_map(EXYNOS_GPIO_CMGP_PA, 0x1000);
	cmu_top = ml_io_map(EXYNOS_CMU_TOP_PA, 0x4000);
	cmu_apm = ml_io_map(EXYNOS_CMU_APM_PA, 0x4000);
	if (!peric0 || !peric1 || !cmgp_gpio || !cmu_top || !cmu_apm) {
		say("cam_s10: io_map failed\n");
		return;
	}

	{
		uint32_t g = rd(cmu_apm, EXYNOS_CMGP_APM_BUS_GATE);
		if (!(g & GATE_ON)) {
			wr(cmu_apm, EXYNOS_CMGP_APM_BUS_GATE, (g | GATE_MANUAL | GATE_ON) & ~(1u << 28));
		}
	}

	{
		uint8_t pb02_b1v = 0, pb02_b2v = 0;
		if (hakios_s2mpb02_reg_get(PB02_BUCK1_CTRL1, &pb02_b1) == 0 &&
		    hakios_s2mpb02_reg_get(PB02_BUCK1_CTRL2, &pb02_b1v) == 0 &&
		    hakios_s2mpb02_reg_get(PB02_BUCK2_CTRL1, &pb02_b2) == 0 &&
		    hakios_s2mpb02_reg_get(PB02_BUCK2_CTRL2, &pb02_b2v) == 0 &&
		    hakios_s2mpb02_reg_get(PB02_LDO10_CTRL, &pb02_l10) == 0 &&
		    hakios_s2mpb02_reg_get(PB02_LDO14_CTRL, &pb02_l14) == 0) {
			say("cam_s10: pb02 found: B1=%#x(v=%#x) B2=%#x(v=%#x) LDO10=%#x LDO14=%#x\n",
			    pb02_b1, pb02_b1v, pb02_b2, pb02_b2v, pb02_l10, pb02_l14);
		} else {
			say("cam_s10: pb02 read failed\n");
			return;
		}
	}

	if (!hakios_hsi2c_map(&pb03_bus, say)) {
		say("cam_s10: pb03 hsi2c_map failed\n");
		return;
	}
	pin_set(cmgp_gpio + GPM6_OFF, 0, 3, 0, -1);
	pin_set(cmgp_gpio + GPM7_OFF, 0, 3, 0, -1);
	hakios_hsi2c_power(&pb03_bus);
	hakios_hsi2c_reset(&pb03_bus);

	if (pb03_get(PB03_REG_ID, &pb03_id) != 0 || pb03_get(PB03_REG_STATUS, &pb03_st) != 0) {
		say("cam_s10: S2MPB03 @ 0x56 no answer (err=%#x)\n", pb03_bus.last_error);
		return;
	}
	for (uint8_t i = 0; i < 7; i++) {
		(void)pb03_get(s10_pb03_rails[i].reg, &pb03_orig[i]);
	}
	say("cam_s10: S2MPB03 ID=%#x STATUS=%#x LDO1..7=%02x %02x %02x %02x %02x %02x %02x\n",
	    pb03_id, pb03_st, pb03_orig[0], pb03_orig[1], pb03_orig[2], pb03_orig[3],
	    pb03_orig[4], pb03_orig[5], pb03_orig[6]);

	if (!hakios_hsi2c_map(&cam0_bus, say)) {
		say("cam_s10: cam0 hsi2c_map failed\n");
		return;
	}

	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);

	mux_orig = rd(cmu_top, CIS0_MUX);
	div_orig = rd(cmu_top, CIS0_DIV);
	gate_orig = rd(cmu_top, CIS0_GATE);
	qch_orig = rd(cmu_top, CIS0_QCH);
	wr(cmu_top, CIS0_QCH, (qch_orig & ~1u) | 2u);
	wr(cmu_top, CIS0_MUX, mux_orig & ~1u);
	wr(cmu_top, CIS0_DIV, div_orig & ~0x1Fu);
	wr(cmu_top, CIS0_GATE, (gate_orig | GATE_MANUAL | GATE_ON) & ~(1u << 28));
	clk_on = true;

	if ((pb02_b1 & PB02_BUCK_EN_MASK) != PB02_BUCK_EN_MASK) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL2, 0xFF, PB02_BUCK_V1P3);
		if (hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL1, PB02_BUCK_EN_MASK, PB02_BUCK_EN_MASK) != 0) {
			goto power_down;
		}
		pb02_b1_mine = true;
		delay(500);
	}
	if ((pb02_b2 & PB02_BUCK_EN_MASK) != PB02_BUCK_EN_MASK) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL2, 0xFF, PB02_BUCK_V1P3);
		if (hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL1, PB02_BUCK_EN_MASK, PB02_BUCK_EN_MASK) != 0) {
			goto power_down;
		}
		pb02_b2_mine = true;
		delay(500);
	}
	{
		static const uint8_t order[] = { 3, 5, 4, 0, 2, 1 };
		for (size_t k = 0; k < sizeof(order); k++) {
			uint8_t idx = order[k];
			if (!(pb03_orig[idx] & PB03_ON)) {
				if (pb03_put_ldo(idx, true) != 0) {
					goto power_down;
				}
				pb03_mine[idx] = true;
			}
		}
	}
	if (!(pb02_l14 & 0x80)) {
		if (hakios_s2mpb02_reg_put_bits(PB02_LDO14_CTRL, 0xFF, 0x80 | 108) != 0) {
			goto power_down;
		}
		pb02_l14_mine = true;
		delay(200);
	}
	if (!(pb02_l10 & 0x80)) {
		if (hakios_s2mpb02_reg_put_bits(PB02_LDO10_CTRL, 0xFF, 0x80 | 48) != 0) {
			goto power_down;
		}
		pb02_l10_mine = true;
		delay(200);
	}
	if (!(pb03_orig[6] & PB03_ON)) {
		if (pb03_put_ldo(6, true) != 0) {
			goto power_down;
		}
		pb03_mine[6] = true;
	}
	delay(1000);

	hakios_hsi2c_power(&cam0_bus);
	pin_set(peric1 + GPC0_OFF, 0, 2, 3, -1);
	pin_set(peric1 + GPC0_OFF, 1, 2, 3, -1);
	hakios_hsi2c_reset(&cam0_bus);
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 2, 0, -1);
	delay(2000);

	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 1);
	delay(10000);

	if (sensor_read16(0x0000, &model_id) == 0 && sensor_read16(0x0002, &rev_id) == 0) {
		say("cam_s10: S5K2L4 @ 0x10 FOUND! model_id=0x%04x rev=0x%04x\n", model_id, rev_id);
		stage2b_stream_test(cmu_top);
	} else {
		say("cam_s10: S5K2L4 @ 0x10 read failed (err=%#x)\n", cam0_bus.last_error);
	}

power_down:
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);
	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	delay(1000);
	if (pb03_mine[6]) (void)pb03_put_ldo(6, false);
	if (pb02_l10_mine) (void)hakios_s2mpb02_reg_put_bits(PB02_LDO10_CTRL, 0x80, 0x00);
	if (pb02_l14_mine) (void)hakios_s2mpb02_reg_put_bits(PB02_LDO14_CTRL, 0x80, 0x00);
	{
		static const uint8_t rev_order[] = { 1, 0, 5, 4, 3, 2 };
		for (size_t k = 0; k < sizeof(rev_order); k++) {
			uint8_t idx = rev_order[k];
			if (pb03_mine[idx]) (void)pb03_put_ldo(idx, false);
		}
	}
	if (pb02_b2_mine) (void)hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL1, PB02_BUCK_EN_MASK, pb02_b2 & PB02_BUCK_EN_MASK);
	if (pb02_b1_mine) (void)hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL1, PB02_BUCK_EN_MASK, pb02_b1 & PB02_BUCK_EN_MASK);
	if (clk_on) {
		wr(cmu_top, CIS0_GATE, gate_orig);
		wr(cmu_top, CIS0_DIV, div_orig);
		wr(cmu_top, CIS0_MUX, mux_orig);
		wr(cmu_top, CIS0_QCH, qch_orig);
	}
	say("cam_s10: stage 2B-1 done (all rails safely powered down)\n");
}
