#define HAKIOS_SOC_FIXED
/*
 * Galaxy S10 (beyond1lte, Exynos 9820) Camera Bring-up Driver — Stage 2A (S5K2L4 rear wide probe).
 *
 * Hardware facts (from beyond1lte_kor_26.dts, dt-exynos9820.dts, cmucal-sfr.c):
 *   S2MPB03 @ 0x56   hsi2c_42 (0x15D30000), I2C_CMGP1, usi_01_cmgp_i2c (0x15C22014),
 *                    CMU_CMGP (0x15C00000): gates IPCLK 0x201C, PCLK 0x2020, RSTNSYNC 0x2040,
 *                    QCH 0x3020, DIV 0x180C, MUX 0x1008; pins gpm6-0 (0x0C0) & gpm7-0 (0x0E0), func 3.
 *                    LDO1 1.05V (28), LDO2 1.10V (32), LDO3 1.80V (44), LDO4 1.025V (26),
 *                    LDO5 2.40V (24), LDO6 2.80V (40), LDO7 2.80V OIS (40).
 *   S2MPB02 @ 0x59   shared via hakios_s2mpb02_reg_get/put_bits():
 *                    BUCK1 (0x16, 1.3V feed for S2MPB03), LDO10 (0x27, OIS 1.8V), LDO14 (0x2B, VDDAF 3.3V).
 *   I2C_CAM0         hsi2c_0 (0x10860000), usi_i2c_cam_0 (0x10821008),
 *                    CMU_PERIC1 (0x10800000): gates RSTNSYNC 0x2008, IPCLK 0x2034, PCLK 0x2038,
 *                    QCH 0x3014, DIV 0x1800, MUX 0x0120; pins gpc0-0/1 (PERIC1 + 0x060), func 2.
 *   CIS_CLK0 (MCLK)  CMU_CMU (0x1A240000): MUX 0x1010, DIV 0x180C, GATE 0x2028, QCH 0x3008 (26 MHz);
 *                    pin gpc1-4 (PERIC1 + 0x080), func 2.
 *   Reset            gpg2-6 (PERIC0 + 0x0C0, pin 6), high = running.
 *   Sensor           S5K2L4 at 7-bit 0x10 (16-bit reg addr: 0x0000 model ID, 0x0002 revision).
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>

extern int hakios_s2mpb02_reg_get(uint8_t reg, uint8_t *val);
extern int hakios_s2mpb02_reg_put_bits(uint8_t reg, uint8_t mask, uint8_t val);

#define say hakios_say

/* S2MPB03 on CMGP hsi2c_42 (0x15D30000, I2C_CMGP1) */
#define PB03_ADDR               0x56
#define PB03_REG_ID             0x00
#define PB03_REG_STATUS         0x01
#define PB03_REG_CTRL           0x02
#define PB03_REG_SLEW1          0x0A
#define PB03_REG_SLEW2          0x0B
#define PB03_ON                 0x80u
#define PB03_VSEL               0x3Fu

/* S2MPB02 rails used by S5K2L4 (from s2mpb02-regulator.h) */
#define PB02_BUCK1_CTRL1        0x0B    /* S2MPB02_REG_B1CTRL1: [7:6] enable_mask=0xC0 (1.3V feed for S2MPB03) */
#define PB02_BUCK1_CTRL2        0x0C    /* S2MPB02_REG_B1CTRL2: vsel (400mV + 6.25mV*n -> 0x90 = 1.30V) */
#define PB02_BUCK2_CTRL1        0x0D    /* S2MPB02_REG_B2CTRL1: [7:6] enable_mask=0xC0 (VDD_EXT_1P3_PB02) */
#define PB02_BUCK2_CTRL2        0x0E    /* S2MPB02_REG_B2CTRL2: vsel (0x90 = 1.30V) */
#define PB02_BUCK_EN_MASK       0xC0u
#define PB02_BUCK_V1P3          0x90u
#define PB02_LDO10_CTRL         0x27    /* VDDD_1.8V_OIS: bit 7 enable, [6:0] vsel (600 + 25*n -> 48 = 1.8V) */
#define PB02_LDO14_CTRL         0x2B    /* VDDAF_COMMON_CAM: 3.3V -> 108 (0x6C) */

/* GPIO banks */
#define GPG2_OFF                0x0C0u  /* PERIC0: reset pin 6 */
#define GPC0_OFF                0x060u  /* PERIC1: I2C_CAM0 pins 0, 1 */
#define GPC1_OFF                0x080u  /* PERIC1: MCLK0 pin 4 */
#define GPM6_OFF                0x0C0u  /* CMGP: hsi2c42 SCL pin 0, func 3 */
#define GPM7_OFF                0x0E0u  /* CMGP: hsi2c42 SDA pin 0, func 3 */
#define RESET_PIN               6u
#define MCLK_PIN                4u

/* CMU_CMU CIS_CLK0 */
#define CIS0_MUX                0x1010u
#define CIS0_DIV                0x180Cu
#define CIS0_GATE               0x2028u
#define CIS0_QCH                0x3008u
#define GATE_MANUAL             (1u << 20)
#define GATE_ON                 (1u << 21)

/* S5K2L4 */
#define S5K2L4_ADDR             0x10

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

static void
pin_set(vm_offset_t bank, uint32_t pin, uint32_t func, uint32_t pud, int level)
{
	uint32_t shift = pin * 4u, pshift = pin * 2u;
	uint32_t v;

	if (level >= 0) {
		v = rd(bank, 4);
		if (level) {
			v |= (1u << pin);
		} else {
			v &= ~(1u << pin);
		}
		wr(bank, 4, v);
	}
	v = (rd(bank, 8) & ~(3u << pshift)) | ((pud & 3u) << pshift);
	wr(bank, 8, v);
	v = (rd(bank, 0) & ~(0xFu << shift)) | ((func & 0xFu) << shift);
	wr(bank, 0, v);
}

static int
pb03_get(uint8_t reg, uint8_t *val)
{
	return hakios_hsi2c_read_reg(&pb03_bus, PB03_ADDR, reg, val, 1) == 0 ? 0 : -1;
}

static int
pb03_put_ldo(uint8_t idx, bool on)
{
	const struct pb03_rail *r = &s10_pb03_rails[idx];
	uint8_t msg[2], back = 0;

	msg[0] = r->reg;
	msg[1] = (uint8_t)((on ? PB03_ON : 0u) | (r->vsel & PB03_VSEL));
	if (hakios_hsi2c_message(&pb03_bus, PB03_ADDR, false, msg, 2, true) != 0) {
		say("cam_s10: pb03 %s write failed (err=%#x)\n", r->name, pb03_bus.last_error);
		return -1;
	}
	if (pb03_get(r->reg, &back) != 0 || back != msg[1]) {
		say("cam_s10: pb03 %s verify failed (want %#x got %#x)\n", r->name, msg[1], back);
		return -1;
	}
	delay(200);
	return 0;
}

static int
sensor_read16(uint16_t reg, uint16_t *out)
{
	uint8_t a[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	uint8_t d[2] = { 0, 0 };

	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, a, 2, false) != 0) {
		return -1;
	}
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, true, d, 2, true) != 0) {
		return -1;
	}
	*out = (uint16_t)((d[0] << 8) | d[1]);
	return 0;
}

void hakios_s10_camera_probe(void);

void
hakios_s10_camera_probe(void)
{
	uint32_t enable = 1;
	vm_offset_t peric0 = 0, peric1 = 0, cmgp_gpio = 0, cmu_top = 0, cmu_apm = 0;
	uint8_t pb02_b1 = 0, pb02_b2 = 0, pb02_l10 = 0, pb02_l14 = 0;
	uint8_t pb03_id = 0, pb03_st = 0, pb03_orig[7] = { 0 };
	bool pb03_mine[7] = { false };
	bool pb02_b1_mine = false, pb02_b2_mine = false, pb02_l10_mine = false, pb02_l14_mine = false;
	uint32_t mux_orig = 0, div_orig = 0, gate_orig = 0, qch_orig = 0;
	bool clk_on = false;
	uint16_t model_id = 0, rev_id = 0;

	(void)PE_parse_boot_argn("cam_s10", &enable, sizeof(enable));
	if (enable == 0) {
		return;
	}
	say("cam_s10: stage 2A probe starting (S5K2L4 rear wide)\n");

	peric0 = ml_io_map(EXYNOS_GPIO_PERIC0_PA, 0x1000);
	peric1 = ml_io_map(EXYNOS_GPIO_PERIC1_PA, 0x1000);
	cmgp_gpio = ml_io_map(EXYNOS_GPIO_CMGP_PA, 0x1000);
	cmu_top = ml_io_map(EXYNOS_CMU_TOP_PA, 0x4000);
	cmu_apm = ml_io_map(EXYNOS_CMU_APM_PA, 0x4000);
	if (!peric0 || !peric1 || !cmgp_gpio || !cmu_top || !cmu_apm) {
		say("cam_s10: io_map failed\n");
		return;
	}

	/* Ensure CMGP bus clock gate in CMU_APM is on */
	{
		uint32_t g = rd(cmu_apm, EXYNOS_CMGP_APM_BUS_GATE);
		if (!(g & GATE_ON)) {
			wr(cmu_apm, EXYNOS_CMGP_APM_BUS_GATE, (g | GATE_MANUAL | GATE_ON) & ~(1u << 28));
		}
	}

	/* Check S2MPB02 BUCK1 / BUCK2 / LDO10 / LDO14 */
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

	/* Map S2MPB03 I2C bus (hsi2c_42, gpm6-0 & gpm7-0 func 3) */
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

	/* Map I2C_CAM0 bus */
	if (!hakios_hsi2c_map(&cam0_bus, say)) {
		say("cam_s10: cam0 hsi2c_map failed\n");
		return;
	}

	/* Hold sensor reset low */
	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	/* Hold MCLK pin output low until rails are up */
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);

	/* Enable CIS_CLK0 (26 MHz OSCCLK) in CMU_CMU */
	mux_orig = rd(cmu_top, CIS0_MUX);
	div_orig = rd(cmu_top, CIS0_DIV);
	gate_orig = rd(cmu_top, CIS0_GATE);
	qch_orig = rd(cmu_top, CIS0_QCH);
	wr(cmu_top, CIS0_QCH, (qch_orig & ~1u) | 2u);
	wr(cmu_top, CIS0_MUX, mux_orig & ~1u);
	wr(cmu_top, CIS0_DIV, div_orig & ~0x1Fu);
	wr(cmu_top, CIS0_GATE, (gate_orig | GATE_MANUAL | GATE_ON) & ~(1u << 28));
	clk_on = true;

	/* Power-up sequence for S5K2L4 */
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
		static const uint8_t order[] = { 3, 5, 4, 0, 2, 1 }; /* LDO4, LDO6, LDO5, LDO1, LDO3, LDO2 */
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

	/* Enable I2C_CAM0 bus (with internal pull-ups on gpc0-0/1) and MCLK0 pin */
	hakios_hsi2c_power(&cam0_bus);
	pin_set(peric1 + GPC0_OFF, 0, 2, 3, -1);
	pin_set(peric1 + GPC0_OFF, 1, 2, 3, -1);
	hakios_hsi2c_reset(&cam0_bus);
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 2, 0, -1);
	delay(2000);

	/* Release reset and wait 10 ms */
	say("cam_s10: rails & MCLK0 up, releasing reset (gpg2-6) and probing S5K2L4 @ 0x10\n");
	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 1);
	delay(10000);

	/* Read S5K2L4 Model ID (0x0000) & Revision (0x0002) */
	if (sensor_read16(0x0000, &model_id) == 0 && sensor_read16(0x0002, &rev_id) == 0) {
		say("cam_s10: S5K2L4 @ 0x10 FOUND! model_id=0x%04x rev=0x%04x\n", model_id, rev_id);
	} else {
		static const uint8_t probe_addrs[] = { 0x10, 0x2d, 0x3c, 0x50, 0x58, 0x5a };
		say("cam_s10: S5K2L4 @ 0x10 read failed (err=%#x), scanning cam0...\n", cam0_bus.last_error);
		for (size_t i = 0; i < sizeof(probe_addrs); i++) {
			uint8_t dummy = 0;
			uint32_t r = hakios_hsi2c_message(&cam0_bus, probe_addrs[i], true, &dummy, 1, true);
			if (r == 0) {
				say("cam_s10: cam0 ACK at 0x%02x (val=%#x)\n", probe_addrs[i], dummy);
			}
		}
	}

power_down:
	/* Safe reverse power-down */
	pin_set(peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);
	pin_set(peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	delay(1000);
	if (pb03_mine[6]) {
		(void)pb03_put_ldo(6, false);
	}
	if (pb02_l10_mine) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_LDO10_CTRL, 0x80, 0x00);
	}
	if (pb02_l14_mine) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_LDO14_CTRL, 0x80, 0x00);
	}
	{
		static const uint8_t rev_order[] = { 1, 0, 5, 4, 3, 2 };
		for (size_t k = 0; k < sizeof(rev_order); k++) {
			uint8_t idx = rev_order[k];
			if (pb03_mine[idx]) {
				(void)pb03_put_ldo(idx, false);
			}
		}
	}
	if (pb02_b2_mine) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL1, PB02_BUCK_EN_MASK, pb02_b2 & PB02_BUCK_EN_MASK);
	}
	if (pb02_b1_mine) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL1, PB02_BUCK_EN_MASK, pb02_b1 & PB02_BUCK_EN_MASK);
	}
	if (clk_on) {
		wr(cmu_top, CIS0_GATE, gate_orig);
		wr(cmu_top, CIS0_DIV, div_orig);
		wr(cmu_top, CIS0_MUX, mux_orig);
		wr(cmu_top, CIS0_QCH, qch_orig);
	}
	say("cam_s10: stage 2A probe done (all rails safely powered down)\n");
}
