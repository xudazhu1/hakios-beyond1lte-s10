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

#include "hakios.cs35l40_fw.h"
#include "hakios.cs35l40_otp.h"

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
#define  VPBR_EN                0x00001000u     /* bit12: vendor mixer_paths VPBR Enable */
#define CS35L40_VPBR_CFG        0x00006404u
#define CS35L40_VPBR_STATUS     0x0000640Cu
#define  VPBR_CFG_VENDOR        0x00005206u     /* release 5ms, wait 10ms, attack 2.5us, attack vol 1dB, max atten 2, thld1 2.687 */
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
#define  PCM_SOFT_RAMP_MASK      0x00000007u
#define  PCM_SOFT_RAMP_05MS      0x00000001u     /* vendor mixer_paths PCM Soft Ramp = .5ms */
#define CS35L40_CLASSH_CFG      0x00006800
#define CS35L40_WKFET_CFG       0x00006804
#define CS35L40_NG_CFG          0x00006808
#define CS35L40_AMP_GAIN_CTRL   0x00006C04
#define CS35L40_AMP_GAIN_PCM_MASK 0x000003E0u   /* Analog PCM Volume [9:5] (0.5 dB + 1 dB steps) */
#define CS35L40_AMP_GAIN_PCM_SHIFT 5
#define CS35L40_AMP_DIG_HPF     0x00008000u
#define CS35L40_AMP_DIG_VOL_MASK 0x0000BFF8u    /* HPF bit15 + AMP_VOL_PCM [13:3] */
#define CS35L40_RECEIVER_GAIN   4u              /* vendor handset Analog PCM Volume: 4 (4.5 dB) */
#define CS35L40_RECEIVER_VOL_MEDIA 0xBE40u      /* vendor Digital PCM Volume 761 (-7 dB) + HPF */
#define CS35L40_RECEIVER_VOL_CALL  0xBF20u      /* vendor Digital PCM Volume 789 (-3.5 dB) + HPF */
#define CS35L40_RECEIVER_VOL_DUAL  0xBF20u      /* media dual-speaker receiver: -3.5 dB + HPF with the left-channel crossover */
#define CS35L40_MEDIA_GAIN      17u             /* vendor gain-media-dual-speaker Analog PCM Volume: 17 (17.5 dB) */
#define CS35L40_MEDIA_VOL       0x8000u         /* vendor Digital PCM Volume 817 (0 dB) + HPF */
#define CS35L40_OTP_TRIM_30     0x00007418u
#define CS35L40_OTP_TRIM_31     0x0000741Cu
#define CS35L40_OTPID           0x00000010u
#define CS35L40_OTP_MEM0        0x00000400u
#define CS35L40_ASP_CONTROL4    0x00004854u
#define CS35L40_MIXER_NGATE_CH1_CFG 0x00012004u
#define CS35L40_MIXER_NGATE_CH2_CFG 0x00012008u
#define CS35L40_CAL_RDC_DEFAULT     8580u
#define CS35L40_CAL_AMBIENT_DEFAULT 23u
#define CS35L40_CAL_STATUS_DEFAULT  1u
#define CS35L40_CAL_CHECKSUM_DEFAULT (CS35L40_CAL_RDC_DEFAULT + CS35L40_CAL_STATUS_DEFAULT)

/* HALO DSP1 (cs35l41.h / cs_dsp.c): firmware windows, MPU, rates, mailbox */
#define CS35L40_DSP1_XMEM_PACK_0      0x02000000u
#define CS35L40_DSP1_XMEM_UNPACK24_0  0x02800000u
#define CS35L40_DSP1_YMEM_PACK_0      0x02C00000u
#define CS35L40_DSP1_YMEM_UNPACK24_0  0x03400000u
#define CS35L40_DSP1_PMEM_0           0x03800000u
#define CS35L40_DSP1_CTRL_BASE        0x02B80000u
#define CS35L40_DSP1_CCM_CORE_CTRL    0x02BC1000u
#define  HALO_CORE_EN                 0x00000001u
#define CS35L40_DSP1_SYS_ID           0x025E0000u
#define CS35L40_DSP_CLK_CTRL          0x00002C08u
#define CS35L40_DSP1_RX1_RATE         0x02B80080u
#define CS35L40_DSP1_TX1_RATE         0x02B80280u
#define  DSP_RATE_MASK                0x0000001Fu
#define CS35L40_DSP1_RX1_SRC          0x00004C40u
#define CS35L40_DSP1_RX2_SRC          0x00004C44u
#define CS35L40_DSP1_RX3_SRC          0x00004C48u
#define CS35L40_DSP1_RX4_SRC          0x00004C4Cu
#define CS35L40_DSP1_RX5_SRC          0x00004C50u
#define CS35L40_DSP1_RX6_SRC          0x00004C54u
#define CS35L40_DSP1_RX7_SRC          0x00004C58u
#define CS35L40_DSP1_RX8_SRC          0x00004C5Cu
#define  INPUT_SRC_ASPRX1             0x08u
#define  INPUT_SRC_VMON               0x18u
#define  INPUT_SRC_IMON               0x19u
#define  INPUT_SRC_CLASSH             0x21u
#define  INPUT_SRC_VPMON              0x28u
#define  INPUT_SRC_TEMPMON            0x3Au
#define  INPUT_SRC_RSVD               0x3Bu
#define CS35L40_DAC_PCM1_SRC          0x00004C00u
#define  PCM_SRC_ASP                  0x08u
#define  PCM_SRC_DSP                  0x32u
#define CS35L40_DSP_MBOX_2            0x00013004u
#define CS35L40_DSP_VIRT1_MBOX_1      0x00013020u
#define  CSPL_MBOX_CMD_RESUME         2u
#define  CSPL_MBOX_STS_PAUSED         1u
#define CS35L40_IRQ1_STATUS2          0x00010014u
#define CS35L40_IRQ2_STATUS2          0x00010814u
#define CS35L40_IRQ2_MASK2            0x00010914u
#define  CSPL_MBOX_DRV_BIT            (1u << 20)    /* VIRT1 mailbox -> IRQ2_STATUS2 */
#define  CSPL_MBOX_FW_BIT             (1u << 21)    /* firmware ack -> IRQ1_STATUS2 */
#define CS35L40_HALO_STATE            0x02800050u
#define CS35L40_VIMON_SPKMON_RESYNC   0x00004100u
#define CS35L40_VPVBST_FS_SEL         0x00004400u
#define CS35L40_ASP_TX3_SRC           0x00004C28u
#define CS35L40_ASP_TX4_SRC           0x00004C2Cu
#define CS35L40_DSP1_XM_ACCEL_PL0_PRI 0x02BC2020u
#define CS35L40_DSP1_YM_ACCEL_PL0_PRI 0x02BC20E0u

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
static bool dsp_bot_ok, dsp_rcv_ok;     /* vendor speaker-protection firmware running on 0x40 / 0x41 */
static uint32_t trim30_amp[2], trim31_amp[2];    /* [0] bottom 0x40, [1] receiver 0x41: OTP trims for DSP path */
static uint32_t dsp_xm_base[2];                  /* [0] bottom 0x40, [1] receiver 0x41: CSPL algorithm XM base */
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
	    cs35l40_update(addr, CS35L40_AMP_DIG_VOL_CTRL, CS35L40_AMP_DIG_VOL_MASK, digital) == 0 &&
	    cs35l40_update(addr, CS35L40_AMP_DIG_VOL_CTRL, PCM_SOFT_RAMP_MASK, PCM_SOFT_RAMP_05MS) == 0;
}

static uint32_t
otp_mask(unsigned int high, unsigned int low)
{
	unsigned int bits = high - low + 1u;

	if (bits >= 32u) {
		return 0xffffffffu;
	}
	return ((1u << bits) - 1u) << low;
}

/* Stock cs35l41_otp_unpack(): the test key opens OTP/trim registers; unpack the packed OTP words into trims. */
static bool
otp_unpack(uint8_t addr, const char *name, uint32_t *trim30, uint32_t *trim31)
{
	const struct cs35l40_otp_ele *map;
	uint32_t otp[32], otp_id = 0, i, n;
	int bit_offset = 16, array_offset = 2;

	if (cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x00005555) != 0 ||
	    cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x0000AAAA) != 0 ||
	    cs35l40_read(addr, CS35L40_OTPID, &otp_id) != 0) {
		say("cs35l40: %s: OTP unlock/ID read failed\n", name);
		return false;
	}
	for (i = 0; i < 32; i++) {
		if (cs35l40_read(addr, CS35L40_OTP_MEM0 + i * 4u, &otp[i]) != 0) {
			say("cs35l40: %s: OTP word %u read failed\n", name, i);
			goto out_lock;
		}
	}
	if ((otp[1] & 0xfffffffeu) != 0x00001500u || (otp[2] & 0x0000ffffu) != 0x00000300u) {
		say("cs35l40: %s: OTP header unexpected %08x %08x (id %u)\n", name, otp[1], otp[2], otp_id);
		goto out_lock;
	}
	if (otp_id == 0x01u) {
		map = otp_map_1;
		n = 99;
	} else if (otp_id == 0x02u || otp_id == 0x03u) {
		map = otp_map_2;
		n = 99;
	} else {
		say("cs35l40: %s: OTP ID %u has no packing map\n", name, otp_id);
		goto out_lock;
	}
	for (i = 0; i < n; i++) {
		uint32_t otp_val, mask;

		if (bit_offset + (int)map[i].size - 1 >= 32) {
			otp_val = (otp[array_offset] & otp_mask(31, (unsigned int)bit_offset)) >> bit_offset;
			otp_val |= (otp[++array_offset] & otp_mask((unsigned int)(bit_offset + (int)map[i].size - 33), 0)) <<
			    (32u - (unsigned int)bit_offset);
			bit_offset += (int)map[i].size - 32;
		} else {
			otp_val = (otp[array_offset] & otp_mask((unsigned int)(bit_offset + (int)map[i].size - 1),
			    (unsigned int)bit_offset)) >> bit_offset;
			bit_offset += (int)map[i].size;
		}
		if (bit_offset == 32) {
			bit_offset = 0;
			array_offset++;
		}
		if (map[i].reg != 0) {
			mask = otp_mask((unsigned int)map[i].shift + (unsigned int)map[i].size - 1u, (unsigned int)map[i].shift);
			if (cs35l40_update(addr, map[i].reg, mask, otp_val << map[i].shift) != 0) {
				say("cs35l40: %s: OTP trim write %08x failed\n", name, map[i].reg);
				goto out_lock;
			}
		}
	}
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x0000CCCC);
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x00003333);
	(void)cs35l40_read(addr, CS35L40_OTP_TRIM_30, trim30);
	(void)cs35l40_read(addr, CS35L40_OTP_TRIM_31, trim31);
	say("cs35l40: %s: OTP id %u unpacked, TRIM_30 %08x TRIM_31 %08x\n", name, otp_id, *trim30, *trim31);
	return true;

out_lock:
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x0000CCCC);
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x00003333);
	return false;
}

/* Stock cs35l41_cap_trim(false): restoring the OTP Class-D trims when PCM comes from the DSP. */
static void
cap_trim_dsp(uint8_t addr, bool right)
{
	unsigned int idx = right ? 0u : 1u;

	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x00005555);
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x0000AAAA);
	(void)cs35l40_write(addr, CS35L40_OTP_TRIM_30, trim30_amp[idx]);
	(void)cs35l40_write(addr, CS35L40_OTP_TRIM_31, trim31_amp[idx]);
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x0000CCCC);
	(void)cs35l40_write(addr, CS35L40_TEST_KEY_CTL, 0x00003333);
}

static uint16_t
le16(const unsigned char *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/*
 * A raw firmware write: the 32-bit register address followed by whole 32-bit big-endian
 * register values, which the amplifier's auto-increment interface writes to consecutive
 * registers (step 4 bytes) -- the same transfer cs_dsp's regmap_raw_write makes.
 */
static bool
write_block(uint8_t addr, uint32_t reg, const unsigned char *data, uint32_t len)
{
	unsigned char buf[4 + 128];
	uint32_t done = 0;

	if ((len & 3u) != 0) {
		return false;
	}
	while (done < len) {
		uint32_t chunk = len - done;

		if (chunk > 128) {
			chunk = 128;
		}
		buf[0] = (unsigned char)(reg >> 24);
		buf[1] = (unsigned char)(reg >> 16);
		buf[2] = (unsigned char)(reg >> 8);
		buf[3] = (unsigned char)reg;
		memcpy(buf + 4, data + done, chunk);
		if (hakios_hsi2c_message(&bus, addr, false, buf, chunk + 4, true) != 0) {
			return false;
		}
		reg += chunk;
		done += chunk;
	}
	return true;
}

struct dsp_fw {
	const unsigned char *wmfw;
	uint32_t wmfw_len;
	const unsigned char *bin;
	uint32_t bin_len;
};

static const struct dsp_fw dsp_fw_rcv = {
	cs35l40_wmfw, (uint32_t)sizeof(cs35l40_wmfw), cs35l40_rcv_bin, (uint32_t)sizeof(cs35l40_rcv_bin)
};
static const struct dsp_fw dsp_fw_bot = {
	cs35l40_wmfw, (uint32_t)sizeof(cs35l40_wmfw), cs35l40_bot_bin, (uint32_t)sizeof(cs35l40_bot_bin)
};

/* Load one HALO WMFW into XM/YM/PM and read its identity and algorithm 0xCD bases back from XM. */
static bool
dsp_load_wmfw(uint8_t addr, const struct dsp_fw *fw, const char *name, uint32_t *alg_xm_base, uint32_t *alg_ym_base)
{
	const unsigned char *p = fw->wmfw;
	uint32_t len = fw->wmfw_len, pos = 40, i;
	uint32_t xm_words, ym_words, pm_words;
	uint32_t w[16];

	if (len < 40 || memcmp(p, "WMFW", 4) != 0 || le32(p + 4) != 40 || p[8] != 0 || p[9] != 3 ||
	    p[10] != 4 || p[11] != 3) {
		say("cs35l40: %s: DSP wmfw is not HALO format 3\n", name);
		return false;
	}
	xm_words = le32(p + 12);
	ym_words = le32(p + 16);
	pm_words = le32(p + 20);
	if (xm_words == 0 || xm_words > 4096 || ym_words == 0 || ym_words > 2048 || pm_words == 0 || pm_words > 5115 ||
	    le32(p + 24) != 0) {
		say("cs35l40: %s: DSP wmfw bad sizes %u/%u/%u/%u\n", name, xm_words, ym_words, pm_words, le32(p + 24));
		return false;
	}
	while (pos < len) {
		uint32_t off, type, words, rlen, reg;

		if (len - pos < 8) {
			say("cs35l40: %s: DSP wmfw truncated at %u\n", name, pos);
			return false;
		}
		off = le32(p + pos);
		type = off >> 24;
		words = off & 0xffffffu;
		rlen = le32(p + pos + 4);
		if (rlen > len - pos - 8) {
			say("cs35l40: %s: DSP wmfw region overflow at %u\n", name, pos);
			return false;
		}
		switch (type) {
		case 0x11: /* WMFW_HALO_XM_PACKED */
			reg = CS35L40_DSP1_XMEM_PACK_0 + ((words * 3u) & ~3u);
			if (!write_block(addr, reg, p + pos + 8, rlen)) {
				say("cs35l40: %s: DSP XM write failed at %08x (%u)\n", name, reg, rlen);
				return false;
			}
			break;
		case 0x12: /* WMFW_HALO_YM_PACKED */
			reg = CS35L40_DSP1_YMEM_PACK_0 + ((words * 3u) & ~3u);
			if (!write_block(addr, reg, p + pos + 8, rlen)) {
				say("cs35l40: %s: DSP YM write failed at %08x (%u)\n", name, reg, rlen);
				return false;
			}
			break;
		case 0x10: /* WMFW_HALO_PM_PACKED */
			reg = CS35L40_DSP1_PMEM_0 + words * 5u;
			if (!write_block(addr, reg, p + pos + 8, rlen)) {
				say("cs35l40: %s: DSP PM write failed at %08x (%u)\n", name, reg, rlen);
				return false;
			}
			break;
		case 0xf2: /* algorithm/control metadata */
		case 0xfe:
		case 0xff:
		case 0xfc:
			break;
		default:
			say("cs35l40: %s: DSP wmfw unknown region %02x at %u\n", name, type, pos);
			return false;
		}
		pos += 8 + rlen;
	}
	if (pos != len) {
		say("cs35l40: %s: DSP wmfw length mismatch %u/%u\n", name, pos, len);
		return false;
	}

	/* The HALO core reads its XM header back from the unpacked-24 window: 10-word id + one 6-word alg. */
	for (i = 0; i < 16; i++) {
		if (cs35l40_read(addr, CS35L40_DSP1_XMEM_UNPACK24_0 + i * 4u, &w[i]) != 0) {
			say("cs35l40: %s: DSP XM identity read failed at word %u\n", name, i);
			return false;
		}
	}
	if (w[0] != 0x00040000u || w[1] != 0x00030000u || w[2] != 2u || w[3] != 0x000400a4u || w[4] != 1u ||
	    w[9] != 1u || w[10] != 0x000000cdu || w[11] != 0x00120000u) {
		say("cs35l40: %s: DSP halo header unexpected: %08x %08x %08x %08x %08x / %u alg %08x %08x\n",
		    name, w[0], w[1], w[2], w[3], w[4], w[9], w[10], w[11]);
		return false;
	}
	if (w[12] + w[13] > xm_words || w[14] + w[15] > ym_words) {
		say("cs35l40: %s: DSP alg bounds wrong: xm %u+%u/%u ym %u+%u/%u\n",
		    name, w[12], w[13], xm_words, w[14], w[15], ym_words);
		return false;
	}
	*alg_xm_base = w[12];
	*alg_ym_base = w[14];
	return true;
}

/* Load a WMDR coefficient file into algorithm 0xCD's YM (unpacked-24 and packed aliases). */
static bool
dsp_load_bin(uint8_t addr, const struct dsp_fw *fw, const char *name, uint32_t alg_ym_base)
{
	const unsigned char *p = fw->bin;
	uint32_t len = fw->bin_len, pos;

	if (len < 16 || memcmp(p, "WMDR", 4) != 0 || le32(p + 4) < 16 || le32(p + 4) > len || p[11] != 1) {
		say("cs35l40: %s: DSP WMDR header invalid\n", name);
		return false;
	}
	pos = le32(p + 4);
	while (pos < len) {
		uint16_t offset, type;
		uint32_t id, ver, blen, reg = 0;

		if (len - pos < 20) {
			say("cs35l40: %s: DSP WMDR truncated at %u\n", name, pos);
			return false;
		}
		offset = le16(p + pos);
		type = le16(p + pos + 2);
		id = le32(p + pos + 4);
		ver = le32(p + pos + 8);
		blen = le32(p + pos + 16);
		if (blen > len - pos - 20) {
			say("cs35l40: %s: DSP WMDR block overflow at %u\n", name, pos);
			return false;
		}
		switch (type) {
		case 0x0006: /* WMFW_ADSP2_YM, unpacked-24 window */
		case 0x0012: /* WMFW_HALO_YM_PACKED */
			if (id != 0x000000cdu || (ver >> 8) != 0x00120000u || le32(p + pos + 12) != 0) {
				say("cs35l40: %s: DSP WMDR unexpected alg %08x ver %08x rate %u\n",
				    name, id, ver, le32(p + pos + 12));
				return false;
			}
			if (type == 0x0006) {
				reg = CS35L40_DSP1_YMEM_UNPACK24_0 + alg_ym_base * 4u + offset;
			} else {
				reg = ((CS35L40_DSP1_YMEM_PACK_0 + alg_ym_base * 3u) & ~3u) + offset;
			}
			break;
		case 0xfe00: /* name */
		case 0xff00: /* info */
		case 0xfc00: /* metadata */
			break;
		default:
			say("cs35l40: %s: DSP WMDR unknown block type %04x at %u\n", name, type, pos);
			return false;
		}
		if (reg != 0 && !write_block(addr, reg, p + pos + 20, blen)) {
			say("cs35l40: %s: DSP YM coefficient write failed at %08x (%u)\n", name, reg, blen);
			return false;
		}
		pos += 20u + ((blen + 3u) & ~3u);
	}
	if (pos != len) {
		say("cs35l40: %s: DSP WMDR length mismatch %u/%u\n", name, pos, len);
		return false;
	}
	return true;
}

static void
dsp_verify_bin(uint8_t addr, bool right, const char *name, uint32_t alg_ym_base)
{
	uint32_t word = (((alg_ym_base * 3u) & ~3u) + 12u) / 3u;      /* packed YM block starts at register +0x24 = word 12 */
	uint32_t p = CS35L40_DSP1_YMEM_UNPACK24_0 + word * 4u;
	uint32_t u8 = 0, k0 = 0, k100 = 0, k130 = 0, klast = 0, t0 = 0, t1 = 0, t2 = 0;
	uint32_t e130 = right ? 0x00000074u : 0x00ffff52u;
	bool ok;

	(void)cs35l40_read(addr, CS35L40_DSP1_YMEM_UNPACK24_0 + alg_ym_base * 4u + 8u, &u8);
	(void)cs35l40_read(addr, p, &k0);
	(void)cs35l40_read(addr, p + 100u * 4u, &k100);
	(void)cs35l40_read(addr, p + 130u * 4u, &k130);
	(void)cs35l40_read(addr, p + 1355u * 4u, &klast);
	(void)cs35l40_read(addr, CS35L40_DSP1_YMEM_UNPACK24_0 + alg_ym_base * 4u + 0x153cu, &t0);
	(void)cs35l40_read(addr, CS35L40_DSP1_YMEM_UNPACK24_0 + alg_ym_base * 4u + 0x1540u, &t1);
	(void)cs35l40_read(addr, CS35L40_DSP1_YMEM_UNPACK24_0 + alg_ym_base * 4u + 0x1544u, &t2);
	ok = (u8 & 0xffffffu) == 0x54fu && (k0 & 0xffffffu) == 0x4u && (k100 & 0xffffffu) == 0x8u &&
	    (k130 & 0xffffffu) == e130 && (klast & 0xffffffu) == 0xau && (t0 & 0xffffffu) == 0x6u &&
	    (t1 & 0xffffffu) == 0xffffffu && (t2 & 0xffffffu) == 0u;
	say("cs35l40: %s: YM check %s: word11 %x(%x) k0 %x k100 %x k130 %x(%x) k1355 %x tail %x/%x/%x\n",
	    name, ok ? "OK" : "MISMATCH", u8 & 0xffffffu, 0x54fu, k0 & 0xffffffu, k100 & 0xffffffu,
	    k130 & 0xffffffu, e130, klast & 0xffffffu, t0 & 0xffffffu, t1 & 0xffffffu, t2 & 0xffffffu);
}

/* Stock cirrus_cal_apply_*(): after the core starts, write CAL_RDC 8580, CAL_AMBIENT 23, CAL_STATUS 1, CAL_CHECKSUM 8581. */
static bool
dsp_write_cal(uint8_t addr, uint32_t alg_xm_base, const char *name, uint32_t *cal)
{
	uint32_t base = CS35L40_DSP1_XMEM_UNPACK24_0 + alg_xm_base * 4u;
	uint32_t r = 0, a = 0, s = 0, c = 0;

	if (cs35l40_write(addr, base + 6u * 4u, CS35L40_CAL_RDC_DEFAULT) != 0 ||
	    cs35l40_write(addr, base + 7u * 4u, CS35L40_CAL_AMBIENT_DEFAULT) != 0 ||
	    cs35l40_write(addr, base + 8u * 4u, CS35L40_CAL_STATUS_DEFAULT) != 0 ||
	    cs35l40_write(addr, base + 9u * 4u, CS35L40_CAL_CHECKSUM_DEFAULT) != 0) {
		say("cs35l40: %s: DSP calibration control write failed\n", name);
		return false;
	}
	(void)cs35l40_read(addr, base + 6u * 4u, &r);
	(void)cs35l40_read(addr, base + 7u * 4u, &a);
	(void)cs35l40_read(addr, base + 8u * 4u, &s);
	(void)cs35l40_read(addr, base + 9u * 4u, &c);
	cal[0] = r;
	cal[1] = a;
	cal[2] = s;
	cal[3] = c;
	say("cs35l40: %s: CAL RDC %u ambient %u status %u checksum %u\n", name, r, a, s, c);
	return true;
}

static bool
dsp_lock_memory(uint8_t addr, const char *name)
{
	static const uint32_t mpu[][2] = {
		{ 0x43140, 0x00005555 }, { 0x43140, 0x0000AAAA },
		{ 0x43000, 0xffffffff }, { 0x43004, 0xffffffff }, { 0x43008, 0xffffffff }, { 0x4300C, 0xffffffff }, { 0x43014, 0xffffffff },
		{ 0x43018, 0xffffffff }, { 0x4301C, 0xffffffff }, { 0x43020, 0xffffffff }, { 0x43024, 0xffffffff }, { 0x4302C, 0xffffffff },
		{ 0x43030, 0xffffffff }, { 0x43034, 0xffffffff }, { 0x43038, 0xffffffff }, { 0x4303C, 0xffffffff }, { 0x43044, 0xffffffff },
		{ 0x43048, 0xffffffff }, { 0x4304C, 0xffffffff }, { 0x43050, 0xffffffff }, { 0x43054, 0xffffffff }, { 0x4305C, 0xffffffff },
		{ 0x43140, 0x00000000 },
	};
	uint32_t i;

	for (i = 0; i < sizeof(mpu) / sizeof(mpu[0]); i++) {
		if (cs35l40_write(addr, CS35L40_DSP1_CTRL_BASE + mpu[i][0], mpu[i][1]) != 0) {
			say("cs35l40: %s: DSP MPU write failed at %08x\n", name, CS35L40_DSP1_CTRL_BASE + mpu[i][0]);
			return false;
		}
	}
	return true;
}

/* Stock wm_halo_event: 48 kHz on all DSP RX/TX rate slots, MPU configuration, then HALO core enable. */
static bool
dsp_enable_core(uint8_t addr, const char *name, uint32_t *core_ctrl)
{
	uint32_t i, v = 0;

	for (i = 0; i < 8; i++) {
		if (cs35l40_update(addr, CS35L40_DSP1_RX1_RATE + i * 8u, DSP_RATE_MASK, 1u) != 0 ||
		    cs35l40_update(addr, CS35L40_DSP1_TX1_RATE + i * 8u, DSP_RATE_MASK, 1u) != 0) {
			say("cs35l40: %s: DSP rate setup failed\n", name);
			return false;
		}
	}
	if (!dsp_lock_memory(addr, name)) {
		return false;
	}
	if (cs35l40_update(addr, CS35L40_DSP1_CCM_CORE_CTRL, HALO_CORE_EN, HALO_CORE_EN) != 0) {
		say("cs35l40: %s: DSP core enable failed\n", name);
		return false;
	}
	(void)cs35l40_read(addr, CS35L40_DSP1_CCM_CORE_CTRL, &v);
	*core_ctrl = v;
	return true;
}

/* Stock cs35l41_main_amp_event(): send CSPL RESUME after GLOBAL_EN, wait for the FW ack, then check MBOX status. */
static bool
cspl_resume(uint8_t addr, const char *name)
{
	uint32_t i, ack = 0, sts = 0xffffffffu;
	bool got_ack = false;

	(void)cs35l40_write(addr, CS35L40_IRQ2_STATUS2, CSPL_MBOX_DRV_BIT);
	(void)cs35l40_write(addr, CS35L40_IRQ1_STATUS2, CSPL_MBOX_FW_BIT);
	(void)cs35l40_update(addr, CS35L40_IRQ2_MASK2, CSPL_MBOX_DRV_BIT, 0);
	if (cs35l40_write(addr, CS35L40_DSP_VIRT1_MBOX_1, CSPL_MBOX_CMD_RESUME) != 0) {
		say("cs35l40: %s: CSPL RESUME write failed\n", name);
		return false;
	}
	for (i = 0; i < 5; i++) {
		delay(1000);
		if (cs35l40_read(addr, CS35L40_IRQ1_STATUS2, &ack) == 0 && (ack & CSPL_MBOX_FW_BIT)) {
			got_ack = true;
			(void)cs35l40_write(addr, CS35L40_IRQ1_STATUS2, CSPL_MBOX_FW_BIT);
			break;
		}
	}
	(void)cs35l40_update(addr, CS35L40_IRQ2_MASK2, CSPL_MBOX_DRV_BIT, CSPL_MBOX_DRV_BIT);
	(void)cs35l40_read(addr, CS35L40_DSP_MBOX_2, &sts);
	say("cs35l40: %s: CSPL RESUME ack %s (IRQ1_STATUS2 %08x), MBOX status %08x\n", name,
	    got_ack ? "yes" : "NO", ack, sts);
	return got_ack && sts == 0;
}

/* Load the vendor spk-prot firmware, start the core, apply stock CAL/trims and route PCM from the DSP. */
static bool
dsp_boot(uint8_t addr, bool right, const char *name)
{
	const struct dsp_fw *fw = right ? &dsp_fw_bot : &dsp_fw_rcv;
	uint32_t clk = 0, sysid = 0, alg_xm_base = 0, alg_ym_base = 0, ccm = 0;
	uint32_t cal[4] = { 0, 0, 0, 0 };
	uint32_t enable = 0, state = 0, halo = 0, mbox = 0, pcm_set = 0, pcm_cap = 0;

	if (cs35l40_write(addr, CS35L40_DSP1_CCM_CORE_CTRL, 0) != 0) {
		say("cs35l40: %s: DSP core disable write failed\n", name);
		return false;
	}
	if (cs35l40_write(addr, CS35L40_DSP1_RX1_SRC, INPUT_SRC_ASPRX1) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX2_SRC, INPUT_SRC_ASPRX1) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX3_SRC, INPUT_SRC_VMON) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX4_SRC, INPUT_SRC_IMON) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX5_SRC, INPUT_SRC_VPMON) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX6_SRC, INPUT_SRC_CLASSH) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX7_SRC, INPUT_SRC_TEMPMON) != 0 ||
	    cs35l40_write(addr, CS35L40_DSP1_RX8_SRC, INPUT_SRC_RSVD) != 0) {
		say("cs35l40: %s: DSP RX source setup failed\n", name);
		return false;
	}
	(void)cs35l40_read(addr, CS35L40_DSP_CLK_CTRL, &clk);
	(void)cs35l40_read(addr, CS35L40_DSP1_SYS_ID, &sysid);
	if (!dsp_load_wmfw(addr, fw, name, &alg_xm_base, &alg_ym_base) ||
	    !dsp_load_bin(addr, fw, name, alg_ym_base)) {
		goto fail;
	}
	dsp_verify_bin(addr, right, name, alg_ym_base);
	if (!dsp_enable_core(addr, name, &ccm)) {
		goto fail;
	}
	if (!dsp_write_cal(addr, alg_xm_base, name, cal)) {
		goto fail;
	}
	if (cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, PCM_SRC_DSP) != 0) {
		say("cs35l40: %s: DSP PCM source switch failed\n", name);
		goto fail;
	}
	(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &pcm_set);
	cap_trim_dsp(addr, right);
	(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &pcm_cap);
	(void)cs35l40_read(addr, CS35L40_DSP1_XMEM_UNPACK24_0 + alg_xm_base * 4u, &enable);
	(void)cs35l40_read(addr, CS35L40_DSP1_XMEM_UNPACK24_0 + (alg_xm_base + 2u) * 4u, &state);
	(void)cs35l40_read(addr, CS35L40_HALO_STATE, &halo);
	(void)cs35l40_read(addr, CS35L40_DSP_MBOX_2, &mbox);
	(void)cs35l40_read(addr, CS35L40_DSP1_CCM_CORE_CTRL, &ccm);
	say("cs35l40: %s: DSP prepared: alg %x/%x/%x cal %u/%u/%u/%u ccm %08x clk %08x sysid %08x "
	    "CSPL_ENABLE %08x STATE %08x HALO_STATE %08x MBOX %08x PCM1_SRC set %08x cap %08x\n",
	    name, 0xcd, alg_xm_base, alg_ym_base, cal[0], cal[1], cal[2], cal[3], ccm, clk, sysid,
	    enable & 0xffffffu, state & 0xffffffu, halo & 0xffffffu, mbox, pcm_set, pcm_cap);
	dsp_xm_base[right ? 0 : 1] = alg_xm_base;
	return true;
fail:
	(void)cs35l40_write(addr, CS35L40_DSP1_CCM_CORE_CTRL, 0);
	(void)cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, PCM_SRC_ASP);
	say("cs35l40: %s: DSP protection NOT running (clk %08x sysid %08x)\n", name, clk, sysid);
	return false;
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
	{ CS35L40_TEST_KEY_CTL, 0x00005555 }, { CS35L40_TEST_KEY_CTL, 0x0000AAAA },
	{ 0x00003854, 0x05180240 }, { CS35L40_VIMON_SPKMON_RESYNC, 0x00000000 },
	{ 0x00004310, 0x00000000 }, { CS35L40_VPVBST_FS_SEL, 0x00000000 },
	{ CS35L40_OTP_TRIM_30, 0x9091A1C8 }, { 0x00003014, 0x0200EE0E },
	{ CS35L40_BSTCVRT_DCM_CTRL, 0x00000051 }, { 0x00000054, 0x00000004 },
	{ 0x00010318, 0x00000000 }, { 0x00010B18, 0x00000000 },
	{ CS35L40_DSP1_XM_ACCEL_PL0_PRI, 0x00000000 }, { CS35L40_DSP1_YM_ACCEL_PL0_PRI, 0x00000000 },
	{ CS35L40_ASP_CONTROL4, 0x01010000 },
	{ CS35L40_TEST_KEY_CTL, 0x0000CCCC }, { CS35L40_TEST_KEY_CTL, 0x00003333 },
};

static bool
setup_one(uint8_t addr, bool right, const char *name)
{
	uint32_t v = 0;
	int i;
	bool dsp_ok;
	unsigned int idx = right ? 0u : 1u;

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

	/* 2b. stock cs35l41_otp_unpack(): unpack the chip OTP trims; TRIM_30/31 are restored on the DSP path */
	if (!otp_unpack(addr, name, &trim30_amp[idx], &trim31_amp[idx])) {
		(void)cs35l40_read(addr, CS35L40_OTP_TRIM_30, &trim30_amp[idx]);
		(void)cs35l40_read(addr, CS35L40_OTP_TRIM_31, &trim31_amp[idx]);
		say("cs35l40: %s: OTP unpack failed; trims stay %08x/%08x\n", name, trim30_amp[idx], trim31_amp[idx]);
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
	(void)cs35l40_write(addr, CS35L40_NG_CFG, 0x3F26);                      /* hw ng: sel 0x3f, delay 2, threshold 6 */
	(void)cs35l40_write(addr, CS35L40_MIXER_NGATE_CH1_CFG, 0x00010206);     /* DSP ng: enable, delay 2, threshold 6 */
	(void)cs35l40_write(addr, CS35L40_MIXER_NGATE_CH2_CFG, 0x00010206);
	(void)cs35l40_write(addr, CS35L40_CLASSH_CFG, 0x0B0405);                /* headroom 0xb, release 4, mem 5 */
	(void)cs35l40_write(addr, CS35L40_WKFET_CFG, 0x0110);                   /* wk-fet delay 4, threshold 1 */
	/* vendor mixer_paths defaults: hardware VPBR limiter and 0.5ms PCM soft ramp */
	(void)cs35l40_update(addr, CS35L40_PWR_CTRL3, VPBR_EN, VPBR_EN);
	(void)cs35l40_write(addr, CS35L40_VPBR_CFG, VPBR_CFG_VENDOR);
	/* stock DAPM keeps all five monitor ADCs feeding DSP1 on: VMON(12), IMON(13), VPMON(8), VBSTMON(9), TEMPMON(10) */
	(void)cs35l40_update(addr, CS35L40_PWR_CTRL2, 0x3700u, 0x3700u);
	(void)cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, SRC_ASPRX1);

	/* 6. the vendor speaker-protection firmware (cs35l40-rcv/bot-dsp1-spk-prot): load it into the HALO
	 * core, start the algorithm and route PCM from the DSP; on failure keep PCM on ASPRX1. */
	dsp_ok = dsp_boot(addr, right, name);
	if (right) {
		dsp_bot_ok = dsp_ok;
	} else {
		dsp_rcv_ok = dsp_ok;
	}

	/* 7. (563) the amplifier on, as the S9's cs35l41_main_amp_event does it: the pup patch, GLOBAL_EN,
	 * the boost (BST_EN 2) and the amp, and OUT unmuted; PCM is from the protection DSP or ASPRX1. */
	{
		static const uint32_t pup[][2] = {
			{ 0x00000040, 0x00000055 }, { 0x00000040, 0x000000AA }, { 0x00002084, 0x002F1AA0 },
			{ 0x00000040, 0x000000CC }, { 0x00000040, 0x00000033 },
		};
		uint32_t route = 0;

		for (i = 0; i < (int)(sizeof(pup) / sizeof(pup[0])); i++) {
			(void)cs35l40_write(addr, pup[i][0], pup[i][1]);
		}
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL1, GLOBAL_EN, GLOBAL_EN);
		delay(1000);
		if (dsp_ok) {
			/* stock order: mains amp GLOBAL_EN first, then mailbox RESUME with firmware ACK */
			(void)cspl_resume(addr, name);
			(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &route);
			say("cs35l40: %s: after RESUME PCM1_SRC %08x\n", name, route);
			/* cap_trim_dsp clears PCM1_SRC, so restore DSP routing before enabling the amp */
			(void)cs35l40_write(addr, CS35L40_DAC_PCM1_SRC, PCM_SRC_DSP);
			(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &route);
			say("cs35l40: %s: restored route before amp on: PCM1_SRC %08x\n", name, route);
		}
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL2, 0x30u, 0x20u);      /* BST_EN = 2 */
		(void)cs35l40_update(addr, CS35L40_PWR_CTRL2, AMP_EN, AMP_EN);
		(void)cs35l40_update(addr, CS35L40_AMP_OUT_MUTE, CS35L40_AMP_MUTE, 0);   /* unmute (bit4) */
		if (dsp_ok) {
			/* media dual-speaker: bottom 17/817 (0 dB), receiver 17/789 (-3.5 dB) with the receiver crossover */
			(void)amp_volume(addr, CS35L40_MEDIA_GAIN,
			    right ? CS35L40_MEDIA_VOL : CS35L40_RECEIVER_VOL_DUAL);
		} else if (!right) {
			/* no protection DSP: conservative receiver volume (vendor handset media) */
			(void)amp_volume(addr, CS35L40_RECEIVER_GAIN, CS35L40_RECEIVER_VOL_MEDIA);
		}
		{
			uint32_t p1 = 0, p2 = 0, p3 = 0, vol = 0, src = 0, vcfg = 0, vsts = 0, rx1 = 0, rx2 = 0;

			(void)cs35l40_read(addr, CS35L40_PWR_CTRL1, &p1);
			(void)cs35l40_read(addr, CS35L40_PWR_CTRL2, &p2);
			(void)cs35l40_read(addr, CS35L40_PWR_CTRL3, &p3);
			(void)cs35l40_read(addr, CS35L40_AMP_DIG_VOL_CTRL, &vol);
			(void)cs35l40_read(addr, CS35L40_DAC_PCM1_SRC, &src);
			(void)cs35l40_read(addr, CS35L40_VPBR_CFG, &vcfg);
			(void)cs35l40_read(addr, CS35L40_VPBR_STATUS, &vsts);
			(void)cs35l40_read(addr, CS35L40_DSP1_RX1_SRC, &rx1);
			(void)cs35l40_read(addr, CS35L40_DSP1_RX2_SRC, &rx2);
			say("cs35l40: %s: on: PWR_CTRL1 %08x (GLOBAL_EN), PWR_CTRL2 %08x (BST_EN, AMP_EN), "
			    "PWR_CTRL3 %08x (VPBR_EN), DIG_VOL %08x, PCM1_SRC %08x, VPBR_CFG %08x, VPBR_STS %08x, "
			    "DSP RX1/RX2 %08x/%08x\n", name, p1, p2, p3, vol, src, vcfg, vsts, rx1, rx2);
			{
				uint32_t rx3 = 0, rx4 = 0, rx5 = 0, rx6 = 0, rx7 = 0, rx8 = 0;

				(void)cs35l40_read(addr, CS35L40_DSP1_RX3_SRC, &rx3);
				(void)cs35l40_read(addr, CS35L40_DSP1_RX4_SRC, &rx4);
				(void)cs35l40_read(addr, CS35L40_DSP1_RX5_SRC, &rx5);
				(void)cs35l40_read(addr, CS35L40_DSP1_RX6_SRC, &rx6);
				(void)cs35l40_read(addr, CS35L40_DSP1_RX7_SRC, &rx7);
				(void)cs35l40_read(addr, CS35L40_DSP1_RX8_SRC, &rx8);
				say("cs35l40: %s: RXSRC %06x/%06x/%06x/%06x/%06x/%06x/%06x/%06x, PWR_CTRL2 now %08x\n",
				    name, rx1, rx2, rx3, rx4, rx5, rx6, rx7, rx8, p2);
			}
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
		if (dsp_bot_ok && dsp_rcv_ok) {
			/* with the vendor protection DSP running, use the vendor mixer_gains.xml values */
			if (output == HAKIOS_OUTPUT_MEDIA) {
				/* gain-media-dual-speaker: both AMP PCM Gain 17; bottom 0 dB, receiver -3.5 dB + crossover */
				ok = amp_volume(0x40, CS35L40_MEDIA_GAIN, CS35L40_MEDIA_VOL) &&
				    amp_volume(0x41, CS35L40_MEDIA_GAIN, CS35L40_RECEIVER_VOL_DUAL);
			} else if (output == HAKIOS_OUTPUT_RECEIVER) {
				/* gain-incall/volte-cp-handset: Left AMP PCM Gain 4, Digital PCM Volume 789 (-3.5 dB) */
				ok = amp_volume(0x41, CS35L40_RECEIVER_GAIN, CS35L40_RECEIVER_VOL_CALL);
			} else {
				/* gain-media-speaker: Right AMP PCM Gain 17, Digital PCM Volume 817 (0 dB) */
				ok = amp_volume(0x40, CS35L40_MEDIA_GAIN, CS35L40_MEDIA_VOL);
			}
		} else {
			uint16_t digital = output == HAKIOS_OUTPUT_RECEIVER ? CS35L40_RECEIVER_VOL_CALL :
			    CS35L40_RECEIVER_VOL_MEDIA;

			/* without protection firmware fall back to the conservative receiver volume (handset media) */
			ok = amp_volume(0x41, CS35L40_RECEIVER_GAIN, digital);
		}
	}
	if (ok) {
		output_wanted = output;
	}
	lck_mtx_unlock(&cs35l40_lock);
	return ok;
}

/* true while the media dual-speaker route is active: the receiver left-channel crossover applies */
bool
hakios_cs35l40_dual_media(void)
{
	return output_wanted == HAKIOS_OUTPUT_MEDIA;
}

/* Read the running CSPL algorithm's internal XM state from both amplifiers (diagnostic). */
void
hakios_cs35l40_dump_cspl(const char *when)
{
	static const uint32_t offs[] = {
		0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x08, 0x0a,
		0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x91, 0x92,
	};
	uint32_t v[sizeof(offs) / sizeof(offs[0])];
	uint32_t halo = 0, mbox = 0, vsts = 0, misc = 0;
	int idx, i;

	lck_mtx_lock(&cs35l40_lock);
	for (idx = 0; idx < 2; idx++) {
		uint8_t addr = idx == 0 ? 0x40 : 0x41;
		const char *name = idx == 0 ? "bottom" : "receiver";
		bool ready = idx == 0 ? dsp_bot_ok : dsp_rcv_ok;
		uint32_t base;

		if (!ready) {
			continue;
		}
		base = CS35L40_DSP1_XMEM_UNPACK24_0 + dsp_xm_base[idx] * 4u;
		for (i = 0; i < (int)(sizeof(offs) / sizeof(offs[0])); i++) {
			v[i] = 0;
			(void)cs35l40_read(addr, base + offs[i] * 4u, &v[i]);
			v[i] &= 0xffffffu;
		}
		(void)cs35l40_read(addr, CS35L40_HALO_STATE, &halo);
		(void)cs35l40_read(addr, CS35L40_DSP_MBOX_2, &mbox);
		(void)cs35l40_read(addr, CS35L40_VPBR_STATUS, &vsts);
		(void)cs35l40_read(addr, CS35L40_PWR_CTRL2, &misc);
		say("cs35l40: %s: CSPL %s: en %x cmd %x st %x model %x temp %x gain %x cal %x/%x/%x "
		    "bd %x/%x/%x/%x/%x red %x pwr %x i %x v %x halo %x mbox %x vpbr %x ctl2 %x\n",
		    name, when, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8],
		    v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17],
		    halo & 0xffffffu, mbox & 0xffffffu, vsts & 0xffffffu, misc);
	}
	lck_mtx_unlock(&cs35l40_lock);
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
