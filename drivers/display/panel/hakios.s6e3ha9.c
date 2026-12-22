#define HAKIOS_SOC_FIXED
/* SPDX-License-Identifier: MIT-0 */
/*
 * The Galaxy S10's panel brightness (beyond1lte, Exynos 9820): a Samsung S6E3HA9 AMOLED in MIPI command mode
 * (4 lanes, DSC, 1440x3040) on DSIM0 (0x19080000), sent its brightness through the DSIM's command FIFO while
 * DECON0 keeps scanning out. Enabled with boot-arg panel=1.
 *
 * Like the S9's S6E3HA8, Samsung's S6E3HA9 has no DCS 0x51 brightness command in beyond1_a3_s0_set_bl_cmdtbl;
 * brightness is set by 34-byte gamma (CA) + 2-byte AOR (B1) behind level-2 key (F0 5A 5A / F0 A5 A5) and
 * committed by F7 03. All DSIM0 register offsets (0x4C/0x50/0x58/0x5C/0x60/0x68) and bits match Exynos 9820's
 * dpu20/cal_9820/regs-dsim.h identically.
 *
 * Gamma is computed from the panel's factory MTP (register C8, 34 bytes) read twice at startup using Samsung's
 * 12-point AID dimming algorithm (hakios.s6e3ha9_gamma.h: 74 UI luminances from 2 to 420 nits, V0 4-bit + V255
 * 10-bit, AOR 0x0BC9..0x0014 interpolated across 0..255). If MTP cannot be read or panel_gamma=0, it falls back
 * safely to AOR-only dimming.
 *
 * Boot-args:
 *   panel=1             enable the driver
 *   panel_brightness=N  set brightness 0-255 once at startup
 *   panel_gamma=2       gamma + AOR (default); 1 = read/verify only, send AOR; 0 = AOR only, no reads
 *   panel_write=0       diagnostic dry-run (reads & computes, sends no brightness packets)
 *   panel_sleep=1       iOS display power off/on sends DCS 28/10 and 11/29 (off by default)
 *   panel_gamma_log=1   log all 74 computed gamma rows
 *
 * Interface:
 *   - Registers with hakios.backlight.cpp via hakios_panel_register("s6e3ha9", panel_set)
 *   - Exposes kern.hakios.brightness (0-255) for SpringBoard's brightness_bridge (libhakios.sb.dylib)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_soc.h>
#include "hakios.s6e3ha9_gamma.h"
#include <sys/hakios.log.h>
#undef say
static inline int __printflike(1, 2) hakios_noop_say(const char *fmt __unused, ...) { return 0; }
#define say hakios_noop_say
#include <sys/hakios.xnu.h>
#include <dev/hakios.drivers.h>
#include "hakios.dev_strict.h"

extern int hakios_panel_register(const char *name, int (*set)(int level));     /* hakios.backlight.cpp */

SYSCTL_DECL(_kern_hakios);

#define DSIM_PA         EXYNOS_DSIM0_PA
#define DSIM_CONFIG     0x4C
#define  PER_FRAME_READ (1u << 8)
#define DSIM_INTSRC     0x50
#define  SFR_PH_EMPTY   (1u << 28)
#define  LPRX_TIMEOUT   (1u << 21)
#define  BTA_TIMEOUT    (1u << 20)
#define  RX_DATA_DONE   (1u << 18)
#define DSIM_PKTHDR     0x58
#define  PKTHDR_BTA     (1u << 24)
#define DSIM_PAYLOAD    0x5C
#define DSIM_RXFIFO     0x60
#define DSIM_FIFOCTRL   0x68
#define  EMPTY_RX       (1u << 12)
#define  FULL_PH        (1u << 11)
#define  EMPTY_PH       (1u << 10)
#define  FULL_PL        (1u << 9)
#define RX_WORDS        64

#define DCS_SHORT       0x05
#define DCS_READ        0x06
#define MAX_RETURN      0x37
#define DCS_LONG        0x39
#define RX_ACK_ERROR    0x02
#define RX_EOT          0x08
#define RX_GEN_SHORT_1  0x11
#define RX_GEN_SHORT_2  0x12
#define RX_GEN_LONG     0x1A
#define RX_DCS_LONG     0x1C
#define RX_DCS_SHORT_1  0x21
#define RX_DCS_SHORT_2  0x22
#define RX_ERRORS       0x3F3F

#define REG_ID          0x04
#define REG_MTP         0xC8
#define REG_GAMMA       0xCA
#define REG_AOR         0xB1

#define AOR_BRIGHTEST   0x0014u
#define AOR_DIMMEST     0x0BC9u

static vm_offset_t dsim;
static lck_mtx_t *panel_lock;
static int panel_level = -1;
static uint32_t panel_failures, read_failures, panel_id;
static int panel_write = 1;
static int panel_smooth = 1;

#define HA9_FINE_MAX        25500
#define HA9_RAMP_PERIOD_NS  (16ULL * NSEC_PER_MSEC)     /* ~62.5 Hz, matches 60 Hz panel refresh */
#define HA9_RAMP_MIN_STEP   50                          /* >= 0.50 level / frame so the tail finishes crisply */
#define HA9_RAMP_MAX_STEP   2400                        /* <= 24 levels / frame (~300 ms full-range sweep) */
#define HA9_AUTO_MIN_STEP   18                          /* gentler auto-brightness ramp (~0.8-1.5 s glide) */
#define HA9_AUTO_MAX_STEP   450
#define HA9_V_TOTAL         3064u                       /* s6e3ha9_beyond1_a3_s0_panel_dimming.h .vtotal */

static thread_call_t ramp_call;
static int cur_fine = -1;                               /* current hardware brightness in [0..25500], -1 unknown */
static int target_fine = -1;                            /* requested target in [0..25500] */
static bool ramp_active;
static bool ramp_is_auto;
static int last_sent_row = -1;
static uint32_t last_sent_aor = UINT32_MAX;

static int auto_brightness;             /* default 0: iOS CoreBrightness controls the panel; kern.hakios.auto_brightness=1 re-enables the kernel ALS curve */
static int auto_target = -1;            /* latest auto-brightness target [0..255], -1 none yet */
static uint32_t auto_seq;               /* increments each time auto_target updates */
static uint32_t als_filt_x16;
static uint32_t als_anchor_lux;
static bool als_have_sample;
static bool als_have_anchor;
static int auto_bias;
static uint64_t manual_hold_until;
static uint64_t als_log_at;

static struct ha9_work gamma_work;
static uint8_t gamma_rows[HA9_ROWS][HA9_CA];
static bool gamma_ready;
static uint32_t panel_sleep;
static bool panel_asleep;

static uint64_t
deadline_us(uint64_t us)
{
	uint64_t interval;

	nanoseconds_to_absolutetime(us * NSEC_PER_USEC, &interval);
	return mach_absolute_time() + interval;
}

static inline uint32_t
rd(uint32_t off)
{
	return *(volatile uint32_t *)(dsim + off);
}

static inline void
wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(dsim + off) = v;
}

static bool
dsim_packet(uint32_t header, const uint8_t *payload, uint32_t len)
{
	uint64_t deadline = deadline_us(50000);

	while ((rd(DSIM_FIFOCTRL) & (FULL_PH | FULL_PL)) && mach_absolute_time() < deadline) {
	}
	if (rd(DSIM_FIFOCTRL) & (FULL_PH | FULL_PL)) {
		return false;
	}
	wr(DSIM_INTSRC, SFR_PH_EMPTY);
	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t word = 0;

		for (uint32_t j = 0; j < 4 && i + j < len; j++) {
			word |= (uint32_t)payload[i + j] << (8 * j);
		}
		wr(DSIM_PAYLOAD, word);
	}
	wr(DSIM_PKTHDR, header);
	for (deadline = deadline_us(50000); !(rd(DSIM_INTSRC) & SFR_PH_EMPTY) && !(rd(DSIM_FIFOCTRL) & EMPTY_PH) &&
	    mach_absolute_time() < deadline;) {
	}
	bool sent = (rd(DSIM_INTSRC) & SFR_PH_EMPTY) || (rd(DSIM_FIFOCTRL) & EMPTY_PH);

	wr(DSIM_INTSRC, SFR_PH_EMPTY);
	return sent;
}

static bool
dsim_send(const uint8_t *data, uint32_t len)
{
	if (len == 1) {
		return dsim_packet(DCS_SHORT | (uint32_t)data[0] << 8, NULL, 0);
	}
	return dsim_packet(DCS_LONG | (len & 0xff) << 8 | (len >> 8) << 16, data, len);
}

static bool
rx_pop(uint32_t *word, uint64_t us)
{
	uint64_t deadline = deadline_us(us);

	while ((rd(DSIM_FIFOCTRL) & EMPTY_RX) && mach_absolute_time() < deadline) {
	}
	if (rd(DSIM_FIFOCTRL) & EMPTY_RX) {
		return false;
	}
	*word = rd(DSIM_RXFIFO);
	return true;
}

static bool
dsim_read(uint8_t reg, uint8_t *buf, uint32_t len)
{
	uint32_t word = 0, first = 0, got = 0, words = 0, stale = 0, intsrc;
	const char *why = NULL;
	uint64_t deadline;

	while (!(rd(DSIM_FIFOCTRL) & EMPTY_RX) && stale < RX_WORDS) {
		(void)rd(DSIM_RXFIFO);
		stale++;
	}
	wr(DSIM_INTSRC, RX_DATA_DONE | BTA_TIMEOUT | LPRX_TIMEOUT);
	if (!dsim_packet(MAX_RETURN | len << 8, NULL, 0) ||
	    !dsim_packet(DCS_READ | (uint32_t)reg << 8 | PKTHDR_BTA, NULL, 0)) {
		why = "the request was not sent";
		goto out;
	}
	for (deadline = deadline_us(100000); !(rd(DSIM_INTSRC) & (RX_DATA_DONE | BTA_TIMEOUT | LPRX_TIMEOUT)) &&
	    mach_absolute_time() < deadline;) {
	}
	while (why == NULL && words < RX_WORDS && rx_pop(&word, words == 0 ? 1000 : 0)) {
		uint32_t size;

		first = words++ == 0 ? word : first;
		switch (word & 0xff) {
		case RX_ACK_ERROR:
			if ((word >> 8) & RX_ERRORS) {
				why = "the panel reported an error";
			}
			break;
		case RX_EOT:
			break;
		case RX_DCS_SHORT_1:
		case RX_GEN_SHORT_1:
		case RX_DCS_SHORT_2:
		case RX_GEN_SHORT_2:
			size = ((word & 0xff) == RX_DCS_SHORT_1 || (word & 0xff) == RX_GEN_SHORT_1) ? 1 : 2;
			for (uint32_t i = 0; i < size && i < len; i++) {
				buf[i] = (uint8_t)(word >> (8 + 8 * i));
			}
			got = size;
			break;
		case RX_DCS_LONG:
		case RX_GEN_LONG:
			size = (word >> 8) & 0xffff;
			for (uint32_t i = 0; i < size && why == NULL; i += 4) {
				uint32_t data;

				if (words++ >= RX_WORDS || !rx_pop(&data, 1000)) {
					why = "a long answer cut short";
					break;
				}
				for (uint32_t j = 0; j < 4 && i + j < size && i + j < len; j++) {
					buf[i + j] = (uint8_t)(data >> (8 * j));
				}
			}
			got = size;
			break;
		default:
			why = "a packet of unknown type";
			break;
		}
	}
	if (why == NULL && got != len) {
		why = words == 0 ? "no answer" : "an answer of another length";
	}
out:
	intsrc = rd(DSIM_INTSRC);
	wr(DSIM_INTSRC, RX_DATA_DONE | BTA_TIMEOUT | LPRX_TIMEOUT);
	if (why != NULL && read_failures++ < 8) {
		say("s6e3ha9: read %02X (%u bytes): %s (got %u in %u words, first %08x; INTSRC %x, FIFOCTRL %x%s)\n", reg,
		    len, why, got, words, first, intsrc, rd(DSIM_FIFOCTRL), stale ? ", stale words read out first" : "");
	}
	return why == NULL;
}

static bool
panel_read(uint8_t reg, uint8_t *buf, uint32_t len)
{
	for (int attempt = 0; attempt < 3; attempt++) {
		if (dsim_read(reg, buf, len)) {
			return true;
		}
		/* Wait past one 60 Hz frame (~16.6 ms) so BTA does not collide repeatedly with DECON scan-out. */
		delay(20000);
	}
	return false;
}

static bool
panel_keys(bool open)
{
	static const uint8_t on[3][3] = { { 0x9F, 0xA5, 0xA5 }, { 0xF0, 0x5A, 0x5A }, { 0xFC, 0x5A, 0x5A } };
	static const uint8_t off[3][3] = { { 0xFC, 0xA5, 0xA5 }, { 0xF0, 0xA5, 0xA5 }, { 0x9F, 0x5A, 0x5A } };
	bool ok = true;

	for (int i = 0; i < 3; i++) {
		ok = dsim_send(open ? on[i] : off[i], 3) && ok;
		if (open && !ok) {
			break;
		}
	}
	return ok;
}

static void
say_bytes(const char *what, const uint8_t *bytes, uint32_t len)
{
	char line[3 * 40 + 1];
	uint32_t at = 0;

	for (uint32_t i = 0; i < len && i < 40; i++) {
		at += (uint32_t)snprintf(line + at, sizeof(line) - at, " %02X", bytes[i]);
	}
	line[at] = 0;
	say("s6e3ha9: %s:%s\n", what, line);
}

static void
panel_gamma_init(uint32_t mode)
{
	uint8_t id[3] = { 0 }, mtp[2][HA9_CA], ca[HA9_CA], aor[2];
	bool have_id, keys, have_mtp = false, have_ca = false, have_aor = false, same = true, repeated = true;
	uint32_t clamped, show_all = 0;
	const char *refused = NULL;
	int match = -1;

	for (int round = 0; round < 3; round++) {
		if (round != 0) {
			delay(25000);
		}
		lck_mtx_lock(panel_lock);
		have_id = panel_read(REG_ID, id, sizeof(id));
		keys = panel_keys(true);
		have_mtp = false;
		have_ca = false;
		have_aor = false;
		if (keys) {
			have_mtp = panel_read(REG_MTP, mtp[0], HA9_CA) && panel_read(REG_MTP, mtp[1], HA9_CA);
			have_ca = panel_read(REG_GAMMA, ca, HA9_CA);
			have_aor = panel_read(REG_AOR, aor, sizeof(aor));
		}
		keys = panel_keys(false) && keys;
		lck_mtx_unlock(panel_lock);
		if (have_mtp) {
			break;
		}
	}

	panel_id = (uint32_t)id[0] << 16 | (uint32_t)id[1] << 8 | id[2];
	say("s6e3ha9: ID %06x%s: beyond1_a3_s0; keys %s; DSIM CONFIG %x (per-frame read %s)\n",
	    panel_id, have_id ? "" : " (NOT READ)", keys ? "opened and closed" : "NOT ALL SENT",
	    rd(DSIM_CONFIG), (rd(DSIM_CONFIG) & PER_FRAME_READ) ? "on" : "off");
	if (have_mtp) {
		say_bytes("MTP (C8)", mtp[0], HA9_CA);
		for (int i = 0; i < HA9_CA; i++) {
			same = same && mtp[0][i] == mtp[1][i];
			repeated = repeated && mtp[0][i] == mtp[0][0];
		}
		if (!same) {
			say_bytes("MTP read again", mtp[1], HA9_CA);
		}
		refused = !same ? "the two reads differ" : repeated ? "one byte 34 times" : NULL;
	} else {
		refused = keys ? "not read" : "not read (the keys were not sent)";
	}
	if (have_ca) {
		say_bytes("the boot loader's gamma (CA)", ca, HA9_CA);
	}
	if (have_aor) {
		say("s6e3ha9: the boot loader's AOR (B1): %02X %02X\n", aor[0], aor[1]);
	}
	if (refused != NULL) {
		say("s6e3ha9: no MTP (%s): brightness by the AOR alone\n", refused);
		if (have_aor) {
			uint32_t boot_aor = ((uint32_t)aor[0] << 8) | aor[1];
			int best = 128;
			uint32_t best_diff = UINT32_MAX;

			for (int lv = 0; lv <= 255; lv++) {
				uint32_t lit = (uint32_t)(lv * lv);
				uint32_t cand = AOR_DIMMEST - (AOR_DIMMEST - AOR_BRIGHTEST) * lit / (255u * 255u);
				uint32_t diff = cand > boot_aor ? cand - boot_aor : boot_aor - cand;

				if (diff < best_diff) {
					best_diff = diff;
					best = lv;
				}
			}
			cur_fine = best * 100;
			target_fine = cur_fine;
			panel_level = best;
		}
		return;
	}
	clamped = ha9_gamma(&gamma_work, mtp[0], gamma_rows);
	for (int r = 0; r < HA9_ROWS && have_ca && match < 0; r++) {
		bool equal = true;

		for (int i = 0; i < HA9_CA; i++) {
			equal = equal && gamma_rows[r][i] == ca[i];
		}
		match = equal ? r : -1;
	}
	if (match >= 0) {
		int init_lv = ha9_row_level[match];

		if (have_aor) {
			uint32_t boot_aor = ((uint32_t)aor[0] << 8) | aor[1];
			int lo = match > 0 ? ha9_row_level[match - 1] + 1 : 0;
			int hi = ha9_row_level[match];
			uint32_t best_diff = UINT32_MAX;

			for (int lv = lo; lv <= hi; lv++) {
				uint32_t cand = ha9_aor[lv];
				uint32_t diff = cand > boot_aor ? cand - boot_aor : boot_aor - cand;

				if (diff < best_diff) {
					best_diff = diff;
					init_lv = lv;
				}
			}
		}
		cur_fine = init_lv * 100;
		target_fine = cur_fine;
		panel_level = init_lv;
		say("s6e3ha9: gamma worked out for the 74 luminances (%u clamped); the boot loader's is the row of %u nits "
		    "(init level %d): the calculation agrees with Samsung's\n", clamped, (unsigned)ha9_rows[match].nits, init_lv);
	} else {
		if (have_aor) {
			uint32_t boot_aor = ((uint32_t)aor[0] << 8) | aor[1];
			int best = 128;
			uint32_t best_diff = UINT32_MAX;

			for (int lv = 0; lv <= 255; lv++) {
				uint32_t cand = ha9_aor[lv];
				uint32_t diff = cand > boot_aor ? cand - boot_aor : boot_aor - cand;

				if (diff < best_diff) {
					best_diff = diff;
					best = lv;
				}
			}
			cur_fine = best * 100;
			target_fine = cur_fine;
			panel_level = best;
		}
		say("s6e3ha9: gamma worked out for the 74 luminances (%u clamped); the boot loader's is %s\n",
		    clamped, have_ca ? "none of them" : "not known");
	}
	(void)PE_parse_boot_argn("panel_gamma_log", &show_all, sizeof(show_all));
	for (int r = 0; r < HA9_ROWS; r++) {
		unsigned nits = ha9_rows[r].nits;
		char what[16];

		if (show_all || nits == 2 || nits == 98 || nits == 420) {
			snprintf(what, sizeof(what), "gamma[%3u]", nits);
			say_bytes(what, gamma_rows[r], HA9_CA);
		}
	}
	gamma_ready = mode >= 2;
	say("s6e3ha9: brightness by %s\n", gamma_ready ? "gamma and AOR (Samsung beyond1_a3_s0)" :
	    "the AOR alone (panel_gamma=1: worked out, not sent)");
}

/* Send a sub-level brightness [0..25500] to the panel. Caller holds panel_lock. */
static bool
panel_write_fine_locked(int fine, bool force, uint32_t *aor_out)
{
	static const uint8_t key_on[] = { 0xF0, 0x5A, 0x5A }, take[] = { 0xF7, 0x03 }, key_off[] = { 0xF0, 0xA5, 0xA5 };
	uint8_t gamma[1 + HA9_CA] = { REG_GAMMA };
	int row = -1;
	uint32_t aor;
	bool ok;

	if (fine < 0) {
		fine = 0;
	}
	if (fine > HA9_FINE_MAX) {
		fine = HA9_FINE_MAX;
	}
	if (gamma_ready) {
		ha9_fine_to_row_aor(fine, &row, &aor);
		for (int i = 0; i < HA9_CA; i++) {
			gamma[1 + i] = gamma_rows[row][i];
		}
	} else {
		uint64_t lit = (uint64_t)fine * (uint64_t)fine;

		aor = AOR_DIMMEST - (uint32_t)((uint64_t)(AOR_DIMMEST - AOR_BRIGHTEST) * lit /
		    ((uint64_t)HA9_FINE_MAX * (uint64_t)HA9_FINE_MAX));
	}
	if (aor_out != NULL) {
		*aor_out = aor;
	}
	if (!force && row == last_sent_row && aor == last_sent_aor) {
		cur_fine = fine;
		panel_level = (fine + 50) / 100;
		return true;
	}
	uint8_t aor_packet[] = { REG_AOR, (uint8_t)(aor >> 8), (uint8_t)aor };

	ok = dsim_send(key_on, sizeof(key_on));
	ok = ok && (!gamma_ready || dsim_send(gamma, sizeof(gamma)));
	ok = ok && dsim_send(aor_packet, sizeof(aor_packet)) && dsim_send(take, sizeof(take));
	ok = dsim_send(key_off, sizeof(key_off)) && ok;
	if (ok) {
		cur_fine = fine;
		panel_level = (fine + 50) / 100;
		last_sent_row = row;
		last_sent_aor = aor;
	} else {
		panel_failures++;
	}
	return ok;
}

static void
panel_log_result(int level, uint32_t aor, bool ok)
{
	if (!ok && panel_failures <= 3) {
		say("s6e3ha9: brightness %d (%s, AOR 0x%x) not sent: the DSIM's FIFO did not take it "
		    "(FIFOCTRL %x, INTSRC %x)\n", level, gamma_ready ? "gamma row and AOR" : "AOR alone", aor,
		    rd(DSIM_FIFOCTRL), rd(DSIM_INTSRC));
	} else if (ok) {
		static uint64_t said_at;
		static uint32_t unsaid;
		uint64_t now = mach_absolute_time(), second;

		nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
		if (said_at == 0 || now - said_at >= second) {
			say("s6e3ha9: brightness %d sent (%s, AOR 0x%04x, smooth=%d; the DSIM took every packet; %u sets not "
			    "logged since the last line)\n", level, gamma_ready ? "gamma row and AOR" : "AOR alone", aor,
			    panel_smooth, unsaid);
			said_at = now;
			unsaid = 0;
		} else {
			unsaid++;
		}
	}
}

/* 60 Hz ease-out ramp worker: moves cur_fine toward target_fine smoothly without stalling SpringBoard. */
static void
panel_ramp_tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t aor = 0;
	int next_fine, log_level = 0;
	bool ok = true, did_write = false, rearm = false;

	lck_mtx_lock(panel_lock);
	if (dsim == 0 || panel_asleep || !panel_write || target_fine < 0 || cur_fine < 0) {
		ramp_active = false;
		lck_mtx_unlock(panel_lock);
		return;
	}
	int diff = target_fine - cur_fine;
	if (diff == 0) {
		ramp_active = false;
		lck_mtx_unlock(panel_lock);
		return;
	}
	int min_step = ramp_is_auto ? HA9_AUTO_MIN_STEP : HA9_RAMP_MIN_STEP;
	int max_step = ramp_is_auto ? HA9_AUTO_MAX_STEP : HA9_RAMP_MAX_STEP;
	int step = ramp_is_auto ? (diff / 12) : (diff / 3);
	if (diff > 0) {
		if (step < min_step) {
			step = min_step;
		}
		if (step > max_step) {
			step = max_step;
		}
		if (step > diff) {
			step = diff;
		}
	} else {
		if (step > -min_step) {
			step = -min_step;
		}
		if (step < -max_step) {
			step = -max_step;
		}
		if (step < diff) {
			step = diff;
		}
	}
	next_fine = cur_fine + step;
	ok = panel_write_fine_locked(next_fine, false, &aor);
	did_write = true;
	log_level = (next_fine + 50) / 100;
	if (ok && cur_fine != target_fine && panel_smooth) {
		rearm = true;
	} else {
		ramp_active = false;
	}
	lck_mtx_unlock(panel_lock);

	if (did_write) {
		panel_log_result(log_level, aor, ok);
	}
	if (rearm) {
		uint64_t deadline;

		clock_interval_to_deadline(HA9_RAMP_PERIOD_NS, 1, &deadline);
		thread_call_enter_delayed(ramp_call, deadline);
	}
}

static int
panel_set_now(int level, bool force)
{
	uint32_t aor = 0;
	bool ok;

	lck_mtx_lock(panel_lock);
	target_fine = level * 100;
	ramp_active = false;
	ok = panel_write_fine_locked(target_fine, force, &aor);
	lck_mtx_unlock(panel_lock);
	panel_log_result(level, aor, ok);
	return ok ? 0 : EIO;
}

/* Piecewise-linear log-like ambient lux -> UI brightness [0..255] curve. */
static int
ha9_auto_curve(uint32_t lux)
{
	static const struct {
		uint32_t lux;
		int level;
	} pts[] = {
		{    0,  12 },
		{    2,  18 },
		{   10,  45 },
		{   50,  92 },
		{  200, 138 },
		{  600, 180 },
		{ 2000, 225 },
		{ 5000, 255 },
	};
	const int n = (int)(sizeof(pts) / sizeof(pts[0]));

	if (lux <= pts[0].lux) {
		return pts[0].level;
	}
	for (int i = 1; i < n; i++) {
		if (lux <= pts[i].lux) {
			uint32_t dx = pts[i].lux - pts[i - 1].lux;
			int dy = pts[i].level - pts[i - 1].level;

			return pts[i - 1].level + (int)((uint64_t)(lux - pts[i - 1].lux) * (uint64_t)dy / dx);
		}
	}
	return pts[n - 1].level;
}

bool hakios_s6e3ha9_get_panel_info(int32_t *brightness_out, int32_t *aor_ratio_out);

/*
 * Report current panel luminance to BCM4775 SSP (MSG2SSP_PANEL_INFORMATION, 0x91) so the under-display
 * TMD4910 ambient light sensor can subtract AMOLED light leakage. Matches Samsung's panel_bl_event_data:
 *   brightness = 0..25500 (cur_fine)
 *   aor_ratio  = AOR_TO_RATIO(aor, 3064) = ((aor * 100000 / 3064) + 5) / 10 (0..10000)
 */
bool
hakios_s6e3ha9_get_panel_info(int32_t *brightness_out, int32_t *aor_ratio_out)
{
	int fine;
	uint32_t aor;

	if (dsim == 0 || panel_lock == NULL || brightness_out == NULL || aor_ratio_out == NULL) {
		return false;
	}
	lck_mtx_lock(panel_lock);
	fine = cur_fine;
	if (fine < 0) {
		lck_mtx_unlock(panel_lock);
		return false;
	}
	if (last_sent_aor != UINT32_MAX) {
		aor = last_sent_aor;
	} else if (gamma_ready) {
		int row = 0;

		ha9_fine_to_row_aor(fine, &row, &aor);
	} else {
		uint64_t lit = (uint64_t)fine * (uint64_t)fine;

		aor = AOR_DIMMEST - (uint32_t)((uint64_t)(AOR_DIMMEST - AOR_BRIGHTEST) * lit /
		    ((uint64_t)HA9_FINE_MAX * (uint64_t)HA9_FINE_MAX));
	}
	lck_mtx_unlock(panel_lock);
	*brightness_out = (int32_t)fine;
	*aor_ratio_out = (int32_t)(((uint64_t)aor * 100000ULL / HA9_V_TOTAL + 5ULL) / 10ULL);
	return true;
}

void hakios_s6e3ha9_als_update(uint32_t lux);

/* Ambient light sample from BCM4775 SSP TMD4910 -> filtered, hysteretic auto-brightness ramp. */
void
hakios_s6e3ha9_als_update(uint32_t lux)
{
	uint32_t clux = lux > 100000u ? 100000u : lux;
	uint32_t in_x16 = clux << 4;
	uint32_t filt, aor = 0;
	int level = 0, bias_snap = 0;
	bool kick = false, do_log = false, did_immediate = false, ok = true;

	if (dsim == 0 || panel_lock == NULL) {
		return;
	}
	lck_mtx_lock(panel_lock);
	if (!als_have_sample) {
		als_filt_x16 = in_x16;
		als_have_sample = true;
	} else if (in_x16 > als_filt_x16) {
		uint32_t d = in_x16 - als_filt_x16;

		als_filt_x16 += (d + 3u) / 4u;          /* faster brighten (~0.8 s at 5 Hz) */
	} else if (in_x16 < als_filt_x16) {
		uint32_t d = als_filt_x16 - in_x16;

		als_filt_x16 -= (d + 9u) / 10u;         /* slower dim (~2 s) to ignore brief shadows */
	}
	filt = (als_filt_x16 + 8u) >> 4;
	if (!auto_brightness || !panel_write || panel_asleep || cur_fine < 0) {
		lck_mtx_unlock(panel_lock);
		return;
	}
	uint64_t now = mach_absolute_time();
	if (manual_hold_until != 0 && now < manual_hold_until) {
		lck_mtx_unlock(panel_lock);
		return;
	}
	if (als_have_anchor) {
		uint32_t diff = filt > als_anchor_lux ? filt - als_anchor_lux : als_anchor_lux - filt;
		uint32_t thresh = als_anchor_lux / 5u;  /* 20% relative hysteresis */
		bool dark_drop = (filt <= 1u && als_anchor_lux >= 3u);

		if (thresh < 3u) {
			thresh = 3u;
		}
		if (diff < thresh && !dark_drop) {
			lck_mtx_unlock(panel_lock);
			return;
		}
	}
	level = ha9_auto_curve(filt) + auto_bias;
	if (level < 6) {
		level = 6;
	}
	if (level > 255) {
		level = 255;
	}
	als_anchor_lux = filt;
	als_have_anchor = true;
	int want_fine = level * 100;
	if (want_fine != target_fine) {
		uint64_t second;

		nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
		if (als_log_at == 0 || now - als_log_at >= second) {
			als_log_at = now;
			bias_snap = auto_bias;
			do_log = true;
		}
		target_fine = want_fine;
		auto_target = level;
		auto_seq++;
		ramp_is_auto = true;
		if (!panel_smooth || ramp_call == NULL) {
			ramp_active = false;
			ok = panel_write_fine_locked(target_fine, false, &aor);
			did_immediate = true;
		} else if (!ramp_active && cur_fine != target_fine) {
			ramp_active = true;
			kick = true;
		}
	}
	lck_mtx_unlock(panel_lock);

	if (do_log) {
		say("s6e3ha9: auto-brightness: lux=%u (filt=%u) -> level=%d (bias=%d)\n", lux, filt, level, bias_snap);
	}
	if (did_immediate) {
		panel_log_result(level, aor, ok);
	}
	if (kick) {
		thread_call_enter(ramp_call);
	}
}

static int
panel_set(int level)
{
	bool kick = false, auto_sync;

	if (dsim == 0 || level < 0 || level > 255) {
		return EINVAL;
	}
	if (!panel_write) {
		static uint64_t said_at;
		uint64_t now = mach_absolute_time(), second;

		panel_level = level;
		nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
		if (said_at == 0 || now - said_at >= second) {
			say("s6e3ha9: brightness %d requested; panel_write=0, no panel packet sent\n", level);
			said_at = now;
		}
		return 0;
	}
	if (!panel_smooth || ramp_call == NULL) {
		lck_mtx_lock(panel_lock);
		auto_sync = auto_brightness && auto_target >= 0 && level >= auto_target - 2 && level <= auto_target + 2;
		if (auto_sync) {
			ramp_is_auto = true;
		} else {
			ramp_is_auto = false;
			manual_hold_until = deadline_us(5000000ULL);
			if (als_have_sample) {
				uint32_t filt = (als_filt_x16 + 8u) >> 4;
				int b = level - ha9_auto_curve(filt);

				if (b < -100) {
					b = -100;
				}
				if (b > 100) {
					b = 100;
				}
				auto_bias = b;
				als_anchor_lux = filt;
				als_have_anchor = true;
			}
		}
		lck_mtx_unlock(panel_lock);
		return panel_set_now(level, false);
	}
	lck_mtx_lock(panel_lock);
	auto_sync = auto_brightness && auto_target >= 0 && level >= auto_target - 2 && level <= auto_target + 2;
	if (auto_sync) {
		ramp_is_auto = true;
	} else {
		ramp_is_auto = false;
		manual_hold_until = deadline_us(5000000ULL);
		if (als_have_sample) {
			uint32_t filt = (als_filt_x16 + 8u) >> 4;
			int b = level - ha9_auto_curve(filt);

			if (b < -100) {
				b = -100;
			}
			if (b > 100) {
				b = 100;
			}
			auto_bias = b;
			als_anchor_lux = filt;
			als_have_anchor = true;
		}
	}
	if (cur_fine < 0) {
		/* First set with unknown initial panel brightness: apply immediately as baseline. */
		uint32_t aor = 0;
		bool ok;

		target_fine = level * 100;
		ramp_active = false;
		ok = panel_write_fine_locked(target_fine, false, &aor);
		lck_mtx_unlock(panel_lock);
		panel_log_result(level, aor, ok);
		return ok ? 0 : EIO;
	}
	target_fine = level * 100;
	if (!panel_asleep && !ramp_active && cur_fine != target_fine) {
		ramp_active = true;
		kick = true;
	}
	lck_mtx_unlock(panel_lock);
	if (kick) {
		thread_call_enter(ramp_call);
	}
	return 0;
}

static const char *const brightness_programs[] = { "/System/Library/CoreServices/SpringBoard.app/SpringBoard",
	                                           "/usr/libexec/backboardd", NULL };

static int
panel_sysctl_auto(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = auto_brightness, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if ((error = hakios_dev_open_check("kern.hakios.auto_brightness", brightness_programs)) != 0) {
		return error;
	}
	auto_brightness = value != 0;
	return 0;
}

static int
panel_sysctl_brightness(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = panel_level, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if ((error = hakios_dev_open_check("kern.hakios.brightness", brightness_programs)) != 0) {
		return error;
	}
	return panel_set(value);
}

static int
panel_sysctl_write(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = panel_write, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if ((error = hakios_dev_strict_root("kern.hakios.panel_write")) != 0) {
		return error;
	}
	panel_write = value;
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY | CTLFLAG_KERN,
    NULL, 0,
    panel_sysctl_brightness, "I", "the panel's brightness, 0-255 (-1: never set); writing sets it (Galaxy S10, panel=1)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, panel_write, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY | CTLFLAG_KERN,
    NULL, 0, panel_sysctl_write, "I", "allow S6E3HA9 brightness packets (defaults on; set 0 for read-only diagnostics)");
SYSCTL_INT(_kern_hakios, OID_AUTO, panel_smooth, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &panel_smooth, 0,
    "S6E3HA9 60 Hz smooth brightness ramp with sub-level AOR interpolation (1 on, 0 immediate)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, auto_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY |
    CTLFLAG_KERN, NULL, 0, panel_sysctl_auto, "I",
    "S6E3HA9 automatic brightness from BCM4775 ALS (1 on, 0 off); SpringBoard/backboardd may write it");
SYSCTL_INT(_kern_hakios, OID_AUTO, auto_target, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &auto_target, 0,
    "S6E3HA9 latest auto-brightness target 0-255 (-1 none yet), for SpringBoard slider sync");
SYSCTL_UINT(_kern_hakios, OID_AUTO, auto_seq, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &auto_seq, 0,
    "S6E3HA9 auto-brightness update sequence counter, for SpringBoard slider sync");
SYSCTL_UINT(_kern_hakios, OID_AUTO, panel_id, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &panel_id, 0,
    "S6E3HA9 panel ID read at startup");
SYSCTL_UINT(_kern_hakios, OID_AUTO, panel_failures, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &panel_failures, 0,
    "S6E3HA9 brightness packet failures");
SYSCTL_UINT(_kern_hakios, OID_AUTO, panel_read_failures, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &read_failures, 0,
    "S6E3HA9 read failures");

int hakios_s6e3ha9_power(bool on);

int
hakios_s6e3ha9_power(bool on)
{
	static const uint8_t key1_on[] = { 0x9F, 0xA5, 0xA5 }, key1_off[] = { 0x9F, 0x5A, 0x5A };
	static const uint8_t display_off[] = { 0x28 }, sleep_in[] = { 0x10 }, sleep_out[] = { 0x11 }, display_on[] = { 0x29 };
	bool first, second;
	int level;

	if (!panel_sleep || dsim == 0 || panel_lock == NULL) {
		return ENODEV;
	}
	lck_mtx_lock(panel_lock);
	if (on == !panel_asleep) {
		lck_mtx_unlock(panel_lock);
		return 0;
	}
	if (!on) {
		ramp_active = false;
		first = dsim_send(key1_on, sizeof(key1_on)) && dsim_send(display_off, sizeof(display_off));
		first = dsim_send(key1_off, sizeof(key1_off)) && first;
		delay(20 * 1000);
		second = dsim_send(key1_on, sizeof(key1_on)) && dsim_send(sleep_in, sizeof(sleep_in));
		second = dsim_send(key1_off, sizeof(key1_off)) && second;
		delay(100 * 1000);
		panel_asleep = true;
		last_sent_row = -1;
		last_sent_aor = UINT32_MAX;
		level = target_fine >= 0 ? (target_fine + 50) / 100 : panel_level;
	} else {
		first = dsim_send(key1_on, sizeof(key1_on)) && dsim_send(sleep_out, sizeof(sleep_out));
		first = dsim_send(key1_off, sizeof(key1_off)) && first;
		delay(30 * 1000);
		panel_asleep = false;
		last_sent_row = -1;
		last_sent_aor = UINT32_MAX;
		level = target_fine >= 0 ? (target_fine + 50) / 100 : panel_level;
		second = true;
	}
	lck_mtx_unlock(panel_lock);
	if (!on && ramp_call != NULL) {
		(void)thread_call_cancel(ramp_call);
	}
	if (on) {
		if (level >= 0) {
			(void)panel_set_now(level, true);
		}
		lck_mtx_lock(panel_lock);
		delay(20 * 1000);
		second = dsim_send(key1_on, sizeof(key1_on)) && dsim_send(display_on, sizeof(display_on));
		second = dsim_send(key1_off, sizeof(key1_off)) && second;
		lck_mtx_unlock(panel_lock);
	}
	say("s6e3ha9: panel_sleep: %s: %s %s, %s %s (brightness %d; FIFOCTRL %x, INTSRC %x)\n", on ? "screen on" : "screen off",
	    on ? "sleep-out (11)" : "display off (28)", first ? "sent" : "NOT SENT", on ? "display on (29)" : "sleep-in (10)",
	    second ? "sent" : "NOT SENT", level, rd(DSIM_FIFOCTRL), rd(DSIM_INTSRC));
	return first && second ? 0 : EIO;
}

void
hakios_s6e3ha9_init(void)
{
	uint32_t enabled = 0, level = 0, mode = 2, write_arg;

	if (!PE_parse_boot_argn("panel", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	panel_lock = lck_mtx_alloc_init(lck_grp_alloc_init("s6e3ha9", LCK_GRP_ATTR_NULL), LCK_ATTR_NULL);
	ramp_call = thread_call_allocate_with_options(panel_ramp_tick, NULL, THREAD_CALL_PRIORITY_KERNEL,
	    THREAD_CALL_OPTIONS_ONCE);
	dsim = ml_io_map(DSIM_PA, 0x1000);
	if (dsim == 0) {
		say("s6e3ha9: cannot map the DSIM at 0x%lx\n", DSIM_PA);
		return;
	}
	(void)PE_parse_boot_argn("panel_gamma", &mode, sizeof(mode));
	panel_write = 1;
	if (PE_parse_boot_argn("panel_write", &write_arg, sizeof(write_arg))) {
		panel_write = write_arg != 0;
	}
	{
		uint32_t ab_arg = 0;

		if (PE_parse_boot_argn("auto_brightness", &ab_arg, sizeof(ab_arg))) {
			auto_brightness = ab_arg != 0;
		}
	}
	say("s6e3ha9: DSIM0 @0x%lx: FIFOCTRL %x, INTSRC %x; panel_gamma=%u; panel_write=%d; auto_brightness=%d; kern.hakios.brightness sets brightness\n",
	    DSIM_PA, rd(DSIM_FIFOCTRL), rd(DSIM_INTSRC), mode, panel_write, auto_brightness);
	if (mode >= 1) {
		panel_gamma_init(mode);
	}
	(void)hakios_panel_register("s6e3ha9", panel_set);
	(void)PE_parse_boot_argn("panel_sleep", &panel_sleep, sizeof(panel_sleep));
	if (panel_sleep) {
		say("s6e3ha9: panel_sleep=%u: iOS display off/on puts the panel to sleep (28, 10) and wakes it (11, 29)\n",
		    panel_sleep);
	}
	if (PE_parse_boot_argn("panel_brightness", &level, sizeof(level))) {
		int error = panel_set((int)level);

		if (gamma_ready && level <= 255) {
			say("s6e3ha9: brightness %u: %s (row %u nits, AOR 0x%04x)\n", level, error == 0 ? "sent" :
			    "NOT SENT", (unsigned)ha9_rows[ha9_row_of_level((int)level)].nits, ha9_aor[level]);
		} else {
			say("s6e3ha9: brightness %u: %s\n", level, error == 0 ? "sent" : "NOT SENT");
		}
	}
}
