#define HAKIOS_SOC_FIXED
/*
 * The Galaxy S10's two speaker amplifiers: Cirrus Logic CS35L40s on hsi2c@109A0000 (USI17 of PERIC1) -- 0x40, the
 * bottom speaker (right channel), and 0x41, the receiver (left channel); together the stereo speakers. ABOX's UAIF1
 * (the S10's device tree, sound/uaif1: format "dsp_a", bitclock-inversion, codec <&cs35l40 0 &cs35l40 0>) feeds them.
 *
 * WHERE IT IS (beyond1lte.dts, hsi2c@109A0000 and its cs35l40@40 / @41; the offsets from Samsung's cmucal-sfr.c and
 * include/dt-bindings/clock/exynos9820.h, as in 538-544):
 *   the bus      hsi2c@109A0000, 400 kHz, the USI mode word at usi@1082102c; CMU_PERIC1 (0x10800000): RSTNSYNC
 *                +0x2084, USI17_I2C IPCLK/PCLK +0x2110/+0x2114, QCH +0x3074, DIV +0x1834, MUX +0x2c0; SCL gph0-6 and
 *                SDA gph0-7 (function 3), PERIC1's GPIO 0x10830000, gph0 at +0x0e0
 *   the amps     CS35L40 at 0x40 ("cs35l40-bot", cirrus,right-channel-amp) and 0x41 ("cs35l40-rcv"), reset lines
 *                gph1-1 and gph1-2 (function 1, output, low = in reset), bank gph1 at +0x100
 *   the chip     DEVID 0x00000000 (0x35a40), REVID 0x00000004; 32-bit register address then 32-bit value, big-endian
 *                (cs35l41_regmap_i2c, reg_bits/val_bits 32, REGMAP_ENDIAN_BIG). Register numbers and bits are Cirrus's
 *                cs35l41.h (include/sound/cs35l41.h in mainline).
 *
 * THE STEPS (cs35l40=N):
 *   1  the reset lines released and both DEVIDs read (544: drive strength 3, the bottom line first, then the
 *      receiver -- the receiver's line brings the audio rails up and its pull would hold the bottom line down)
 *   2  (545) each amplifier set up for ABOX's UAIF1: DSP_A (TDM), codec slave, bitclock inverted, 16-bit words,
 *      48 kHz, the right channel on slot 1 and the left on slot 0; the PLL from SCLK (1.536 MHz); PCM from ASPRX1;
 *      the A0 errata patch; read back. No boost, no ClassH, no DSP: those come next, with ABOX's stream.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos9820_soc.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>

#define GPH1                    0x100

#define CS35L40_DEVID           0x00000000
#define CS35L40_REVID           0x00000004
#define CS35L40_TEST_KEY_CTL    0x00000040
#define CS35L40_SFT_RESET       0x00000020
#define CS35L40_IRQ1_STATUS4    0x0001001C
#define  OTP_BOOT_DONE          0x00000002
#define CS35L40_PWR_CTRL1       0x00002014
#define  GLOBAL_EN              0x00000001
#define CS35L40_PWR_CTRL2       0x00002018
#define  AMP_EN                 0x00000001
#define CS35L40_PWR_CTRL3       0x0000201C
#define CS35L40_AMP_OUT_MUTE    0x00002024
#define CS35L40_AMP_MUTE        0x00000010u     /* bit4: AMP_OUT_MUTE (Cirrus CS35L41_AMP_MUTE_MASK) */
#define CS35L40_PLL_CLK_CTRL    0x00002C04
#define  PLL_SEL_MASK           0x00000007
#define  PLL_EN                 0x00000010
#define  PLL_OPENLOOP           0x00000800
#define  PLL_REFCLK_MASK        0x000007E0
#define  PLL_REFCLK_SHIFT       5
#define CS35L40_GLOBAL_CLK_CTRL 0x00002C0C
#define  GLOBAL_FS_MASK         0x0000001F
#define CS35L40_BSTCVRT_PEAK_CUR 0x00003808
#define CS35L40_BSTCVRT_DCM_CTRL 0x0000381C
#define CS35L40_SP_ENABLES      0x00004800
#define CS35L40_SP_RATE_CTRL    0x00004804
#define CS35L40_SP_FORMAT       0x00004808
#define  ASP_FMT_MASK           0x00000700
#define  ASP_FMT_SHIFT          8
#define  SCLK_INV               0x00000040
#define  LRCLK_INV              0x00000004
#define  SCLK_MSTR              0x00000010
#define  LRCLK_MSTR             0x00000001
#define  ASP_WIDTH_RX_SHIFT     24
#define  ASP_WIDTH_TX_SHIFT     16
#define CS35L40_SP_HIZ_CTRL     0x0000480C
#define CS35L40_SP_FRAME_TX_SLOT 0x00004810
#define CS35L40_SP_FRAME_RX_SLOT 0x00004820
#define  RX_SLOT1_MASK          0x0000003F
#define  RX_SLOT2_MASK          0x00003F00
#define  RX_SLOT2_SHIFT         8
#define CS35L40_SP_TX_WL        0x00004830
#define CS35L40_SP_RX_WL        0x00004840
#define CS35L40_DAC_PCM1_SRC    0x00004C00
#define CS35L40_AMP_DIG_VOL_CTRL 0x00006000
#define CS35L40_CLASSH_CFG      0x00006800
#define CS35L40_WKFET_CFG       0x00006804
#define CS35L40_NG_CFG          0x00006808
#define CS35L40_AMP_GAIN_CTRL   0x00006C04
#define CS35L40_AMP_GAIN_PCM_MASK 0x000003E0u   /* Analog PCM Volume [9:5] (0.5 dB + 1 dB steps) */
#define CS35L40_AMP_GAIN_PCM_SHIFT 5
#define CS35L40_AMP_DIG_HPF     0x00008000u
#define CS35L40_AMP_DIG_VOL_MASK 0x0000BFF8u    /* HPF bit15 + AMP_VOL_PCM [13:3] */
#define CS35L40_RECEIVER_GAIN   4u              /* vendor handset Analog PCM Volume: 4.5 dB */
#define CS35L40_RECEIVER_VOL_MEDIA 0xBE40u      /* vendor Digital PCM Volume 761 (-7 dB) + HPF */
#define CS35L40_RECEIVER_VOL_CALL  0xBF20u      /* vendor Digital PCM Volume 789 (-3.5 dB) + HPF */
#define CS35L40_OTP_TRIM_30     0x00007418

#define SRC_ASPRX1              0x08

static struct hakios_hsi2c bus = {
	.name = "cs35l40",
	.regs_pa = EXYNOS_PERIC1_USI17_HSI2C_PA,
	.usi_mode_pa = EXYNOS_PERIC1_USI17_MODE_PA,
	.cmu_pa = EXYNOS_CMU_PERIC1_PA, .cmu_size = 0x8000,
	.gates = { EXYNOS_PERIC1_USI17_GATE0, EXYNOS_PERIC1_USI17_GATE1, EXYNOS_PERIC1_USI17_GATE2,
	           EXYNOS_PERIC1_USI17_GATE3 },
	.ngates = EXYNOS_PERIC1_USI17_NGATES,
	.qch = EXYNOS_PERIC1_USI17_QCH, .div = EXYNOS_PERIC1_USI17_DIV, .mux = EXYNOS_PERIC1_USI17_MUX,
	.pins_pa = EXYNOS_GPIO_PERIC1_PA + EXYNOS_GPIO_PERIC1_GPH0,
	.pins_mask = 0xFF000000u, .pins_want = 0x33000000u,
	.ipclk_mhz = 200, .bus_hz = 400000,
};

static uint32_t steps;
static vm_offset_t gpio;
static bool amps_ready;                 /* both amplifiers set up: the output route can be switched */
static uint32_t output_wanted = HAKIOS_OUTPUT_MEDIA;
static LCK_GRP_DECLARE(cs35l40_lck_grp, "hakios-cs35l40");
static LCK_MTX_DECLARE(cs35l40_lock, &cs35l40_lck_grp);

static uint32_t
gpio_rd(uint32_t off)
{
	return *(volatile uint32_t *)(gpio + off);
}

static void
gpio_wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(gpio + off) = v;
}

static void
amp_reset(bool high)
{
	uint32_t con = gpio_rd(GPH1);

	/* (544) drive strength 3, the bottom line first, then the receiver (543/544's logs). */
	gpio_wr(GPH1 + 8, gpio_rd(GPH1 + 8) & ~0x0000FF00u);
	gpio_wr(GPH1 + 0xC, (gpio_rd(GPH1 + 0xC) & ~0x0000FF00u) | 0x00003300u);
	gpio_wr(GPH1, (con & ~0x000000F0u) | 0x00000010u);
	delay(10);
	gpio_wr(GPH1 + 4, high ? (gpio_rd(GPH1 + 4) | 0x2u) : (gpio_rd(GPH1 + 4) & ~0x2u));
	gpio_wr(GPH1, (gpio_rd(GPH1) & ~0x00000F00u) | 0x00000100u);
	delay(10);
	gpio_wr(GPH1 + 4, high ? (gpio_rd(GPH1 + 4) | 0x4u) : (gpio_rd(GPH1 + 4) & ~0x4u));
}

static int
cs35l40_read(uint8_t addr, uint32_t reg, uint32_t *value)
{
	uint8_t a[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg };
	uint8_t d[4] = { 0 };

	if (hakios_hsi2c_message(&bus, addr, false, a, sizeof(a), false) != 0 ||
	    hakios_hsi2c_message(&bus, addr, true, d, sizeof(d), true) != 0) {
		return EIO;
	}
	*value = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3];
	return 0;
}

static int
cs35l40_write(uint8_t addr, uint32_t reg, uint32_t value)
{
	uint8_t b[8] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
	                 (uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value };

	return hakios_hsi2c_message(&bus, addr, false, b, sizeof(b), true) == 0 ? 0 : EIO;
}

static int
cs35l40_update(uint8_t addr, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t v = 0;

	if (cs35l40_read(addr, reg, &v) != 0) {
		return EIO;
	}
	return cs35l40_write(addr, reg, (v & ~mask) | (value & mask));
}

/* Analog PCM gain (0.5 dB + 1 dB steps, 0..20) and digital PCM volume (with the PCM HPF enabled). */
static bool
amp_volume(uint8_t addr, uint32_t pcm_gain, uint16_t digital)
{
	if (pcm_gain > 0x14u) {
		return false;
	}
	return cs35l40_update(addr, CS35L40_AMP_GAIN_CTRL, CS35L40_AMP_GAIN_PCM_MASK, pcm_gain << CS35L40_AMP_GAIN_PCM_SHIFT) == 0 &&
	    cs35l40_update(addr, CS35L40_AMP_DIG_VOL_CTRL, CS35L40_AMP_DIG_VOL_MASK, digital) == 0;
}

static bool
probe_one(uint8_t addr, const char *name)
{
	uint32_t id = 0, rev = 0;
	int i;

	for (i = 0; i < 5; i++) {
		if (cs35l40_read(addr, CS35L40_DEVID, &id) == 0) {
			break;
		}
		delay(10000);
	}
	if (i == 5) {
		say("cs35l40: %s at 0x%02x: nobody answered in 5 tries (not powered, or not there)\n", name, addr);
		return false;
	}
	(void)cs35l40_read(addr, CS35L40_REVID, &rev);
	say("cs35l40: %s at 0x%02x: DEVID %08x (0x35a40 is the CS35L40), REVID %08x\n", name, addr, id, rev);
	return id == 0x35a40;
}

/* the A0 errata patch, in Cirrus's order (cs35l41_reva0_errata_patch; the test key opens and closes it) */
static const uint32_t errata_a0[][2] = {
	{ CS35L40_TEST_KEY_CTL, 0x00005555 }, { CS35L40_TEST_KEY_CTL, 0x0000AAAA }, { 0x00003854, 0x05180240 },
	{ CS35L40_OTP_TRIM_30, 0x9091A1C8 }, { 0x00003014, 0x0200EE0E }, { CS35L40_BSTCVRT_DCM_CTRL, 0x00000051 },
	{ 0x00000054, 0x00000004 }, { 0x00010318, 0x00000000 }, { 0x00010B18, 0x00000000 },
	{ CS35L40_TEST_KEY_CTL, 0x0000CCCC }, { CS35L40_TEST_KEY_CTL, 0x00003333 },
};

static bool
setup_one(uint8_t addr, bool right, const char *name)
{
	uint32_t v = 0;
	int i;

	/* 1. OTP boot done: IRQ1_STATUS4 bit 1, 100 ms at most (cs35l41_probe) */
	for (i = 0; i < 100; i++) {
		if (cs35l40_read(addr, CS35L40_IRQ1_STATUS4, &v) == 0 && (v & OTP_BOOT_DONE)) {
			break;
		}
		delay(1000);
	}
	say("cs35l40: %s: OTP_BOOT_DONE %s (IRQ1_STATUS4 %08x, %d ms)\n", name, (v & OTP_BOOT_DONE) ? "yes" : "NOT set",
	    v, i);

	/* 2. the A0 errata patch (REVID A0; the ID above said 0xa0) */
	for (i = 0; i < (int)(sizeof(errata_a0) / sizeof(errata_a0[0])); i++) {
		if (cs35l40_write(addr, errata_a0[i][0], errata_a0[i][1]) != 0) {
			say("cs35l40: %s: the A0 errata write %08x failed\n", name, errata_a0[i][0]);
			return false;
		}
	}

	/* 3. the ASP: DSP_A, codec slave, SCLK inverted, 16-bit words, 48 kHz (cs35l41_set_dai_fmt / _pcm_hw_params) */
	if (cs35l40_write(addr, CS35L40_SP_FORMAT,
	    (0u << ASP_FMT_SHIFT) | SCLK_INV | (0x10u << ASP_WIDTH_RX_SHIFT) | (0x10u << ASP_WIDTH_TX_SHIFT)) != 0 ||
	    cs35l40_write(addr, CS35L40_SP_RX_WL, 0x10) != 0 || cs35l40_write(addr, CS35L40_SP_TX_WL, 0x10) != 0 ||
	    cs35l40_write(addr, CS35L40_SP_RATE_CTRL, 0x1B) != 0 ||              /* 1.536 MHz SCLK */
	    cs35l40_write(addr, CS35L40_GLOBAL_CLK_CTRL, 0x03) != 0 ||           /* 48 kHz */
	    cs35l40_write(addr, CS35L40_SP_FRAME_RX_SLOT,
	        (right ? 1u : 0u) | ((right ? 0u : 1u) << RX_SLOT2_SHIFT)) != 0 ||
	    cs35l40_write(addr, CS35L40_SP_ENABLES, 0x00030000) != 0 ||          /* ASPRX1 and ASPRX2 */
	    cs35l40_write(addr, CS35L40_SP_HIZ_CTRL, 0x03) != 0) {               /* the device tree's asp-sdout-hiz */
		say("cs35l40: %s: the ASP could not be set\n", name);
		return false;
	}

	/* 4. the PLL from SCLK, in Cirrus's order (cs35l41_codec_set_sysclk) */
	if (cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_OPENLOOP, PLL_OPENLOOP) != 0 ||
	    cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_REFCLK_MASK, 0x1B << PLL_REFCLK_SHIFT) != 0 ||
	    cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_EN, 0) != 0 ||
	    cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_SEL_MASK, 0) != 0 ||
	    cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_OPENLOOP, 0) != 0 ||
	    cs35l40_update(addr, CS35L40_PLL_CLK_CTRL, PLL_EN, PLL_EN) != 0) {
		say("cs35l40: %s: the PLL could not be set\n", name);
		return false;
	}

	/* 5. the ClassH/boost settings from the device tree (cs35l41_codec_probe), and PCM from ASPRX1 */
	(void)cs35l40_write(addr, CS35L40_BSTCVRT_PEAK_CUR, 0x42);               /* 4100 mA: (4100-1600)/50 + 0x10 */
	(void)cs35l40_write(addr, CS35L40_NG_CFG, 0x3F66);                      /* hw ng sel 0x3f, delay 2, threshold 6 */
	(void)cs35l40_write(addr, CS35L40_CLASSH_CFG, 0x0B0405);                /* headroom 0xb, release 4, mem 5 */
	(void)cs35l40_write(addr, CS35L40_WKFET_CFG, 0x0110);                   /* wk-fet delay 4, threshold 1 */
	(void)cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, SRC_ASPRX1);

	/* 7. (563) the amplifier on, as the S9's cs35l41_main_amp_event does it: the pup patch, GLOBAL_EN, PCM from
	 * ASPRX1, the boost (BST_EN 2) and the amp, and OUT unmuted. No DSP: PCM comes from ASPRX1. */
	{
		static const uint32_t pup[][2] = {
			{ 0x00000040, 0x00000055 }, { 0x00000040, 0x000000AA }, { 0x00002084, 0x002F1AA0 },
			{ 0x00000040, 0x000000CC }, { 0x00000040, 0x00000033 },
		};

		for (i = 0; i < (int)(sizeof(pup) / sizeof(pup[0])); i++) {
			(void)cs35l40_write(addr, pup[i][0], pup[i][1]);
		}
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL1, GLOBAL_EN, GLOBAL_EN);
		(void)cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, SRC_ASPRX1);
		delay(1000);
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL2, 0x30u, 0x20u);      /* BST_EN = 2 */
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL2, AMP_EN, AMP_EN);
		(void)cs35l40_update(addr, CS35L40_AMP_OUT_MUTE, CS35L40_AMP_MUTE, 0);   /* unmute (bit4) */
		if (!right) {
			/* the receiver: vendor handset gain (Analog PCM Volume 4, digital -7 dB, HPF on) */
			(void)amp_volume(addr, CS35L40_RECEIVER_GAIN, CS35L40_RECEIVER_VOL_MEDIA);
		}
		{
			uint32_t p1 = 0, p2 = 0, vol = 0;

			(void)cs35l40_read(addr, CS35L40_PWR_CTRL1, &p1);
			(void)cs35l40_read(addr, CS35L40_PWR_CTRL2, &p2);
			(void)cs35l40_read(addr, CS35L40_AMP_DIG_VOL_CTRL, &vol);
			say("cs35l40: %s: on: PWR_CTRL1 %08x (GLOBAL_EN), PWR_CTRL2 %08x (BST_EN, AMP_EN), DIG_VOL %08x\n",
			    name, p1, p2, vol);
		}
	}

	/* 6. read back what matters */
	if (cs35l40_read(addr, CS35L40_SP_FORMAT, &v) == 0) {
		uint32_t pcm = 0, pll = 0, slot = 0;

		(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &pcm);
		(void)cs35l40_read(addr, CS35L40_PLL_CLK_CTRL, &pll);
		(void)cs35l40_read(addr, CS35L40_SP_FRAME_RX_SLOT, &slot);
		say("cs35l40: %s: SP_FORMAT %08x (DSP_A, slave, sclk inverted, 16-bit), RX_SLOT %08x (%s on slot %u), "
		    "PCM1_SRC %08x, PLL_CLK_CTRL %08x\n", name, v, slot, right ? "right" : "left", right ? 1 : 0, pcm, pll);
	}
	return true;
}

/* mute or unmute one amplifier's output stage (AMP_OUT_MUTE bit4); true if the I2C write went through */
static bool
amp_output(uint8_t addr, bool on)
{
	return cs35l40_update(addr, CS35L40_AMP_OUT_MUTE, CS35L40_AMP_MUTE,
	    on ? 0u : CS35L40_AMP_MUTE) == 0;
}

/*
 * The running output route: HAKIOS_OUTPUT_MEDIA (both amplifiers), HAKIOS_OUTPUT_RECEIVER (the
 * receiver 0x41 alone) or HAKIOS_OUTPUT_SPEAKER (0x40 alone, for speakerphone). Called from
 * kern.hakios.voice_* (hakios.audio.c); false if the amplifiers are not ready or the bus failed.
 */
bool
hakios_cs35l40_output(uint32_t output)
{
	bool bottom, receiver, ok;

	if (output > HAKIOS_OUTPUT_SPEAKER) {
		return false;
	}
	bottom = output != HAKIOS_OUTPUT_RECEIVER;
	receiver = output != HAKIOS_OUTPUT_SPEAKER;
	lck_mtx_lock(&cs35l40_lock);
	if (!amps_ready) {
		lck_mtx_unlock(&cs35l40_lock);
		return false;
	}
	ok = amp_output(0x40, bottom) && amp_output(0x41, receiver);
	if (ok) {
		uint16_t digital = output == HAKIOS_OUTPUT_RECEIVER ? CS35L40_RECEIVER_VOL_CALL :
		    CS35L40_RECEIVER_VOL_MEDIA;

		/* the receiver is always set to the vendor handset gain; calls get the call digital volume */
		ok = amp_volume(0x41, CS35L40_RECEIVER_GAIN, digital);
	}
	if (ok) {
		output_wanted = output;
	}
	lck_mtx_unlock(&cs35l40_lock);
	return ok;
}

static void
run(void)
{
	bool bot, rcv, bot_ok = false, rcv_ok = false;

	say("cs35l40: the speaker amplifiers, %u step%s\n", steps, steps == 1 ? "" : "s");
	gpio = ml_io_map(EXYNOS_GPIO_PERIC1_PA, 0x1000);
	if (!gpio) {
		say("cs35l40: PERIC1's GPIO could not be mapped\n");
		return;
	}
	if (!hakios_hsi2c_map(&bus, say)) {
		say("cs35l40: the bus could not be mapped\n");
		return;
	}
	if (bus.cmu) {
		*(volatile uint32_t *)(bus.cmu + 0x2030) |= (1u << 20) | (1u << 21);
		*(volatile uint32_t *)(bus.cmu + 0x3010) |= 3;
	}
	amp_reset(true);
	delay(30000);
	hakios_hsi2c_power(&bus);
	hakios_hsi2c_reset(&bus);
	delay(1000);
	bot = probe_one(0x40, "the bottom speaker (right)");
	rcv = probe_one(0x41, "the receiver (left)");
	say("cs35l40: the amplifiers: the bottom %s, the receiver %s\n", bot ? "answers" : "does NOT answer",
	    rcv ? "answers" : "does NOT answer");
	if (steps < 2) {
		return;
	}
	if (bot) {
		bot_ok = setup_one(0x40, true, "the bottom speaker (right)");
	}
	if (rcv) {
		rcv_ok = setup_one(0x41, false, "the receiver (left)");
	}
	lck_mtx_lock(&cs35l40_lock);
	amps_ready = bot_ok && rcv_ok;
	lck_mtx_unlock(&cs35l40_lock);
}

static void
cs35l40_thread(__unused void *arg, __unused wait_result_t result)
{
	delay(2500000);
	run();
	thread_terminate(current_thread());
}

#if __has_include(<vm/vm_kern_xnu.h>)
void
hakios_cs35l40_init(void)
#else
__startup_func
static void
cs35l40_init(void)
#endif
{
	thread_t thread;

	if (!PE_parse_boot_argn("cs35l40", &steps, sizeof(steps)) || steps == 0) {
		steps = 0;
		return;
	}
	if (kernel_thread_start(cs35l40_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#if !__has_include(<vm/vm_kern_xnu.h>)
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, cs35l40_init);
#endif
