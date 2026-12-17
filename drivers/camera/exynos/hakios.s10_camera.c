#define HAKIOS_SOC_FIXED
/*
 * Galaxy S10 (beyond1lte, Exynos 9820) Camera Driver — Stage 2B (/dev/hakios-camera, S5K2L4 rear wide)
 *
 * Verified hardware facts (dt-exynos9820.dts, beyond1lte_kor_26.dts, cmucal-sfr.c,
 * flexpmu_cal_local_exynos9820.h, fimc-is-hw-csi-v5_2.h, phy-exynos-mipi.c, fimc-is-cis-2l4.c):
 *   S2MPB03 @ 0x56   hsi2c_42 (0x15D30000), I2C_CMGP1, usi_01_cmgp_i2c (0x15C22014)
 *   S2MPB02 @ 0x59   BUCK1 (0x0B/0x0C), BUCK2 (0x0D/0x0E), LDO10 (0x27), LDO14 (0x2B)
 *   I2C_CAM0         hsi2c_0 (0x10860000), usi_i2c_cam_0 (0x10821008), gpc0-0/1 func 2
 *   CIS_CLK0 (MCLK)  CMU_CMU (0x1A240000): MUX 0x1010, DIV 0x180C, GATE 0x2028, QCH 0x3008 (26 MHz), gpc1-4 func 2
 *   Reset            gpg2-6 (PERIC0 + 0x0C0, pin 6), high = running
 *   pd-isppre        PMU 0x15862500 (bit 0 on, status 0x2504 bit 0), need_smc = 0x17010204 (parent pd-dpu 0x15861E00)
 *   CMU_ISPPRE       0x17000000: BUS_USER 0x100, BUSP DIV 0x1804, QCHs 0x304C..0x3088
 *   ISPPRE_BUS       CMU_TOP MUX 0x1094 = 1 (PLL_SHARED0_DIV4 ~533 MHz), DIV 0x1884 = 0 (/1), GATE 0x20A0
 *   D-PHY CSIS0      PMU iso 0x1586070C bit 0; SYSREG_ISPPRE 0x17020500 bit 0; regs 0x19160B00 (0x05020002 DC)
 *   CSIS0            0x17030000 (v5.2), WDMA0 VC0 0x170A0000, WDMA0 CMN 0x170A0400, COMMON_DMA 0x170E0000
 *   Frame buffers    2 x 8 MB at 0xD8000000 & 0xD8800000 (low-4GB gap, WC mapped via hakios_physmap_wc)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.camera.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.physmap.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include "hakios.dev_strict.h"

#include "hakios.s10_2l4_tables.h"

extern int hakios_s2mpb02_reg_get(uint8_t reg, uint8_t *val);
extern int hakios_s2mpb02_reg_put_bits(uint8_t reg, uint8_t mask, uint8_t val);

#undef say
static inline int __printflike(1, 2) hakios_noop_say(const char *fmt __unused, ...) { return 0; }
#define say hakios_noop_say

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
#define CMU_BUSY                (1u << 16)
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

/* Low-4GB physical ring buffers for 32-bit WDMA (12MP unpacked 16-bit RAW10 = 23.26 MB -> 24 MB/slot):
 *   slot 0: 0xD8000000..0xD9800000 (inside 32 MB camera region 0xD8000000..0xDA000000)
 *   slot 1: 0xDC000000..0xDD800000 (inside unused 44 MB region 0xDC000000..0xDEBFFFFF) */
#define CAM_SLOT_BYTES          (24u * 1024u * 1024u)
#define CAM_NUM_SLOTS           2u
static const uint64_t g_slot_pa[CAM_NUM_SLOTS] = {
	0xD8000000UL,
	0xDC000000UL,
};

/* AK7374 AF VCM on hsi2c_3 (0x10890000, gpc0-6/7 func 2) */
#define AK737X_ADDR             0x0Cu
#define AK737X_REG_POS_HIGH     0x00u
#define AK737X_REG_POS_LOW      0x01u
#define AK737X_REG_MODE         0x02u
#define AK737X_REG_PRODUCT      0x03u
#define AK737X_MODE_ACTIVE      0x00u
#define AK737X_MODE_SLEEP       0x20u
#define AK737X_FIRST_POS        120u
#define AK737X_POS_MAX          511u

#define PACK_CHUNK_LINES        16u

/* S5K2L4 4032x3024 @ 30fps native 12MP RAW10 (4-lane, 2054 Mbps, 8nm-lpp settle=10) */
#define S5K2L4_ADDR             0x10
#define CAM_W                   4032u
#define CAM_H                   3024u
#define CAM_LANES               4u
#define CAM_MIPI_MBPS           2054u
#define CAM_SETTLE              10u
#define CAM_BAYER_GRBG          1u
#define CAM_BLACK_LEVEL         64u
#define CAM_FRAME_LINES         0x3160u  /* 12640 lines -> 30 fps */
#define CAM_LINE_NS             2636u    /* 0x0B20 / 1080.444 MHz */
#define CAM_EXP_MARGIN          24u      /* 0x18 per fimc-is-cis-2l4.c */
#define CAM_GAIN_UNITY          32u
#define CAM_GAIN_MAX            512u
#define CAM_UNPACKED_LINE       (CAM_W * 2u)
#define CAM_PACKED_LINE         (CAM_W * 5u / 4u)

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

static struct hakios_hsi2c af_bus = {
	.name = "s10-af",
	.regs_pa = 0x10890000UL,
	.usi_mode_pa = 0x10821014UL,
	.cmu_pa = EXYNOS_CMU_PERIC1_PA, .cmu_size = 0x4000,
	.gates = { 0x2014u, 0x204Cu, 0x2050u }, .ngates = 3,
	.qch = 0x3020u, .div = 0x180Cu, .mux = 0x0180u,
	.pins_pa = EXYNOS_GPIO_PERIC1_PA + GPC0_OFF,
	.pins_mask = 0xFF000000u, .pins_want = 0x22000000u,
	.ipclk_mhz = 200, .bus_hz = 400000,
};

/* Mapped hardware registers (mapped once at probe) */
static vm_offset_t g_peric0, g_peric1, g_cmgp_gpio, g_cmu_top, g_cmu_apm;
static vm_offset_t g_pmu, g_cmu_isppre, g_sysreg_isppre, g_dphy, g_csis0, g_wdma0, g_cmn_dma;
static vm_offset_t g_slot_va[CAM_NUM_SLOTS];

/* Power-up saved state */
static uint8_t g_pb02_b1, g_pb02_b2, g_pb02_l10, g_pb02_l14;
static uint8_t g_pb03_orig[7];
static bool g_pb02_b1_mine, g_pb02_b2_mine, g_pb02_l10_mine, g_pb02_l14_mine;
static bool g_pb03_mine[7];
static uint32_t g_cis_mux_orig, g_cis_div_orig, g_cis_gate_orig, g_cis_qch_orig;
static uint32_t g_bus_mux_orig, g_bus_div_orig, g_bus_gate_orig;
static bool g_clk_on, g_pd_mine, g_dphy_on, g_csis_on, g_sensor_streaming;

/* /dev/hakios-camera state */
static lck_mtx_t *cam_lock;
static lck_mtx_t *read_lock;
static bool cam_dev_made;
static volatile bool cam_open;
static volatile bool stream_running;
static volatile bool stream_failed;
static uint64_t last_read_time;
static uint64_t stream_newest_seq;
static uint64_t stream_given_seq;
static int32_t stream_newest_slot = -1;
static int32_t reader_slot = -1;
static uint32_t stream_readers;

struct slot_meta {
	uint64_t sequence;
	uint64_t time;
	uint32_t exp_lines;
	uint32_t gain;
};
static struct slot_meta g_slot_meta[CAM_NUM_SLOTS];

static uint32_t cur_exp_lines = 4000u;
static uint32_t cur_gain = 64u;
static bool exp_pending;
static uint32_t pending_exp_lines;
static uint32_t pending_gain;

static bool g_af_mapped;
static bool g_af_ready;
static uint32_t cur_focus9 = AK737X_FIRST_POS;
static bool focus_pending;
static uint32_t pending_focus9;

static uint8_t g_pack_chunk[PACK_CHUNK_LINES * CAM_PACKED_LINE];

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

static void
wait_clear(vm_offset_t base, uint32_t off, uint32_t mask, int loops)
{
	for (int i = 0; i < loops; i++) {
		if ((rd(base, off) & mask) == 0) return;
		delay(10);
	}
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
	if (r != 0) return -1;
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
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, addr, 2, false) != 0) return -1;
	return hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, true, val, 1, true) == 0 ? 0 : -1;
}

static int
sensor_read16(uint16_t reg, uint16_t *val)
{
	uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	uint8_t buf[2] = { 0, 0 };
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, addr, 2, false) != 0) return -1;
	if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, true, buf, 2, true) != 0) return -1;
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
	uint8_t burst[2 + 30 * 2];

	for (size_t i = 0; i < n; ) {
		if (ops[i].size == 0xFFFE) {
			delay((uint32_t)ops[i].val);
			i++;
		} else if (ops[i].size == 0xFFFF) {
			delay((uint32_t)ops[i].val * 1000u);
			i++;
		} else if (ops[i].size == 2 && ops[i].reg == 0x6F12) {
			size_t cnt = 0;
			burst[0] = 0x6F;
			burst[1] = 0x12;
			while (i + cnt < n && cnt < 30 && ops[i + cnt].size == 2 && ops[i + cnt].reg == 0x6F12) {
				burst[2 + cnt * 2] = (uint8_t)(ops[i + cnt].val >> 8);
				burst[2 + cnt * 2 + 1] = (uint8_t)(ops[i + cnt].val & 0xFF);
				cnt++;
			}
			if (hakios_hsi2c_message(&cam0_bus, S5K2L4_ADDR, false, burst, (uint32_t)(2 + cnt * 2), true) != 0) {
				say("cam_s10: %s burst failed at [%zu] (err=%#x)\n", label, i, cam0_bus.last_error);
				return -1;
			}
			i += cnt;
		} else if (ops[i].size == 1) {
			if (sensor_write8(ops[i].reg, (uint8_t)ops[i].val) != 0) {
				say("cam_s10: %s failed at [%zu] reg=%#x (err=%#x)\n", label, i, ops[i].reg, cam0_bus.last_error);
				return -1;
			}
			i++;
		} else {
			if (sensor_write16(ops[i].reg, ops[i].val) != 0) {
				say("cam_s10: %s failed at [%zu] reg=%#x (err=%#x)\n", label, i, ops[i].reg, cam0_bus.last_error);
				return -1;
			}
			i++;
		}
	}
	return 0;
}

static int
af_read8(uint8_t reg, uint8_t *val)
{
	if (hakios_hsi2c_message(&af_bus, AK737X_ADDR, false, &reg, 1, false) != 0) return -1;
	return hakios_hsi2c_message(&af_bus, AK737X_ADDR, true, val, 1, true) == 0 ? 0 : -1;
}

static int
af_write8(uint8_t reg, uint8_t val)
{
	/* Never touch AK737x OTP/settings registers (only 0x00, 0x01, 0x02 allowed) */
	if (reg != AK737X_REG_POS_HIGH && reg != AK737X_REG_POS_LOW && reg != AK737X_REG_MODE) return -1;
	uint8_t msg[2] = { reg, val };
	return hakios_hsi2c_message(&af_bus, AK737X_ADDR, false, msg, 2, true) == 0 ? 0 : -1;
}

static void
af_set_pos(uint32_t pos9)
{
	if (!g_af_ready) return;
	if (pos9 > AK737X_POS_MAX) pos9 = AK737X_POS_MAX;
	uint8_t hi = (uint8_t)((pos9 >> 1) & 0xFFu);
	uint8_t lo = (uint8_t)((pos9 & 1u) << 7);
	if (af_write8(AK737X_REG_POS_HIGH, hi) == 0 && af_write8(AK737X_REG_POS_LOW, lo) == 0) {
		cur_focus9 = pos9;
	}
}

static void
af_hw_up(bool verbose)
{
	uint8_t prod = 0;
	g_af_ready = false;
	if (!g_af_mapped) return;

	hakios_hsi2c_power(&af_bus);
	pin_set(g_peric1 + GPC0_OFF, 6, 2, 0, -1);
	pin_set(g_peric1 + GPC0_OFF, 7, 2, 0, -1);
	hakios_hsi2c_reset(&af_bus);

	if (af_read8(AK737X_REG_PRODUCT, &prod) != 0) {
		if (verbose) say("cam_s10: AK737x @ 0x0c no answer (err=%#x)\n", af_bus.last_error);
		return;
	}
	if (af_write8(AK737X_REG_POS_HIGH, (uint8_t)(AK737X_FIRST_POS >> 1)) != 0 ||
	    af_write8(AK737X_REG_POS_LOW, (uint8_t)((AK737X_FIRST_POS & 1u) << 7)) != 0) {
		if (verbose) say("cam_s10: AK737x init pos write failed\n");
		return;
	}
	delay(2000);
	if (af_write8(AK737X_REG_MODE, AK737X_MODE_ACTIVE) != 0) {
		if (verbose) say("cam_s10: AK737x active mode failed\n");
		return;
	}
	cur_focus9 = AK737X_FIRST_POS;
	g_af_ready = true;
	if (verbose) {
		say("cam_s10: AK737x AF ready (product=%#x, pos=%u)\n", prod, cur_focus9);
	}
}

static void
af_hw_down(void)
{
	if (g_af_ready) {
		(void)af_write8(AK737X_REG_MODE, AK737X_MODE_SLEEP);
		delay(2000);
		g_af_ready = false;
	}
	if (g_af_mapped) {
		pin_set(g_peric1 + GPC0_OFF, 6, 0, 0, -1);
		pin_set(g_peric1 + GPC0_OFF, 7, 0, 0, -1);
	}
}

static inline void
dcache_invalidate_range(vm_offset_t start, size_t len)
{
	vm_offset_t end = start + len;
	for (vm_offset_t p = start & ~(vm_offset_t)63; p < end; p += 64) {
		__asm__ volatile ("dc ivac, %0" : : "r" (p) : "memory");
	}
	__asm__ volatile ("dsb sy" : : : "memory");
}

static void
sensor_apply_exposure(uint32_t lines, uint32_t gain)
{
	if (lines < 4u) lines = 4u;
	if (lines > CAM_FRAME_LINES - CAM_EXP_MARGIN) lines = CAM_FRAME_LINES - CAM_EXP_MARGIN;
	if (gain < CAM_GAIN_UNITY) gain = CAM_GAIN_UNITY;
	if (gain > CAM_GAIN_MAX) gain = CAM_GAIN_MAX;

	(void)sensor_write8(0x0104, 0x01);
	(void)sensor_write16(0xFCFC, 0x4000);
	(void)sensor_write16(0x021E, 0x0000); /* disable staggered WDR (avoids 2x2 bright/dark checkerboard) */
	(void)sensor_write16(0x0202, (uint16_t)lines);
	(void)sensor_write16(0x0204, (uint16_t)gain);
	(void)sensor_write8(0x0104, 0x00);
	cur_exp_lines = lines;
	cur_gain = gain;
}

static void
dphy_csis0_configure(vm_offset_t regs, uint32_t lanes, uint32_t speed_mbps, uint32_t settle)
{
	uint32_t settle_clk_sel = (speed_mbps >= 1500u) ? 0u : 1u;
	uint32_t skew_cal_en = (speed_mbps >= 1500u) ? 1u : 0u;
	int div_num = (int)(((3u - 1u) * speed_mbps) >> 2);
	int clk_div = 5 - ((div_num + 25) / 26);
	if (clk_div < 0) clk_div = 0;

	wr(regs, 0x0000, 0x00000001u);
	wr(regs, 0x0004, 0x00001450u);
	wr(regs, 0x0008, 0x00000004u);
	wr(regs, 0x000C, 0x00009000u);
	wr(regs, 0x0010, 0x00000005u);
	upd(regs, 0x0010, 8, 2, (uint32_t)clk_div);
	wr(regs, 0x0014, 0x00000600u);
	wr(regs, 0x0030, 0x00000301u);

	for (uint32_t i = 0; i < lanes; i++) {
		uint32_t off = 0x0100u + (i * 0x0100u);
		wr(regs, off + 0x00, 0x00000001u);
		wr(regs, off + 0x04, 0x00001450u);
		wr(regs, off + 0x08, 0x00000004u);
		wr(regs, off + 0x0C, 0x00009000u);
		wr(regs, off + 0x10, 0x00000005u);
		upd(regs, off + 0x10, 8, 2, 0u);
		wr(regs, off + 0x14, 0x00000600u);
		if (i < 3u) wr(regs, off + 0x24, 0x00000040u);
		upd(regs, off + 0x30, 0, 8, settle);
		upd(regs, off + 0x30, 8, 1, settle_clk_sel);
		wr(regs, off + 0x34, 0x00000003u);
		upd(regs, off + 0x40, 0, 1, skew_cal_en);
		wr(regs, off + 0x50, 0x0000081Au);
	}
}

static void
wdma_set_slot(uint32_t slot)
{
	uint32_t pa = (uint32_t)g_slot_pa[slot];
	for (uint32_t i = 0; i < 32u; i++) {
		wr(g_wdma0, 0x0010u + i * 4u, pa);
	}
}

static void
camera_hw_down(void)
{
	if (g_sensor_streaming) {
		(void)sensor_write8(0x0104, 0x01);
		(void)sensor_write16(0x0100, 0x0000);
		(void)sensor_write8(0x0104, 0x00);
		delay(35000);
		g_sensor_streaming = false;
	}
	if (g_csis_on) {
		wr(g_wdma0, 0x0000, 0u);
		wr(g_csis0, 0x0704, 0u);
		upd(g_csis0, 0x0004, 0, 1, 0u);
		upd(g_csis0, 0x0004, 20, 1, 1u);
		g_csis_on = false;
	}
	if (g_dphy_on) {
		wr(g_sysreg_isppre, 0x0500, rd(g_sysreg_isppre, 0x0500) & ~1u);
		wr(g_pmu, PMU_DPHY_CSIS0_ISO, rd(g_pmu, PMU_DPHY_CSIS0_ISO) & ~1u);
		g_dphy_on = false;
	}
	if (g_bus_gate_orig != 0) {
		wr(g_cmu_top, ISPPRE_BUS_DIV, g_bus_div_orig);
		wait_clear(g_cmu_top, ISPPRE_BUS_DIV, CMU_BUSY, 100);
		wr(g_cmu_top, ISPPRE_BUS_MUX, g_bus_mux_orig);
		wait_clear(g_cmu_top, ISPPRE_BUS_MUX, CMU_BUSY, 100);
		wr(g_cmu_top, ISPPRE_BUS_GATE, g_bus_gate_orig);
		g_bus_gate_orig = 0;
	}
	if (g_pd_mine) {
		(void)exynos_smc(DTZPC_SMC, DTZPC_SAVE, DTZPC_ISPPRE, 0);
		wr(g_pmu, PMU_ISPPRE_CFG, rd(g_pmu, PMU_ISPPRE_CFG) & ~1u);
		for (int t = 0; t < 100; t++) {
			if (!(rd(g_pmu, PMU_ISPPRE_STATUS) & 1u)) break;
			delay(100);
		}
		g_pd_mine = false;
	}

	/* Reverse power-down sensor rails */
	af_hw_down();
	pin_set(g_peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);
	pin_set(g_peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	delay(1000);
	if (g_pb03_mine[6]) { (void)pb03_put_ldo(6, false); g_pb03_mine[6] = false; }
	if (g_pb02_l10_mine) { (void)hakios_s2mpb02_reg_put_bits(PB02_LDO10_CTRL, 0x80, 0x00); g_pb02_l10_mine = false; }
	if (g_pb02_l14_mine) { (void)hakios_s2mpb02_reg_put_bits(PB02_LDO14_CTRL, 0x80, 0x00); g_pb02_l14_mine = false; }
	{
		static const uint8_t rev_order[] = { 1, 0, 5, 4, 3, 2 };
		for (size_t k = 0; k < sizeof(rev_order); k++) {
			uint8_t idx = rev_order[k];
			if (g_pb03_mine[idx]) { (void)pb03_put_ldo(idx, false); g_pb03_mine[idx] = false; }
		}
	}
	if (g_pb02_b2_mine) { (void)hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL1, PB02_BUCK_EN_MASK, g_pb02_b2 & PB02_BUCK_EN_MASK); g_pb02_b2_mine = false; }
	if (g_pb02_b1_mine) { (void)hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL1, PB02_BUCK_EN_MASK, g_pb02_b1 & PB02_BUCK_EN_MASK); g_pb02_b1_mine = false; }
	if (g_clk_on) {
		wr(g_cmu_top, CIS0_GATE, g_cis_gate_orig);
		wr(g_cmu_top, CIS0_DIV, g_cis_div_orig);
		wr(g_cmu_top, CIS0_MUX, g_cis_mux_orig);
		wr(g_cmu_top, CIS0_QCH, g_cis_qch_orig);
		g_clk_on = false;
	}
}

static bool
camera_hw_up(bool verbose)
{
	uint16_t model_id = 0, rev_id = 0;

	/* 1. Read baseline S2MPB02 & S2MPB03 state */
	if (hakios_s2mpb02_reg_get(PB02_BUCK1_CTRL1, &g_pb02_b1) != 0 ||
	    hakios_s2mpb02_reg_get(PB02_BUCK2_CTRL1, &g_pb02_b2) != 0 ||
	    hakios_s2mpb02_reg_get(PB02_LDO10_CTRL, &g_pb02_l10) != 0 ||
	    hakios_s2mpb02_reg_get(PB02_LDO14_CTRL, &g_pb02_l14) != 0) {
		say("cam_s10: pb02 read failed\n");
		return false;
	}
	for (uint8_t i = 0; i < 7; i++) {
		if (pb03_get(s10_pb03_rails[i].reg, &g_pb03_orig[i]) != 0) {
			say("cam_s10: pb03 read failed\n");
			return false;
		}
	}

	/* 2. Hold reset/MCLK low, start CIS_CLK0 26 MHz */
	pin_set(g_peric0 + GPG2_OFF, RESET_PIN, 1, 0, 0);
	pin_set(g_peric1 + GPC1_OFF, MCLK_PIN, 1, 1, 0);

	g_cis_mux_orig = rd(g_cmu_top, CIS0_MUX);
	g_cis_div_orig = rd(g_cmu_top, CIS0_DIV);
	g_cis_gate_orig = rd(g_cmu_top, CIS0_GATE);
	g_cis_qch_orig = rd(g_cmu_top, CIS0_QCH);
	wr(g_cmu_top, CIS0_QCH, (g_cis_qch_orig & ~1u) | 2u);
	wr(g_cmu_top, CIS0_MUX, g_cis_mux_orig & ~1u);
	wr(g_cmu_top, CIS0_DIV, g_cis_div_orig & ~0x1Fu);
	wr(g_cmu_top, CIS0_GATE, (g_cis_gate_orig | GATE_MANUAL | GATE_ON) & ~(1u << 28));
	g_clk_on = true;

	/* 3. Power up S5K2L4 rails */
	if ((g_pb02_b1 & PB02_BUCK_EN_MASK) != PB02_BUCK_EN_MASK) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL2, 0xFF, PB02_BUCK_V1P3);
		if (hakios_s2mpb02_reg_put_bits(PB02_BUCK1_CTRL1, PB02_BUCK_EN_MASK, PB02_BUCK_EN_MASK) != 0) goto fail;
		g_pb02_b1_mine = true;
		delay(500);
	}
	if ((g_pb02_b2 & PB02_BUCK_EN_MASK) != PB02_BUCK_EN_MASK) {
		(void)hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL2, 0xFF, PB02_BUCK_V1P3);
		if (hakios_s2mpb02_reg_put_bits(PB02_BUCK2_CTRL1, PB02_BUCK_EN_MASK, PB02_BUCK_EN_MASK) != 0) goto fail;
		g_pb02_b2_mine = true;
		delay(500);
	}
	{
		static const uint8_t order[] = { 3, 5, 4, 0, 2, 1 };
		for (size_t k = 0; k < sizeof(order); k++) {
			uint8_t idx = order[k];
			if (!(g_pb03_orig[idx] & PB03_ON)) {
				if (pb03_put_ldo(idx, true) != 0) goto fail;
				g_pb03_mine[idx] = true;
			}
		}
	}
	if (!(g_pb02_l14 & 0x80)) {
		if (hakios_s2mpb02_reg_put_bits(PB02_LDO14_CTRL, 0xFF, 0x80 | 108) != 0) goto fail;
		g_pb02_l14_mine = true;
		delay(200);
	}
	if (!(g_pb02_l10 & 0x80)) {
		if (hakios_s2mpb02_reg_put_bits(PB02_LDO10_CTRL, 0xFF, 0x80 | 48) != 0) goto fail;
		g_pb02_l10_mine = true;
		delay(200);
	}
	if (!(g_pb03_orig[6] & PB03_ON)) {
		if (pb03_put_ldo(6, true) != 0) goto fail;
		g_pb03_mine[6] = true;
	}
	delay(1000);

	/* 4. Enable I2C_CAM0 & MCLK0, release reset, verify S5K2L4 */
	hakios_hsi2c_power(&cam0_bus);
	pin_set(g_peric1 + GPC0_OFF, 0, 2, 3, -1);
	pin_set(g_peric1 + GPC0_OFF, 1, 2, 3, -1);
	hakios_hsi2c_reset(&cam0_bus);
	pin_set(g_peric1 + GPC1_OFF, MCLK_PIN, 2, 0, -1);
	delay(2000);
	pin_set(g_peric0 + GPG2_OFF, RESET_PIN, 1, 0, 1);
	delay(10000);

	if (sensor_read16(0x0000, &model_id) != 0 || sensor_read16(0x0002, &rev_id) != 0 || model_id != 0x20C4) {
		say("cam_s10: S5K2L4 probe failed (id=%#x rev=%#x err=%#x)\n", model_id, rev_id, cam0_bus.last_error);
		goto fail;
	}
	if (verbose) {
		say("cam_s10: S5K2L4 @ 0x10 ready (model_id=0x%04x rev=0x%04x)\n", model_id, rev_id);
	}
	af_hw_up(verbose);

	/* 5. Power on pd-isppre if off */
	if (!(rd(g_pmu, PMU_DPU_STATUS) & 1u)) {
		say("cam_s10: pd-dpu off\n");
		goto fail;
	}
	if (!(rd(g_pmu, PMU_ISPPRE_STATUS) & 1u)) {
		wr(g_pmu, PMU_ISPPRE_CFG, rd(g_pmu, PMU_ISPPRE_CFG) | 1u);
		for (int t = 0; t < 100; t++) {
			if (rd(g_pmu, PMU_ISPPRE_STATUS) & 1u) break;
			delay(100);
		}
		if (!(rd(g_pmu, PMU_ISPPRE_STATUS) & 1u)) {
			say("cam_s10: pd-isppre timeout\n");
			goto fail;
		}
		g_pd_mine = true;
		(void)exynos_smc(DTZPC_SMC, DTZPC_RESTORE, DTZPC_ISPPRE, 0);
	}

	/* 6. Raise CLKCMU_ISPPRE_BUS to PLL_SHARED0_DIV4 (~533 MHz, div=0) to prevent CSIS FIFO overflow */
	g_bus_gate_orig = rd(g_cmu_top, ISPPRE_BUS_GATE);
	g_bus_mux_orig = rd(g_cmu_top, ISPPRE_BUS_MUX);
	g_bus_div_orig = rd(g_cmu_top, ISPPRE_BUS_DIV);
	wr(g_cmu_top, ISPPRE_BUS_GATE, (g_bus_gate_orig | GATE_MANUAL | GATE_ON) & ~(1u << 28));
	wr(g_cmu_top, ISPPRE_BUS_MUX, (g_bus_mux_orig & ~3u) | 1u); /* MUX 1 = PLL_SHARED0_DIV4 (~533 MHz) */
	wait_clear(g_cmu_top, ISPPRE_BUS_MUX, CMU_BUSY, 100);
	wr(g_cmu_top, ISPPRE_BUS_DIV, g_bus_div_orig & ~0xFu);       /* DIV 0 = /1 */
	wait_clear(g_cmu_top, ISPPRE_BUS_DIV, CMU_BUSY, 100);
	if (verbose) {
		say("cam_s10: CLKCMU_ISPPRE_BUS mux %#x->%#x div %#x->%#x\n",
		    g_bus_mux_orig, rd(g_cmu_top, ISPPRE_BUS_MUX), g_bus_div_orig, rd(g_cmu_top, ISPPRE_BUS_DIV));
	}

	wr(g_cmu_isppre, 0x0100, rd(g_cmu_isppre, 0x0100) | (1u << 4));
	delay(50);
	{
		static const uint32_t qchs[] = { 0x304Cu, 0x3050u, 0x3054u, 0x3058u, 0x305Cu, 0x3064u, 0x3088u };
		for (size_t i = 0; i < sizeof(qchs) / sizeof(qchs[0]); i++) {
			wr(g_cmu_isppre, qchs[i], rd(g_cmu_isppre, qchs[i]) | 2u);
		}
	}

	/* 7. D-PHY un-isolate, reset, configure */
	wr(g_pmu, PMU_DPHY_CSIS0_ISO, rd(g_pmu, PMU_DPHY_CSIS0_ISO) | 1u);
	wr(g_sysreg_isppre, 0x0500, rd(g_sysreg_isppre, 0x0500) & ~1u);
	delay(20);
	wr(g_sysreg_isppre, 0x0500, rd(g_sysreg_isppre, 0x0500) | 1u);
	delay(20);
	dphy_csis0_configure(g_dphy + DPHY_CSIS0_OFF, CAM_LANES, CAM_MIPI_MBPS, CAM_SETTLE);
	g_dphy_on = true;

	/* 8. Reset & configure CSIS0 */
	wr(g_csis0, 0x0004, rd(g_csis0, 0x0004) | (1u << 1));
	wait_clear(g_csis0, 0x0004, 1u << 1, 20);
	wr(g_csis0, 0x0014, 0xFFFFFFFFu);
	wr(g_csis0, 0x001C, 0xFFFFFFFFu);
	wr(g_csis0, 0x0010, 0x0FFFFFFFu);
	wr(g_csis0, 0x0018, 0x0000FFFFu);
	wr(g_csis0, 0x0040, (0x2Bu << 2) | (1u << 12)); /* RAW10, VC=0, PIXEL_MODE=1 (DUAL) */
	wr(g_csis0, 0x0044, (CAM_H << 16) | CAM_W);
	for (uint32_t ch = 1; ch <= 3; ch++) {
		wr(g_csis0, 0x0040u + ch * 0x10u, (0x12u << 2) | (1u << 12) | ch);
		wr(g_csis0, 0x0044u + ch * 0x10u, 0u);
	}
	upd(g_csis0, 0x0004, 8, 2, CAM_LANES - 1u);
	upd(g_csis0, 0x0004, 10, 2, 2u);
	wr(g_csis0, 0x0500, 0x1u); /* DEBUG_OPTION_SUITE: ENABLE_PIXEL_ALIGN_MODE (Exynos 9820 CSIS v5.2) */
	wr(g_csis0, 0x0704, (0xFu << 1) | 1u);

	/* 9. Configure COMMON_DMA & WDMA0 VC0 */
	wr(g_cmn_dma, 0x0000, (1u << 2) | 2u);
	wr(g_cmn_dma, 0x0008, 1u << 1);
	wr(g_cmn_dma, 0x000C, (0x140u << 16) | 0x140u);
	wr(g_cmn_dma, 0x0010, 0u);

	wr(g_wdma0, 0x0400, 0u);
	wr(g_wdma0, 0x041C, 0u);
	wr(g_wdma0, 0x0408, 0xFFFFFFFFu);
	wr(g_wdma0, 0x0404, 0x00F11F00u);

	wr(g_wdma0, 0x0004, 0u);
	wr(g_wdma0, 0x00A4, CAM_W);
	wr(g_wdma0, 0x00B0, 0xFFFFFFFFu); /* DMA0_FCNTSEQ: enable all 32 slots */
	wdma_set_slot(0);
	wr(g_wdma0, 0x0000, 1u);

	/* 10. Enable CSIS0 */
	upd(g_csis0, 0x0004, 16, 4, 0xFu);
	upd(g_csis0, 0x0004, 21, 1, 0u);
	upd(g_csis0, 0x0004, 20, 1, 0u);
	upd(g_csis0, 0x0004, 0, 1, 1u);
	g_csis_on = true;

	/* 11. Program S5K2L4 Reset_TnP + Global + 4032x3024@30fps (native 12MP) and start streaming */
	if (sensor_apply_table("Reset_TnP", sensor_2l4_setfile_A_Reset_TnP,
	    sizeof(sensor_2l4_setfile_A_Reset_TnP) / sizeof(sensor_2l4_setfile_A_Reset_TnP[0])) != 0) goto fail;
	if (sensor_apply_table("Global", sensor_2l4_setfile_A_Global,
	    sizeof(sensor_2l4_setfile_A_Global) / sizeof(sensor_2l4_setfile_A_Global[0])) != 0) goto fail;
	if (sensor_apply_table("4032x3024", sensor_2l4_setfile_A_4032x3024_30fps,
	    sizeof(sensor_2l4_setfile_A_4032x3024_30fps) / sizeof(sensor_2l4_setfile_A_4032x3024_30fps[0])) != 0) goto fail;

	sensor_apply_exposure(cur_exp_lines, cur_gain);
	(void)sensor_write8(0x0104, 0x01);
	(void)sensor_write16(0x0100, 0x0103); /* stream ON, 180-deg H+V flip (fimc-is-cis-2l4.c, GRBG) */
	(void)sensor_write8(0x0104, 0x00);
	g_sensor_streaming = true;
	return true;

fail:
	camera_hw_down();
	return false;
}

/* ---- /dev/hakios-camera character device ---- */

static int
s10cam_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(cam_lock);
	stream_failed = false;
	cam_open = true;
	wakeup(&cam_open);
	lck_mtx_unlock(cam_lock);
	return 0;
}

static int
s10cam_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(cam_lock);
	cam_open = false;
	wakeup(&cam_open);
	lck_mtx_unlock(cam_lock);
	return 0;
}

static int
s10cam_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f;
	uint64_t since = mach_absolute_time(), wait_up, wait_run;
	int32_t slot;
	int error = 0;

	nanoseconds_to_absolutetime(NSEC_PER_SEC, &wait_run);
	nanoseconds_to_absolutetime(5 * NSEC_PER_SEC, &wait_up);

	lck_mtx_lock(cam_lock);
	__atomic_store_n(&last_read_time, since, __ATOMIC_RELEASE);
	if (!stream_running) {
		wakeup(&cam_open);
	}
	while (!stream_failed && (stream_newest_slot < 0 || stream_newest_seq <= stream_given_seq)) {
		struct timespec ts = { 0, 50 * NSEC_PER_MSEC };
		if (mach_absolute_time() - since > (stream_running ? wait_run : wait_up)) {
			lck_mtx_unlock(cam_lock);
			return EAGAIN;
		}
		error = msleep(&stream_newest_seq, cam_lock, PZERO | PCATCH, "hakios-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(cam_lock);
			return error;
		}
		__atomic_store_n(&last_read_time, mach_absolute_time(), __ATOMIC_RELEASE);
	}
	if (stream_failed) {
		lck_mtx_unlock(cam_lock);
		return EIO;
	}

	slot = stream_newest_slot;
	stream_given_seq = stream_newest_seq;
	reader_slot = slot;
	stream_readers++;

	bzero(&f, sizeof(f));
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = sizeof(f);
	f.width = CAM_W;
	f.height = CAM_H;
	f.stride = CAM_PACKED_LINE;
	f.format = 1; /* MIPI RAW10 */
	f.bayer = CAM_BAYER_GRBG;
	f.black = CAM_BLACK_LEVEL;
	f.sequence = g_slot_meta[slot].sequence;
	f.time = g_slot_meta[slot].time;
	f.exposure_lines = g_slot_meta[slot].exp_lines;
	f.line_ns = CAM_LINE_NS;
	f.gain = g_slot_meta[slot].gain;
	f.gain_unity = CAM_GAIN_UNITY;
	f.gain_max = CAM_GAIN_MAX;
	f.frame_lines = CAM_FRAME_LINES;
	f.frame_lines_min = CAM_FRAME_LINES;
	f.frame_lines_max = CAM_FRAME_LINES;
	f.margin = CAM_EXP_MARGIN;
	f.sensor = 1; /* back wide camera */
	f.focus = g_af_ready ? (cur_focus9 << 1) : HAKIOS_CAMERA_NO_FOCUS;
	lck_mtx_unlock(cam_lock);

	error = uiomove((caddr_t)&f, (int)MIN((user_ssize_t)sizeof(f), uio_resid(uio)), uio);

	/* Pack 16-bit unpacked WDMA RAW10 -> 10-bit MIPI RAW10 (4 pixels -> 5 bytes) from cached ring */
	lck_mtx_lock(read_lock);
	if (error == 0 && uio_resid(uio) > 0) {
		vm_offset_t slot_va = g_slot_va[slot];
		dcache_invalidate_range(slot_va, (size_t)CAM_H * CAM_UNPACKED_LINE);

		for (uint32_t y0 = 0; error == 0 && y0 < CAM_H && uio_resid(uio) > 0; y0 += PACK_CHUNK_LINES) {
			uint32_t lines = MIN(PACK_CHUNK_LINES, CAM_H - y0);
			uint8_t *dst = g_pack_chunk;
			for (uint32_t dy = 0; dy < lines; dy++) {
				const uint64_t *src64 = (const uint64_t *)(slot_va + (uint64_t)(y0 + dy) * CAM_UNPACKED_LINE);
				for (uint32_t q = 0; q < CAM_W / 4u; q++) {
					uint64_t w = src64[q];
					uint32_t v0 = (uint32_t)(w & 0x3FFu);
					uint32_t v1 = (uint32_t)((w >> 16) & 0x3FFu);
					uint32_t v2 = (uint32_t)((w >> 32) & 0x3FFu);
					uint32_t v3 = (uint32_t)((w >> 48) & 0x3FFu);
					dst[0] = (uint8_t)(v0 >> 2);
					dst[1] = (uint8_t)(v1 >> 2);
					dst[2] = (uint8_t)(v2 >> 2);
					dst[3] = (uint8_t)(v3 >> 2);
					dst[4] = (uint8_t)((v0 & 3u) | ((v1 & 3u) << 2) | ((v2 & 3u) << 4) | ((v3 & 3u) << 6));
					dst += 5;
				}
			}
			size_t chunk_bytes = (size_t)lines * CAM_PACKED_LINE;
			error = uiomove((caddr_t)g_pack_chunk, (int)MIN((user_ssize_t)chunk_bytes, uio_resid(uio)), uio);
		}
	}
	lck_mtx_unlock(read_lock);

	lck_mtx_lock(cam_lock);
	stream_readers--;
	if (stream_readers == 0) {
		reader_slot = -1;
		wakeup(&stream_readers);
	}
	lck_mtx_unlock(cam_lock);
	return error;
}

static int
s10cam_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	if (uio_resid(uio) < (user_ssize_t)sizeof(c) || uiomove((caddr_t)&c, sizeof(c), uio) != 0) {
		return EINVAL;
	}
	lck_mtx_lock(cam_lock);
	switch (c.command) {
	case HAKIOS_CAMERA_EXPOSURE:
		if (c.a != 0) {
			pending_exp_lines = c.a;
			pending_gain = c.b ? c.b : cur_gain;
			exp_pending = true;
		}
		break;
	case HAKIOS_CAMERA_FOCUS:
		if (g_af_ready && c.a <= 1023u) {
			pending_focus9 = c.a >> 1;
			focus_pending = true;
		}
		break;
	case HAKIOS_CAMERA_SENSOR:
	case HAKIOS_CAMERA_KEEP:
		break;
	default:
		lck_mtx_unlock(cam_lock);
		return EINVAL;
	}
	lck_mtx_unlock(cam_lock);
	return 0;
}

static const char *const s10cam_open_programs[] = { "/usr/sbin/mediaserverd", NULL };

static int
s10cam_open_strict(dev_t dev, int flags, int type, struct proc *p)
{
	if (hakios_dev_open_check("/dev/hakios-camera", s10cam_open_programs) != 0) {
		return EPERM;
	}
	return s10cam_open(dev, flags, type, p);
}

static const struct cdevsw s10cam_cdevsw = {
	.d_open = s10cam_open_strict, .d_close = s10cam_close, .d_read = s10cam_read, .d_write = s10cam_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
s10_cam_thread(__unused void *arg, __unused wait_result_t wr_res)
{
	uint64_t idle_limit;
	nanoseconds_to_absolutetime(2 * NSEC_PER_SEC, &idle_limit);

	for (;;) {
		/* Wait until /dev/hakios-camera is open and a reader asks for frames */
		lck_mtx_lock(cam_lock);
		while (!cam_open || (mach_absolute_time() - __atomic_load_n(&last_read_time, __ATOMIC_ACQUIRE) > idle_limit)) {
			struct timespec ts = { 0, 200 * NSEC_PER_MSEC };
			(void)msleep(&cam_open, cam_lock, PZERO, "s10cam-idle", &ts);
		}
		lck_mtx_unlock(cam_lock);

		say("cam_s10: session starting (S5K2L4 4032x3024@30fps 12MP -> /dev/hakios-camera)\n");
		if (!camera_hw_up(false)) {
			lck_mtx_lock(cam_lock);
			stream_failed = true;
			wakeup(&stream_newest_seq);
			lck_mtx_unlock(cam_lock);
			delay_for_interval(500, NSEC_PER_MSEC);
			continue;
		}

		lck_mtx_lock(cam_lock);
		stream_running = true;
		stream_newest_slot = -1;
		stream_newest_seq = 0;
		stream_given_seq = 0;
		lck_mtx_unlock(cam_lock);

		uint32_t write_slot = 0;
		uint64_t seq = 0;
		uint32_t over_cnt = 0;

		for (;;) {
			uint64_t now = mach_absolute_time();
			uint64_t lr = __atomic_load_n(&last_read_time, __ATOMIC_ACQUIRE);
			if (!cam_open || (now - lr > idle_limit)) {
				break;
			}

			/* Check WDMA frame end (bit 8 = DMA_FRM_END for VC0) */
			uint32_t w_int = rd(g_wdma0, 0x0408);
			uint32_t c_int0 = rd(g_csis0, 0x0014);
			if (c_int0 & 0x10u) {
				over_cnt++;
				wr(g_csis0, 0x0014, 0x10u);
			}
			if (w_int & (1u << 8)) {
				wr(g_wdma0, 0x0408, w_int);
				seq++;

				lck_mtx_lock(cam_lock);
				g_slot_meta[write_slot].sequence = seq;
				g_slot_meta[write_slot].time = mach_absolute_time();
				g_slot_meta[write_slot].exp_lines = cur_exp_lines;
				g_slot_meta[write_slot].gain = cur_gain;
				stream_newest_slot = (int32_t)write_slot;
				stream_newest_seq = seq;

				/* Switch WDMA to the other slot if not currently being read */
				uint32_t next_slot = (write_slot + 1u) % CAM_NUM_SLOTS;
				if (reader_slot != (int32_t)next_slot) {
					write_slot = next_slot;
					wdma_set_slot(write_slot);
				}

				bool do_exp = exp_pending;
				uint32_t new_exp = pending_exp_lines;
				uint32_t new_gain = pending_gain;
				exp_pending = false;
				bool do_focus = focus_pending;
				uint32_t new_focus9 = pending_focus9;
				focus_pending = false;
				wakeup(&stream_newest_seq);
				lck_mtx_unlock(cam_lock);

				if (do_exp) {
					sensor_apply_exposure(new_exp, new_gain);
				}
				if (do_focus) {
					af_set_pos(new_focus9);
				}
				if (seq == 1 || seq == 30) {
					say("cam_s10: streaming seq=%llu over=%u exp=%u gain=%u focus=%u\n",
					    seq, over_cnt, cur_exp_lines, cur_gain, g_af_ready ? (cur_focus9 << 1) : 0u);
				}
			} else {
				delay_for_interval(1, NSEC_PER_MSEC);
			}
		}

		/* Drain any active reader before powering down */
		lck_mtx_lock(cam_lock);
		stream_running = false;
		stream_newest_slot = -1;
		while (stream_readers > 0) {
			struct timespec ts = { 0, 50 * NSEC_PER_MSEC };
			(void)msleep(&stream_readers, cam_lock, PZERO, "s10cam-drain", &ts);
		}
		lck_mtx_unlock(cam_lock);

		camera_hw_down();
		say("cam_s10: session stopped (%llu frames, %u overflows; rails powered down)\n", seq, over_cnt);
	}
}

void
hakios_s10_camera_probe(void)
{
	uint32_t enable = 1;
	uint8_t pb03_id = 0, pb03_st = 0;

	if (pe_arm_get_soc_base_phys() != EXYNOS_SOC_BASE_PA) return;
	(void)PE_parse_boot_argn("cam_s10", &enable, sizeof(enable));
	if (enable == 0) return;

	say("cam_s10: stage 2B init (S5K2L4 rear wide + /dev/hakios-camera)\n");

	g_peric0 = ml_io_map(EXYNOS_GPIO_PERIC0_PA, 0x1000);
	g_peric1 = ml_io_map(EXYNOS_GPIO_PERIC1_PA, 0x1000);
	g_cmgp_gpio = ml_io_map(EXYNOS_GPIO_CMGP_PA, 0x1000);
	g_cmu_top = ml_io_map(EXYNOS_CMU_TOP_PA, 0x4000);
	g_cmu_apm = ml_io_map(EXYNOS_CMU_APM_PA, 0x4000);
	g_pmu = ml_io_map(PMU_PA, 0x4000);
	g_cmu_isppre = ml_io_map(CMU_ISPPRE_PA, 0x4000);
	g_sysreg_isppre = ml_io_map(SYSREG_ISPPRE_PA, 0x1000);
	g_dphy = ml_io_map(DPHY_BASE_PA, 0x2000);
	g_csis0 = ml_io_map(CSIS0_PA, 0x1000);
	g_wdma0 = ml_io_map(WDMA0_PA, 0x1000);
	g_cmn_dma = ml_io_map(COMMON_DMA_PA, 0x1000);
	if (!g_peric0 || !g_peric1 || !g_cmgp_gpio || !g_cmu_top || !g_cmu_apm ||
	    !g_pmu || !g_cmu_isppre || !g_sysreg_isppre || !g_dphy || !g_csis0 || !g_wdma0 || !g_cmn_dma) {
		say("cam_s10: io_map failed\n");
		return;
	}

	for (uint32_t i = 0; i < CAM_NUM_SLOTS; i++) {
		g_slot_va[i] = hakios_physmap_cached(g_slot_pa[i], CAM_SLOT_BYTES);
		if (!g_slot_va[i]) {
			say("cam_s10: hakios_physmap_cached slot %u (%#llx) failed\n", i, g_slot_pa[i]);
			return;
		}
	}

	{
		uint32_t g = rd(g_cmu_apm, EXYNOS_CMGP_APM_BUS_GATE);
		if (!(g & GATE_ON)) {
			wr(g_cmu_apm, EXYNOS_CMGP_APM_BUS_GATE, (g | GATE_MANUAL | GATE_ON) & ~(1u << 28));
		}
	}

	if (!hakios_hsi2c_map(&pb03_bus, say) || !hakios_hsi2c_map(&cam0_bus, say)) {
		say("cam_s10: hsi2c_map failed\n");
		return;
	}
	g_af_mapped = hakios_hsi2c_map(&af_bus, say);
	pin_set(g_cmgp_gpio + GPM6_OFF, 0, 3, 0, -1);
	pin_set(g_cmgp_gpio + GPM7_OFF, 0, 3, 0, -1);
	hakios_hsi2c_power(&pb03_bus);
	hakios_hsi2c_reset(&pb03_bus);
	if (pb03_get(PB03_REG_ID, &pb03_id) != 0 || pb03_get(PB03_REG_STATUS, &pb03_st) != 0) {
		say("cam_s10: S2MPB03 no answer\n");
		return;
	}

	/* Quick boot self-test: verify 533 MHz ISPPRE_BUS, pixel-aligned RAW10, and AK7374 AF */
	if (!camera_hw_up(true)) {
		return;
	}
	delay(150000);
	{
		uint8_t fcnt = 0xFF;
		(void)sensor_read8(0x0005, &fcnt);
		uint32_t c_fcnt = rd(g_csis0, 0x0100);
		uint32_t c_int0 = rd(g_csis0, 0x0014);
		uint32_t w_int = rd(g_wdma0, 0x0408);
		dcache_invalidate_range(g_slot_va[0], (size_t)CAM_H * CAM_UNPACKED_LINE);
		const volatile uint16_t *p = (const volatile uint16_t *)g_slot_va[0];
		uint32_t mid = (CAM_H / 2u) * CAM_W + (CAM_W / 2u);
		uint32_t mid1 = (CAM_H / 2u + 1u) * CAM_W + (CAM_W / 2u);
		say("cam_s10: self-test: sens_fcnt=%#x csis_fcnt=%u int0=%#x wdma_int=%#x dbg_opt=%#x act_fmt=%#x\n",
		    fcnt, c_fcnt, c_int0, w_int, rd(g_csis0, 0x0500), rd(g_wdma0, 0x0098));
		say("cam_s10: mid_even=%04x %04x %04x %04x  mid_odd=%04x %04x %04x %04x\n",
		    p[mid], p[mid + 1], p[mid + 2], p[mid + 3],
		    p[mid1], p[mid1 + 1], p[mid1 + 2], p[mid1 + 3]);
	}
	camera_hw_down();

	/* Register /dev/hakios-camera and start demand-driven streaming thread */
	lck_grp_t *grp = lck_grp_alloc_init("hakios-s10-cam", LCK_GRP_ATTR_NULL);
	cam_lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);
	read_lock = lck_mtx_alloc_init(grp, LCK_ATTR_NULL);

	int major = cdevsw_add(-1, &s10cam_cdevsw);
	if (major >= 0 && devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL) {
		cam_dev_made = true;
		say("cam_s10: /dev/hakios-camera registered (major %d, 4032x3024 RAW10 GRBG 12MP)\n", major);
	} else {
		say("cam_s10: /dev/hakios-camera creation failed\n");
		return;
	}

	thread_t th;
	if (kernel_thread_start(s10_cam_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		say("cam_s10: failed to start stream thread\n");
	}
}
