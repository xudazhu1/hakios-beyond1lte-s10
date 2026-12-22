#define HAKIOS_SOC_FIXED
/*
 * The 9820's ABOX UAIF1 and RDMA0: the path from a buffer in the lower bank through SPUS/SIFS1 to the UAIF1's I2S pins,
 * where the Galaxy S10's two CS35L40s listen (bottom speaker on the right slot, earpiece on the left). The S10's device
 * tree (sound/uaif1) says format "dsp_a" and bitclock-inversion, codec <&cs35l40 0 &cs35l40 0>.
 *
 * 572 played a 500 Hz square wave and both speakers sounded: RDMA0 -> SPUS chain 0 -> SIFS1 -> UAIF1 works with ABOX's
 * CPU off (the S9's "bypass"), ABOX's SysMMU switched off and RDMA0 given a physical address in the lower bank.
 * 573 makes it quiet: -30 dBFS and 2 seconds, then RDMA0 stops.
 *
 * WHERE IT IS (beyond1lte.dts abox@18c50000; flexpmu_cal_local_exynos9820.h; cmucal-sfr.c):
 *   the domain   PMU 0x15860000: AUD_CONFIGURATION +0x1900 bit 0, AUD_STATUS +0x1904 bit 0 (not the S9's 0x4000/0x4004)
 *   the clocks   CMU_AUD 0x18c00000 (0x8000): PLL_CON0 +0x120 (M 45, P 1, S 0 -> 1179.648 MHz), DIV_CLK_AUD_AUDIF
 *                +0x1800 (11: 1179.648 / 12 = 98.304 MHz), DIV_CLK_AUD_UAIF1 +0x1830 (63: 98.304 / 64 = 1.536 MHz),
 *                MUX_CLK_AUD_UAIF1 +0x1010, GATE_BCLK_UAIF1 +0x2024, RSTNSYNC_CLK_AUD_UAIF1 +0x20a8, QCH ACLK +0x3020 and
 *                BCLK1 +0x3028 (cmucal-sfr.c); SYSREG_AUD 0x18c10000, MISC_CON +0x32c = 1 (abox.c abox_enable())
 *   the pins     GPIO_AUD 0x18c60000, bank gpb1 at +0x20: gpb1-0..3 (BCLK, LRCLK, SDI, SDO), function 2, pull down
 *   the UAIF     ABOX SFR 0x18c50000: UAIF1 CTRL0 +0x510, CTRL1 +0x514, STATUS +0x51c. CTRL0 MODE 2 (master), SPK_ENABLE
 *                bit 0; CTRL1 FORMAT [28:24] (0x9 = 16-bit stereo), BCLK_POLARITY 23, WS_MODE 22 (1 DSP_A), WS_POLAR 21,
 *                SLOT_MAX [20:18] (1), SBIT_MAX [17:12] (15), VALID_STR [11:6] and VALID_END [5:0] (15, 15 for DSP_A;
 *                abox_if.c abox_uaif_set_fmt/_hw_params).
 *   the ring     0xC1000000 in the lower bank (the device tree's abox-rmem window, outside XNU's RAM), write-combined
 *                through hakios_physmap_wc(); RDMA0 0x1000 (BUF_STR/END/OFFSET/STR_POINT, CTRL0, STATUS), SPUS chain 0
 *                at 0x0200 (RDMA0 in, SIFS1 out), ROUTE_CTRL0 [7:4] = 2 (UAIF1 from SIFS1).
 *
 * cs35l40_abox=N: 1 the 2 s tone (-30 dBFS) then silence; 2 iOS's sound (/dev/hakios-audio) through the same ring.
 * abox_mic=1: /dev/hakios-mic, the codec's DMIC1 (IN3L) through UAIF0 -> NSRC0 -> SIFM0 -> WDMA1 (with cs47l93=6:
 * MICVDD, MICBIAS1A, IN3L and AIF1 made by the codec's driver).
 */
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.log.h>
#include <sys/hakios.physmap.h>
#include <sys/hakios.xnu.h>
#include <sys/systm.h>
#include <IOKit/IOLib.h>
#include <arm/machine_routines.h>
#include <arm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>

#define PMU_PA                  0x15860000UL
#define PMU_AUD_CONFIGURATION   0x1900
#define PMU_AUD_STATUS          0x1904

/* (572) the ring's address in the lower bank. The S10's device tree puts abox-rmem in 0xC0000000-0xDFFFFFFF
 * (beyond1lte.dts), its seclog_mem takes the first 512 KB, and nothing else of this port is below 0xCA000000 there
 * (framebuffer); XNU's RAM is the bank at 0x880000000, so none of this is the kernel's. */
#define ABOX_BUF_PA             0xC1000000UL

#define CMU_AUD_PA              0x18c00000UL
#define CMU_PLL_CON0            0x0120
#define  PLL_MUX_SEL            (1u << 4)
#define  PLL_STABLE             (1u << 29)
#define  PLL_ENABLE             (1u << 31)
#define CMU_DIV_AUDIF           0x1800
#define CMU_DIV_UAIF1           0x1830
#define CMU_MUX_UAIF1           0x1010
#define CMU_GATE_BCLK_UAIF1     0x2024
#define CMU_GATE_RSTN_UAIF1     0x20A8
#define CMU_QCH_ACLK            0x3020
#define CMU_QCH_BCLK1           0x3028

#define SYSREG_AUD_PA           0x18c10000UL
#define SYSREG_MISC_CON         0x0504   /* abox_soc.h: 0x504 on the 9820, 0x32c on the S9 */

#define ABOX_SFR_PA             0x18c50000UL
#define UAIF1_CTRL0             (0x0500 + 0x10)
#define UAIF1_CTRL1             (0x0504 + 0x10)
#define UAIF1_STATUS            (0x050C + 0x10)

#define GPIO_AUD_PA             0x18c60000UL
#define GPB1                    0x20

#define UAIF_MODE_MASTER        (1u << 2)
#define UAIF_SPK_ENABLE         (1u << 0)
#define UAIF_WS_DSP_A           (1u << 22)

static uint32_t steps;
static vm_offset_t g_cmu, g_gpio, g_abox;      /* the blocks the capture uses too */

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

/* one SMC to EL3 (through Carbon at EL2), as the S9's ABOX driver does: x0 back */
static uint64_t
smc(uint64_t function, uint64_t first, uint64_t second, uint64_t third)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = first;
	register uint64_t x2 __asm__("x2") = second;
	register uint64_t x3 __asm__("x3") = third;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

/* ---- the microphone: UAIF0 -> NSRC0 -> SIFM0 -> WDMA1, to /dev/hakios-mic (abox_mic=1) --------------------------- */

/*
 * The S10's capture path, from the 9820 kernel's own ABOX (abox_soc.h, ABOX IP 2.0.1):
 *   UAIF0 at 0x18c50500, the codec's link (the S10's sound node: uaif0 "i2s", codec <&cs47l93 0>). Its BCLK comes
 *   from DIV_CLK_AUD_UAIF0, CMU_AUD + 0x182c (not the S9's 0x1824), and is the same 98.304 MHz / 64 = 1.536 MHz as
 *   UAIF1's; its pins are gpb0-1..4 (function 2, pull down; the 9820's aud-i2s0-bus); CTRL0 is the master and takes
 *   the microphone's side (DATA_MODE 1, IRQ_MODE 0).
 *   ROUTE_CTRL1's NSRC0 field (bits 3:0) says 8 = UAIF0 (abox_cmpnt_v20.c's route table); SPUM_CTRL0's chain 0 has
 *   no ASRC and goes out to the WDMA (bits 4 and 7 clear); SIFM0 is flushed through SPUM_CTRL3 bit 0; NSRC0's sample
 *   bank (0x328, the same offset on 9820) gets 512 bytes when it reads 0, as RDMA0's does.
 *   WDMA1 is at 0x3100: ABOX 2.0 moved the WDMAs from 1.0's 0x2000 to 0x3000 (abox_soc.h), and with 2.0.1 the
 *   STATUS register is at +0x30 with the ring position in [27:16] (16 bytes a step) and the count in [11:0].
 * The ring is 64 KB in the lower bank at ABOX_BUF_PA + 0x20000, after RDMA0's 64 KB, mapped write-combined; ABOX's
 * SysMMU is off (run() did it), so WDMA1 writes that physical address itself.
 *
 * Made while Darwin's audio server has /dev/hakios-mic open and taken down when it closes, followed from the sink's
 * loop (one thread owns ABOX). The codec's side is cs47l93.c's steps 5 and 6 at boot.
 */
#define MIC_RING_PA             (ABOX_BUF_PA + 0x20000UL)
#define MIC_RING_BYTES          0x10000u
#define MIC_PERIOD_BYTES        0x1000u
#define MIC_FRAME_BYTES         4u      /* 16-bit, two slots */

#define CMU_DIV_UAIF0           0x182C  /* CMU_AUD: DIV_CLK_AUD_UAIF0 (9820) */
#define CMU_MUX_UAIF0           0x100C  /* CMU_AUD: MUX_CLK_AUD_UAIF0 (9820) */
#define CMU_QCH_BCLK0           0x3024  /* CMU_AUD: QCH_CON_ABOX_QCH_BCLK0 (9820; BCLK1 is 0x3028) */
#define GPB0                    0x0000  /* GPIO_AUD: the bank of UAIF0's pins */
#define UAIF0_CTRL0             (0x0500 + 0x00)
#define UAIF0_CTRL1             (0x0500 + 0x04)
#define UAIF0_STATUS            (0x0500 + 0x0C)
#define UAIF_MIC_ENABLE         (1u << 1)
#define UAIF_DATA_MODE          (1u << 4)
#define UAIF0_PINS_MASK         0xFFFF0u        /* gpb0-1..4 */
#define UAIF0_PINS_FUNC         0x22220u
#define UAIF0_PINS_PUD          0x11110u
#define ABOX_ROUTE_CTRL1        0x0044
#define ABOX_SPUM_CTRL0         0x0300
#define ABOX_SPUM_CTRL3         0x030C
#define ABOX_SPUM_SBANK_NSRC0   0x0328
#define ABOX_WDMA(n)            (0x3000 + 0x100 * (n))
#define W1(reg)                 (ABOX_WDMA(1) + (reg))
#define WDMA_CTRL0              0x00
#define WDMA_BUF_STR            0x08
#define WDMA_BUF_END            0x0C
#define WDMA_BUF_OFFSET         0x10
#define WDMA_STR_POINT          0x14
#define WDMA_VOL_FACTOR         0x18
#define WDMA_STATUS             0x30
#define WDMA_PROGRESS           (1u << 31)
#define SBANK_SIZE_MASK         (0xFFFu << 20)
#define SBANK_SIZE_SHIFT        20

static uint64_t now_us(void);                  /* below, in the sink's section */
static bool mic_wanted;                         /* abox_mic=1 */
static bool mic_live, mic_refused;              /* WDMA1 runs; it did not start: not again until iOS reopens */
static uint32_t mic_count;
static vm_offset_t mic_ring;
static uint32_t mic_last;                       /* how far into the ring the samples have been taken */
static uint64_t mic_frames, mic_began_us, mic_said_us;
static uint64_t mic_squares[2];
static uint32_t mic_peaks[2], mic_zeroes[2];
static uint32_t mic_channels = 1;               /* selected when the capture starts */
static uint32_t mic_active_source = HAKIOS_MIC_MAIN;
static int16_t mic_pcm[MIC_PERIOD_BYTES / MIC_FRAME_BYTES * 2];     /* mono samples or interleaved L/R */

static const char *
mic_source_name(uint32_t source)
{
	switch (source) {
	case HAKIOS_MIC_MAIN:        return "main";
	case HAKIOS_MIC_SECOND:      return "second";
	case HAKIOS_MIC_HEADSET:     return "headset";
	case HAKIOS_MIC_DUAL:        return "dual";
	case HAKIOS_MIC_DUAL_INVERT: return "dual-invert";
	default:                     return "?";
	}
}

static uint32_t
mic_isqrt(uint64_t v)
{
	uint64_t r = 0, bit = 1ull << 62;

	while (bit > v) {
		bit >>= 2;
	}
	while (bit != 0) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return (uint32_t)r;
}

static void
mic_stop(const char *why)
{
	uint32_t i;
	uint64_t squares;
	uint32_t divisor;

	if (!mic_live) {
		return;
	}
	mic_live = false;
	wr(g_abox, UAIF0_CTRL0, rd(g_abox, UAIF0_CTRL0) & ~UAIF_MIC_ENABLE);
	wr(g_abox, W1(WDMA_CTRL0), rd(g_abox, W1(WDMA_CTRL0)) & ~1u);
	for (i = 0; i < 100 && (rd(g_abox, W1(WDMA_STATUS)) & WDMA_PROGRESS); i++) {
		delay(1000);
	}
	squares = mic_squares[0] + (mic_channels == 2 ? mic_squares[1] : 0);
	divisor = mic_frames * mic_channels;
	if (mic_channels == 2) {
		say("cs35l40_abox: mic: %s: %s, 2 channels: L RMS %u peak %u zeros %u; R RMS %u peak %u zeros %u; "
		    "WDMA1 %s (STATUS %08x), UAIF0 STATUS %08x\n", why, mic_source_name(mic_active_source),
		    mic_frames ? mic_isqrt(mic_squares[0] / mic_frames) : 0, mic_peaks[0], mic_zeroes[0],
		    mic_frames ? mic_isqrt(mic_squares[1] / mic_frames) : 0, mic_peaks[1], mic_zeroes[1],
		    (rd(g_abox, W1(WDMA_STATUS)) & WDMA_PROGRESS) ? "has NOT stopped" : "stopped", rd(g_abox, W1(WDMA_STATUS)),
		    rd(g_abox, UAIF0_STATUS));
	} else {
		say("cs35l40_abox: mic: %s: %s, %llu.%02llu s heard (RMS %u, peak %u of 32768, %u samples exactly 0); "
		    "WDMA1 %s (STATUS %08x), UAIF0 STATUS %08x\n", why, mic_source_name(mic_active_source),
		    mic_frames / HAKIOS_AUDIO_RATE, mic_frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE,
		    divisor ? mic_isqrt(squares / divisor) : 0, mic_peaks[0], mic_zeroes[0],
		    (rd(g_abox, W1(WDMA_STATUS)) & WDMA_PROGRESS) ? "has NOT stopped" : "stopped", rd(g_abox, W1(WDMA_STATUS)),
		    rd(g_abox, UAIF0_STATUS));
	}
}

static bool
mic_start(void)
{
	uint32_t i, status = 0;
	uint64_t start = now_us();
	uint32_t v;

	mic_count++;
	mic_channels = hakios_audio_input_channels() == 2 ? 2 : 1;
	mic_active_source = hakios_audio_input_source();
	say("cs35l40_abox: mic: iOS listens (%u): source %s, %u channel(s): UAIF0 -> NSRC0 -> SIFM0 -> WDMA1, into /dev/hakios-mic\n",
	    mic_count, mic_source_name(mic_active_source), mic_channels);
	if (mic_ring == 0) {
		mic_ring = hakios_physmap_wc(MIC_RING_PA, MIC_RING_BYTES);
	}
	if (mic_ring == 0) {
		say("cs35l40_abox: mic: %08x could not be mapped for the ring\n", (uint32_t)MIC_RING_PA);
		return false;
	}
	for (i = 0; i < MIC_RING_BYTES / 8; i++) {
		((volatile uint64_t *)mic_ring)[i] = 0x5A5A5A5A5A5A5A5Aull;      /* what WDMA1 has not written reads so */
	}

	/* UAIF0's BCLK (the PLL and the AUDIF divider are the sink's, from 98.304 MHz), its gate and its reset (CMU_AUD
	 * 0x2020 and 0x20a4; UAIF1's are 0x2024 and 0x20a8, which the sink opens), its pins, as the master of an I2S of
	 * 2 x 16 bits taking the microphone's side */
	wr(g_cmu, CMU_DIV_UAIF0, 63);
	wr(g_cmu, CMU_MUX_UAIF0, 0);
	wr(g_cmu, 0x2020, rd(g_cmu, 0x2020) | (1u << 20) | (1u << 21));   /* GATE_ABOX_BCLK0: manual, on */
	wr(g_cmu, 0x20A4, rd(g_cmu, 0x20A4) | (1u << 20) | (1u << 21));   /* RSTNSYNC_CLK_AUD_UAIF0: manual, on */
	wr(g_cmu, CMU_QCH_BCLK0, rd(g_cmu, CMU_QCH_BCLK0) | 3);
	v = rd(g_gpio, GPB0);
	wr(g_gpio, GPB0, (v & ~UAIF0_PINS_MASK) | UAIF0_PINS_FUNC);
	wr(g_gpio, GPB0 + 8, (rd(g_gpio, GPB0 + 8) & ~UAIF0_PINS_MASK) | UAIF0_PINS_PUD);
	wr(g_abox, UAIF0_CTRL1, (0x9u << 24) | (1u << 23) | (1u << 18) | (15u << 12));   /* I2S, 16-bit, 2 slots */
	wr(g_abox, UAIF0_CTRL0, (rd(g_abox, UAIF0_CTRL0) & ~0x1Fu) | (1u << 2) | UAIF_DATA_MODE);

	/* the route: UAIF0 -> NSRC0 -> SIFM0 -> WDMA1 */
	wr(g_abox, ABOX_ROUTE_CTRL1, (rd(g_abox, ABOX_ROUTE_CTRL1) & ~0xFu) | 8u);
	wr(g_abox, ABOX_SPUM_CTRL0, rd(g_abox, ABOX_SPUM_CTRL0) & ~((1u << 4) | (1u << 7)));
	wr(g_abox, ABOX_SPUM_CTRL3, 1u);
	if ((rd(g_abox, ABOX_SPUM_SBANK_NSRC0) & SBANK_SIZE_MASK) == 0) {
		wr(g_abox, ABOX_SPUM_SBANK_NSRC0, (512u / 16) << SBANK_SIZE_SHIFT);
	}

	/* WDMA1 into the ring: volume, FUNC 0, the buffer, the period, then CTRL0's fields */
	wr(g_abox, W1(WDMA_VOL_FACTOR), 0x800000);
	wr(g_abox, W1(WDMA_CTRL0), 0);
	wr(g_abox, W1(WDMA_BUF_STR), (uint32_t)MIC_RING_PA);
	wr(g_abox, W1(WDMA_BUF_END), (uint32_t)MIC_RING_PA + MIC_RING_BYTES);
	wr(g_abox, W1(WDMA_BUF_OFFSET), MIC_PERIOD_BYTES);
	wr(g_abox, W1(WDMA_STR_POINT), (uint32_t)MIC_RING_PA);
	wr(g_abox, W1(WDMA_CTRL0), (8u << 19) | (0x9u << 8) | (1u << 5));
	wr(g_abox, W1(WDMA_CTRL0), rd(g_abox, W1(WDMA_CTRL0)) | 1u);
	wr(g_abox, UAIF0_CTRL0, rd(g_abox, UAIF0_CTRL0) | UAIF_MIC_ENABLE);

	for (i = 0; i < 20; i++) {
		status = rd(g_abox, W1(WDMA_STATUS));
		if (status & WDMA_PROGRESS) {
			break;
		}
		delay(1000);
	}
	if (!(status & WDMA_PROGRESS)) {
		say("cs35l40_abox: mic: WDMA1 has not started after %llu us (STATUS %08x, CTRL0 %08x, UAIF0 STATUS %08x, "
		    "NSRC0 SBANK %08x): no microphone until iOS opens it again\n", now_us() - start, status,
		    rd(g_abox, W1(WDMA_CTRL0)), rd(g_abox, UAIF0_STATUS), rd(g_abox, ABOX_SPUM_SBANK_NSRC0));
		wr(g_abox, UAIF0_CTRL0, rd(g_abox, UAIF0_CTRL0) & ~UAIF_MIC_ENABLE);
		wr(g_abox, W1(WDMA_CTRL0), rd(g_abox, W1(WDMA_CTRL0)) & ~1u);
		return false;
	}
	say("cs35l40_abox: mic: WDMA1 runs (STATUS %08x after %llu us): UAIF0 -> NSRC0 -> SIFM0 -> WDMA1, the ring at %08x\n",
	    status, now_us() - start, (uint32_t)MIC_RING_PA);
	mic_last = 0;
	mic_frames = 0;
	mic_began_us = mic_said_us = now_us();
	mic_squares[0] = mic_squares[1] = 0;
	mic_peaks[0] = mic_peaks[1] = 0;
	mic_zeroes[0] = mic_zeroes[1] = 0;
	hakios_audio_input_begin();
	mic_live = true;
	return true;
}

/* what WDMA1 has written since the last look, its left slot (both carry IN3L) into /dev/hakios-mic */
static void
mic_follow(void)
{
	uint32_t status = rd(g_abox, W1(WDMA_STATUS));
	uint32_t pos = (((status >> 12) & 0xFFFFu) << 4) + (status & 0xFFFu);

	if (pos >= MIC_RING_BYTES) {
		say("cs35l40_abox: mic: WDMA1's position %#x is outside the ring (STATUS %08x)\n", pos, status);
		mic_stop("the ring overrun");
		mic_refused = true;
		return;
	}
	while (mic_last != pos) {
		uint32_t bytes = (pos > mic_last ? pos - mic_last : MIC_RING_BYTES - mic_last) & ~3u;
		const volatile int16_t *stereo = (const volatile int16_t *)(mic_ring + mic_last);
		uint32_t frames;

		if (bytes == 0) {
			break;
		}
		bytes = bytes > sizeof(mic_pcm) ? (uint32_t)sizeof(mic_pcm) : bytes;
		frames = bytes / MIC_FRAME_BYTES;
		if (mic_channels == 2) {
			for (uint32_t i = 0; i < frames; i++) {
				int32_t l = stereo[2 * i], r = stereo[2 * i + 1];
				uint32_t al = (uint32_t)(l < 0 ? -l : l), ar = (uint32_t)(r < 0 ? -r : r);

				mic_pcm[2 * i] = (int16_t)l;
				mic_pcm[2 * i + 1] = (int16_t)r;
				mic_squares[0] += (uint64_t)((int64_t)l * l);
				mic_squares[1] += (uint64_t)((int64_t)r * r);
				mic_peaks[0] = al > mic_peaks[0] ? al : mic_peaks[0];
				mic_peaks[1] = ar > mic_peaks[1] ? ar : mic_peaks[1];
				mic_zeroes[0] += l == 0;
				mic_zeroes[1] += r == 0;
			}
			hakios_audio_input_put_stereo(mic_pcm, frames);
		} else {
			for (uint32_t i = 0; i < frames; i++) {
				int32_t s = stereo[2 * i];
				uint32_t a = (uint32_t)(s < 0 ? -s : s);

				mic_pcm[i] = (int16_t)s;
				mic_squares[0] += (uint64_t)((int64_t)s * s);
				mic_peaks[0] = a > mic_peaks[0] ? a : mic_peaks[0];
				mic_zeroes[0] += s == 0;
			}
			hakios_audio_input_put(mic_pcm, frames);
		}
		mic_frames += frames;
		mic_last = (mic_last + frames * MIC_FRAME_BYTES) % MIC_RING_BYTES;
	}
	if (mic_count == 1 && mic_said_us != 0 && now_us() - mic_said_us >= 1000000) {
		if (mic_channels == 2) {
			say("cs35l40_abox: mic: first second: L RMS %u peak %u zeros %u; R RMS %u peak %u zeros %u\n",
			    mic_frames ? mic_isqrt(mic_squares[0] / mic_frames) : 0, mic_peaks[0], mic_zeroes[0],
			    mic_frames ? mic_isqrt(mic_squares[1] / mic_frames) : 0, mic_peaks[1], mic_zeroes[1]);
		} else {
			say("cs35l40_abox: mic: first second: source %s, RMS %u, peak %u (of 32768), %u samples exactly 0\n",
			    mic_source_name(mic_active_source),
			    mic_frames ? mic_isqrt(mic_squares[0] / mic_frames) : 0, mic_peaks[0], mic_zeroes[0]);
		}
		mic_said_us = 0;
	}
}

/* from the sink's loop: starts and stops the capture as Darwin opens and closes /dev/hakios-mic */
static void
follow_mic(void)
{
	bool wanted;

	if (!mic_wanted) {
		return;
	}
	wanted = hakios_audio_input_wanted();
	if (wanted && mic_live &&
	    (mic_channels != (hakios_audio_input_channels() == 2 ? 2 : 1) ||
	     mic_active_source != hakios_audio_input_source())) {
		mic_stop("the microphone source changed");
		mic_refused = false;
	}
	if (wanted && !mic_live && !mic_refused) {
		mic_refused = !mic_start();
	} else if (!wanted && mic_live) {
		mic_stop("iOS stops listening");
	}
	if (!wanted) {
		mic_refused = false;
	}
	if (mic_live) {
		mic_follow();
	}
}

/* ---- (574) iOS's sound: /dev/hakios-audio's frames into the ring, the S9's step 8 without its guard ---- */
#define PERIOD_FRAMES   512u
#define PERIODS         8u
#define SINK_FRAMES     8192u

static int16_t sink_ring[SINK_FRAMES * 2];
static volatile uint32_t sink_head, sink_tail;
static volatile uint32_t sink_below;            /* eighths of a dB under the loudest (hakios.audio.h) */
static uint64_t sink_frames, sink_taken;
static int16_t period_buf[PERIOD_FRAMES * 2];

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

/* from the audio server's thread, under hakios.audio.c's lock: never waits; what does not fit is dropped */
static uint32_t
abox_sink(const int16_t *frames, uint32_t count)
{
	uint32_t head = sink_head, room = SINK_FRAMES - (head - sink_tail), taken = count < room ? count : room;

	for (uint32_t i = 0; i < taken; i++) {
		sink_ring[2 * ((head + i) % SINK_FRAMES)] = frames[2 * i];
		sink_ring[2 * ((head + i) % SINK_FRAMES) + 1] = frames[2 * i + 1];
	}
	OSMemoryBarrier();
	sink_head = head + taken;
	sink_frames += taken;
	return taken;
}

/* iOS's volume: 10^(-below/160) in Q16, the S9's tables (hakios.exynos_abox.c) */
static const uint16_t db_whole[20] = { 65535, 58409, 52057, 46396, 41350, 36854, 32846, 29274, 26090, 23253, 20724, 18471,
	                               16462, 14672, 13076, 11654, 10387, 9257, 8250, 7353 };
static const uint16_t db_eighth[8] = { 65535, 64600, 63677, 62767, 61870, 60986, 60115, 59256 };

static uint32_t
below_gain(uint32_t below)
{
	uint32_t g = (uint32_t)db_whole[(below % 160) / 8] * db_eighth[below % 8] >> 16;

	for (uint32_t tens = below / 160; tens != 0 && g != 0; tens--) {
		g /= 10;
	}
	return below == 0 ? 65536 : g;
}

/* one period of the ring: what iOS wrote (silence when it wrote nothing), at its volume */
static void
fill_period(vm_offset_t ring, uint32_t p)
{
	uint32_t tail = sink_tail, have = sink_head - tail, n;

	OSMemoryBarrier();
	n = have < PERIOD_FRAMES ? have : PERIOD_FRAMES;
	for (uint32_t i = 0; i < n; i++) {
		period_buf[2 * i] = sink_ring[2 * ((tail + i) % SINK_FRAMES)];
		period_buf[2 * i + 1] = sink_ring[2 * ((tail + i) % SINK_FRAMES) + 1];
	}
	OSMemoryBarrier();
	sink_tail = tail + n;
	sink_taken += n;
	if (sink_below != 0 && n != 0) {
		uint32_t g = below_gain(sink_below);

		for (uint32_t i = 0; i < 2 * n; i++) {
			period_buf[i] = (int16_t)(((int32_t)period_buf[i] * (int32_t)g) >> 16);
		}
	}
	bzero(period_buf + 2 * n, (PERIOD_FRAMES - n) * 4);
	memcpy((void *)(ring + p * PERIOD_FRAMES * 4), period_buf, PERIOD_FRAMES * 4);
}

/*
 * The feeder: a period every 10.667 ms, two ahead of the clock. RDMA0 loops the ring (572's tone ran on); its STATUS
 * turned out to count within SPUS's sample bank (384 at 2 s, not a ring position), so the clock paces the refill and a
 * late period would be silence only if the feeder were 2 periods late.
 */
static void
sink_run(vm_offset_t ring, vm_offset_t abox)
{
	uint64_t start = now_us(), last_vol = 0, last_report = start;
	uint64_t abs_filled = PERIODS;
	uint32_t next_fill = 0;

	hakios_audio_set_sink("ABOX: RDMA0 -> UAIF1 -> the CS35L40s", abox_sink);
	say("cs35l40_abox: iOS's sound: the sink is in, %u periods of %u frames in the ring at %08x\n", PERIODS,
	    PERIOD_FRAMES, (uint32_t)ABOX_BUF_PA);
	if (mic_wanted && hakios_audio_input_create("ABOX: UAIF0 -> NSRC0 -> SIFM0 -> WDMA1 -> the CS47L93's DMIC1")) {
		say("cs35l40_abox: the microphone is there (abox_mic=1): /dev/hakios-mic starts when iOS listens\n");
	}
	for (;;) {
		uint64_t now = now_us();
		uint64_t want = (now - start) * HAKIOS_AUDIO_RATE / ((uint64_t)PERIOD_FRAMES * 1000000u) + 2;

		while (abs_filled < want) {
			fill_period(ring, next_fill);
			next_fill = (next_fill + 1) % PERIODS;
			abs_filled++;
		}
		if (now - last_vol >= 1000000) {
			uint32_t below, generation;
			bool muted = false;

			last_vol = now;
			if (hakios_audio_volume(&below, &muted, &generation)) {
				uint32_t v = muted ? 1600 : below;

				if (v != sink_below) {
					sink_below = v;
					say("cs35l40_abox: iOS's volume: %u.%03u dB under the loudest%s\n", v / 8, v % 8 * 125,
					    muted ? " (muted)" : "");
				}
			}
		}
		follow_mic();
		delay(5000);
	}
}

static void
run(void)
{
	vm_offset_t pmu, cmu, sysreg, gpio, abox;
	uint32_t v, ctrl1, i;
	uint64_t answer;
	uint64_t buf_pa = 0;
	vm_offset_t ring = 0;
	bool stable = false;
	bool sink = steps >= 2;          /* 574: iOS's sound instead of the tone */

	say("cs35l40_abox: the ABOX UAIF1, %u step%s\n", steps, steps == 1 ? "" : "s");

	pmu = ml_io_map(PMU_PA, 0x3000);
	cmu = g_cmu = ml_io_map(CMU_AUD_PA, 0x8000);
	sysreg = ml_io_map(SYSREG_AUD_PA, 0x1000);
	gpio = g_gpio = ml_io_map(GPIO_AUD_PA, 0x1000);
	abox = g_abox = ml_io_map(ABOX_SFR_PA, 0x10000);
	if (!pmu || !cmu || !sysreg || !gpio || !abox) {
		say("cs35l40_abox: a block could not be mapped\n");
		return;
	}

	/* 1. the AUD domain on: AUD_CONFIGURATION bit 0, then AUD_STATUS bit 0 */
	v = rd(pmu, PMU_AUD_CONFIGURATION);
	wr(pmu, PMU_AUD_CONFIGURATION, v | 1u);
	for (i = 0; i < 100; i++) {
		if (rd(pmu, PMU_AUD_STATUS) & 1u) {
			break;
		}
		delay(1000);
	}
	say("cs35l40_abox: the AUD domain: CONFIGURATION %08x -> %08x, STATUS %08x after %d ms\n", v,
	    rd(pmu, PMU_AUD_CONFIGURATION), rd(pmu, PMU_AUD_STATUS), i);
	if (!(rd(pmu, PMU_AUD_STATUS) & 1u)) {
		return;
	}

	/* 2. (547) the DTZPC restore Samsung's CAL makes once the AUD domain has power: without it the block's
	 * registers do not answer the AP and 546 took an SError here. SMC 0x82000410 (1, SYSREG_AUD + 0x204); the
	 * S9's argument is 0x17c10204, this SoC's SYSREG_AUD is 0x18c10000. */
	answer = smc(0x82000410u, 1, 0x18c62000u, 2);
	say("cs35l40_abox: SMC 0x82000410 (1, 0x18c62000, 2) returned %#llx\n", answer);
	if ((uint32_t)answer != 0) {
		say("cs35l40_abox: the DTZPC restore was refused (%s): not touching the block\n",
		    (uint32_t)answer == 0xffffffffu ? "SMCCC's NOT_SUPPORTED" : "a refusal");
		return;
	}
	say("cs35l40_abox: ABOX IP_INDEX %08x VERSION %08x\n", rd(abox, 0), rd(abox, 4));

	/* 3. SYSREG_AUD: L2_CACHE_CON (0x0) then MISC_CON (abox_soc.h; 9820's offsets) */
	wr(sysreg, 0x0000, 1);
	wr(sysreg, SYSREG_MISC_CON, 1);

	/* 4. PLL_AUD0: M 45, P 1, S 0 -> 1179.648 MHz, then the dividers */
	v = (45u << 16) | (1u << 8) | PLL_MUX_SEL | PLL_ENABLE;
	wr(cmu, CMU_PLL_CON0, v);
	for (i = 0; i < 100; i++) {
		if (rd(cmu, CMU_PLL_CON0) & PLL_STABLE) {
			stable = true;
			break;
		}
		delay(1000);
	}
	say("cs35l40_abox: PLL_AUD0 %08x (M 45, P 1, S 0): %s after %d ms\n", rd(cmu, CMU_PLL_CON0),
	    stable ? "stable" : "NOT stable", i);

	wr(cmu, CMU_DIV_AUDIF, 11);             /* 1179.648 / 12 = 98.304 MHz */
	wr(cmu, CMU_DIV_UAIF1, 63);             /* 98.304 / 64 = 1.536 MHz */
	wr(cmu, CMU_MUX_UAIF1, 0);
	wr(cmu, CMU_GATE_BCLK_UAIF1, rd(cmu, CMU_GATE_BCLK_UAIF1) | (1u << 20) | (1u << 21));
	wr(cmu, CMU_GATE_RSTN_UAIF1, rd(cmu, CMU_GATE_RSTN_UAIF1) | (1u << 20) | (1u << 21));
	wr(cmu, CMU_QCH_ACLK, rd(cmu, CMU_QCH_ACLK) | 3);
	wr(cmu, CMU_QCH_BCLK1, rd(cmu, CMU_QCH_BCLK1) | 3);

	/* 6. gpb1-0..3 to UAIF1: function 2, pull down */
	v = rd(gpio, GPB1);
	wr(gpio, GPB1, (v & ~0x0000FFFFu) | 0x00002222u);
	wr(gpio, GPB1 + 8, (rd(gpio, GPB1 + 8) & ~0x0000FFFFu) | 0x00001111u);

	/* 7. (553) ABOX's own switches: SYSPOWER_CTRL ("DRAM on") and the remap of the CPU's address 0 to the SRAM */
	wr(abox, 0x10, rd(abox, 0x10) | 1u);

	/* 8. (555) the gates that could stop UAIF1's BCLK: QCHANNEL_DISABLE bit 3 (the S9's abox_bclk_on sets it) and
	 * DYN_CLOCK_OFF (0: no dynamic gating). (571) bit 1 too: the S9 keeps ABOX's bus clock (ACLK) never gated while
	 * it plays. */
	wr(abox, 0x38, rd(abox, 0x38) | (1u << 1) | (1u << 3));
	wr(abox, 0x30, 0);

	/* 9. UAIF1: master, DSP_A, 16-bit, 2 slots, BCLK not inverted (IB) */
	ctrl1 = (0x9u << 24) | UAIF_WS_DSP_A | (1u << 18) | (15u << 12) | (15u << 6) | 15u;
	wr(abox, UAIF1_CTRL1, ctrl1);
	wr(abox, UAIF1_CTRL0, UAIF_MODE_MASTER | UAIF_SPK_ENABLE);
	say("cs35l40_abox: UAIF1 CTRL0 %08x (master, SPK_ENABLE), CTRL1 %08x (DSP_A, 16-bit, 2 slots), STATUS %08x\n",
	    rd(abox, UAIF1_CTRL0), rd(abox, UAIF1_CTRL1), rd(abox, UAIF1_STATUS));

	/* 9b. (556) SPUS chain 0: RDMA0 in, SIFS1 out; UAIF1 from SIFS1 (ROUTE_CTRL0 [7:4] = 2) */
	wr(abox, 0x0200, 0);
	wr(abox, 0x0204, 0);
	wr(abox, 0x0040, (rd(abox, 0x0040) & ~0x000000F0u) | (2u << 4));

	/* 9b2. (572) the S9's working bypass: ABOX's SysMMU switched off (CTRL_DISABLE 0, so its master issues physical
	 * addresses) and RDMA0 given a buffer below 4 GB. 570 left the SysMMU translating and gave RDMA0 an IOVA: STATUS
	 * stayed at PROGRESS alone and nothing was read. 571's kmem_alloc_contig with max_pnum 0x100000 failed with
	 * KERN_NO_SPACE: XNU's RAM is the bank at 0x880000000 and none of it is below 4 GB (hakios.exynos9810_mem.h: the
	 * lower bank is outside XNU's RAM, for 32-bit DMA). So the ring goes in that lower bank, as the S9's abox_rmem
	 * does: the S10's device tree puts abox-rmem in 0xC0000000-0xDFFFFFFF (beyond1lte.dts), seclog_mem takes its first
	 * 512 KB, and the port's own lower-bank users start higher (framebuffer 0xCA000000, display 0xD4000000, payload
	 * 0xF0000000). 0xC1000000 is mapped write-combined with hakios_physmap_wc(), the DMA does not snoop the caches. */
	{
		vm_offset_t mmu = ml_io_map(0x18e00000, 0x1000);
		vm_offset_t buf_wc = 0;

		if (mmu) {
			buf_wc = hakios_physmap_wc(ABOX_BUF_PA, 0x10000);
		}
		if (mmu && buf_wc != 0) {
			buf_pa = ABOX_BUF_PA;
			/* the SysMMU's own clock: GATE_SMMU_AUD at CMU_AUD + 0x20b4, its Q-channel at +0x3064
			 * (cmucal-sfr.c); then pass-through */
			wr(cmu, 0x20B4, rd(cmu, 0x20B4) | (3u << 20));
			wr(cmu, 0x3064, (rd(cmu, 0x3064) & ~3u) | 2u);
			v = rd(mmu, 0x00);
			wr(mmu, 0x00, 0);
			ring = buf_wc;
			if (sink) {
				for (uint32_t p = 0; p < PERIODS; p++) {
					fill_period(ring, p);
				}
				say("cs35l40_abox: SYSMMU: CTRL %08x -> %08x (CTRL_DISABLE: ABOX's addresses pass through), the ring at %08x is %u periods of silence\n",
				    v, rd(mmu, 0x00), (uint32_t)buf_pa, PERIODS);
			} else {
				for (i = 0; i < 4096; i++) {
					/* (573) +-1024, -30 dBFS: 572's +-8192 (the S9's -12 dBFS) made the user jump */
					uint16_t smp = ((i % 48) < 24) ? 0x0400 : 0xFC00;

					wr(buf_wc, i * 4, (uint32_t)smp | ((uint32_t)smp << 16));
				}
				say("cs35l40_abox: SYSMMU: CTRL %08x -> %08x (CTRL_DISABLE: ABOX's addresses pass through), the tone at %08x, read back %08x %08x\n",
				    v, rd(mmu, 0x00), (uint32_t)buf_pa, rd(buf_wc, 0), rd(buf_wc, 0x800));
			}
		} else {
			say("cs35l40_abox: no buffer: mmu %p, hakios_physmap_wc(%08x) %p\n", (void *)mmu,
			    (uint32_t)ABOX_BUF_PA, (void *)buf_wc);
		}
	}

	/* 9c. (571) RDMA0 from the physical address, the S9's bypass_prepare order: off, BUF_STR/END/OFFSET/STR_POINT,
	 * VOL_FACTOR 0x800000, the sample bank, CTRL0's FORMAT 0x9 (16-bit stereo) + BUF_UPDATE + BURST_LEN 8, then on */
	if (buf_pa != 0) {
		wr(abox, 0x1000, rd(abox, 0x1000) & ~1u);
		wr(abox, 0x1008, (uint32_t)buf_pa);
		wr(abox, 0x100C, (uint32_t)buf_pa + 0x4000);
		wr(abox, 0x1010, 0x800);
		wr(abox, 0x1014, (uint32_t)buf_pa);
		wr(abox, 0x1018, 0x800000);
		wr(abox, 0x1020, 16u << 7);        /* the sample bank's 2048 bytes, in 128-byte units */
		wr(abox, 0x0220, 128u << 20);      /* SPUS_SBANK_RDMA0: SIZE 128 x 16 bytes, STR 0 */
		v = rd(abox, 0x1000);
		wr(abox, 0x1000, (v & ~((7u << 16) | (0x1Fu << 8) | (1u << 4) | (1u << 5) | (1u << 13) |
		    (0xFu << 19) | 1u)) | (0x9u << 8) | (1u << 5) | (8u << 19));
		wr(abox, 0x1000, rd(abox, 0x1000) | 1u);
		say("cs35l40_abox: RDMA0 BUF_STR %08x BUF_END %08x OFFSET %08x CTRL0 %08x SBANK %08x\n", rd(abox, 0x1008),
		    rd(abox, 0x100C), rd(abox, 0x1010), rd(abox, 0x1000), rd(abox, 0x0220));
		if (sink) {
			sink_run(ring, abox);           /* iOS's sound from here on: never returns */
		}
		for (i = 0; i < 200; i++) {
			v = rd(abox, 0x1030);
			if ((v & 0x7FFFFFFFu) != 0) {
				break;
			}
			delay(1000);
		}
		say("cs35l40_abox: RDMA0 STATUS after %u ms: %08x (offset %u bytes, count %u)\n", i, v,
		    ((v >> 16) & 0x1FFFu) << 4, v & 0x1FFFu);
	}

	/* 11. (573) two seconds of the tone, then RDMA0 stops: 572's ran on (the user had to power the phone off) and at
	 * the S9's -12 dBFS it was too loud. STATUS's offset and count say where the DMA got to. */
	if (buf_pa != 0) {
		delay(1800000);
		v = rd(abox, 0x1030);
		say("cs35l40_abox: RDMA0 STATUS after 2 s: %08x (offset %u bytes, count %u); stopping\n", v,
		    ((v >> 16) & 0x1FFFu) << 4, v & 0x1FFFu);
		wr(abox, 0x1000, rd(abox, 0x1000) & ~1u);
		say("cs35l40_abox: RDMA0 CTRL0 now %08x, STATUS %08x (silent)\n", rd(abox, 0x1000), rd(abox, 0x1030));
	}
	say("cs35l40_abox: done; UAIF1 STATUS %08x\n", rd(abox, UAIF1_STATUS));
}

static void
cs35l40_abox_thread(__unused void *arg, __unused wait_result_t result)
{
	delay(2600000);
	run();
	thread_terminate(current_thread());
}

#if __has_include(<vm/vm_kern_xnu.h>)
void
hakios_cs35l40_abox_init(void)
#else
__startup_func
static void
cs35l40_abox_init(void)
#endif
{
	thread_t thread;

	if (!PE_parse_boot_argn("cs35l40_abox", &steps, sizeof(steps)) || steps == 0) {
		steps = 0;
		return;
	}
	{
		uint32_t mic = 0;

		if (PE_parse_boot_argn("abox_mic", &mic, sizeof(mic))) {
			mic_wanted = mic != 0;
		}
	}
	if (kernel_thread_start(cs35l40_abox_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#if !__has_include(<vm/vm_kern_xnu.h>)
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, cs35l40_abox_init);
#endif
