#define HAKIOS_SOC_FIXED
/*
 * The Galaxy S9's keys, read from the ALIVE GPIO block, as button records for /dev/hakios-touch. Only with exynos_keys=1.
 *
 * Each pin is pulled up on the board and grounded by its key, so it reads 0 while held:
 *   volume up    gpa0 pin 3
 *   volume down  gpa0 pin 4
 *   Bixby        gpa0 pin 6
 *   power        gpa2 pin 4
 * A bank is CON +0x00 (a nibble per pin: 0 input, 0xF its wakeup interrupt), DAT +0x04, PUD +0x08, DRV +0x0C. DAT gives
 * the level whether the pin is an input or an interrupt.
 *
 * Read only: the firmware has left the pins as Android wants them. A pin set to anything else is not taken for a key.
 *
 * A thread polls DAT at 100 Hz and takes a change when two reads agree (Android debounces for 5 ms). A key seen held
 * before it was ever released is ignored until it is. Power is the side button (HAKIOS_BUTTON_LOCK); Bixby, which an
 * iPhone X does not have, is home (HAKIOS_BUTTON_HOME).
 *
 * Sources: the phone's device tree (gpio_keys), pinctrl-exynos.c of Samsung's GPL kernel, and Project Silicium's starlte
 * UEFI (KeypadDeviceLib.c), which reads the same bits.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>

/* (every line to the loader's log as well, as the other drivers do: see hakios.buttons.c) */

#define ALIVE_PA        EXYNOS_GPIO_ALIVE_PA    /* pinctrl@14050000: the ALIVE GPIO block */
#define ALIVE_SIZE      0x1000
#define BANK_GPA0       EXYNOS_KEYS_BANK_GPA0
#define BANK_GPA2       EXYNOS_KEYS_BANK_GPA2
#define BANK_CON        0x00
#define BANK_DAT        0x04
#define BANK_PUD        0x08

#define POLL_MS         10
#define MINUTE_TICKS    (60 * 1000 / POLL_MS)

static struct key {
	const char *name;
	uint32_t bank, pin;
	uint32_t button;                /* HAKIOS_BUTTON_* */
	bool usable;                    /* the pin is an input or its interrupt */
	bool live;                      /* seen released: what it says is believed */
	bool held;                      /* as last reported */
	bool last;                      /* the previous look */
	uint32_t presses;
} keys[] = {
	/* (hakios, metal 380) THE PINS AS THE PHONE ANSWERS. beyond1lte_eur_open_20.dts puts volume
	 * down on gpa0-3, up on gpa0-6 and Bixby on gpa0-4; pressed on the phone, 379 reported exactly
	 * the wrong three -- the key that answered "down" was the one the user called up, and the key
	 * that answered "up" was Bixby's. So this board is gpa0-3 volume up, gpa0-4 volume down,
	 * gpa0-6 Bixby. Power is not a gpio key: it is the PMIC's KPDPWR (max77705), still to come.
	 */
	{ "volume-up", BANK_GPA0, 3, HAKIOS_BUTTON_VOLUME_UP },
	{ "volume-down", BANK_GPA0, 4, HAKIOS_BUTTON_VOLUME_DOWN },
	{ "bixby", BANK_GPA0, 6, HAKIOS_BUTTON_HOME },
};
#define NKEYS (sizeof(keys) / sizeof(keys[0]))

static vm_offset_t alive;

/* (hakios, metal 389) the side key is not a GPIO: it is the S2MPS19's PWRON, its INT1 (register 0x00,
 * bit 0 pressed and bit 1 released; Samsung's drivers/mfd/s2mps19_irq.c), through the APM. Read every
 * 100 ms, which is what clears the bits, so a press between two looks is not lost.
 */
static uint32_t power_presses;

static inline uint32_t
rd(uint32_t off)
{
	return *(volatile uint32_t *)(alive + off);
}

/* held: the pin at 0 */
static bool
key_held(const struct key *k, uint32_t gpa0, uint32_t gpa2)
{
	return (((k->bank == BANK_GPA0 ? gpa0 : gpa2) >> k->pin) & 1) == 0;
}

static void
keys_poll(void)
{
	uint32_t gpa0 = rd(BANK_GPA0 + BANK_DAT), gpa2 = rd(BANK_GPA2 + BANK_DAT);


	for (unsigned i = 0; i < NKEYS; i++) {
		struct key *k = &keys[i];
		bool now = key_held(k, gpa0, gpa2);

		if (!k->usable) {
			continue;
		}
		if (now != k->last) {
			k->last = now;          /* one look: wait for a second that agrees */
			continue;
		}
		if (!k->live) {
			if (!now) {
				k->live = true;
				say("exynos_keys: %s seen released: watching it\n", k->name);
			}
			continue;
		}
		if (now != k->held) {
			k->held = now;
			if (now) {
				k->presses++;
			}
			hakios_touch_post(now ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->button, 0, 0);
			say("exynos_keys: %s %s\n", k->name, now ? "down" : "up");
		}
	}

	/* (hakios, metal 389) the side key's own bits: S2MPS19's INT1, register 0x00 (the PMIC's block 1,
	 * register 1 in this driver's naming: Samsung's own table, drivers/mfd/s2mps19_irq.c, has
	 * PWRONF_INT1 on bit 0, PWRONR_INT1 on bit 1 and PWRON1S_INT1 -- a second held -- on bit 6).
	 * The register is the interrupt's, so a bit stays up from the press until it is read and reading
	 * it is what clears it: every press between two looks is in it. What 382..388 looked at was
	 * register 0x01, which is INT2 -- AC (charger) interrupts, nothing to do with the key, and steady
	 * enough that no press could ever have been seen there.
	 */
	{
		static unsigned looks;
		uint8_t v = 0;

		if (++looks % 10 == 0 && hakios_acpm_pmic_read(1, 0x00, &v) == 0 && v != 0) {
			if (v & 0x01) {
				power_presses++;
				hakios_touch_post(HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 0, 0);
				say("exynos_keys: power down (INT1 %02x)\n", v);
			}
			if (v & 0x02) {
				hakios_touch_post(HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0);
				say("exynos_keys: power up (INT1 %02x)\n", v);
			}
			if (v & 0x40) {
				say("exynos_keys: power held a second (INT1 %02x)\n", v);
			}
		}
	}
}

static void
keys_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t gpa0, gpa2;

	alive = ml_io_map(ALIVE_PA, ALIVE_SIZE);
	if (alive == 0) {
		say("exynos_keys: cannot map the ALIVE GPIO block at 0x%lx\n", ALIVE_PA);
		thread_terminate(current_thread());
		return;
	}
	/* (hakios, metal 375) THE VOLUME PINS' PULL-UP. Samsung's pinctrl sets pud=1 on gpa0-3 and
	 * gpa0-4; S10's firmware left gpa0-3 without it, so it read as held from the first look and
	 * no release was ever believed. Written once here, and the "reads as held" line below says
	 * whether it took.
	 */
	{
		uint32_t *pud = (uint32_t *) (alive + BANK_GPA0 + BANK_PUD);

		*pud |= (1u << (2 * 3)) | (1u << (2 * 4)) | (1u << (2 * 6));
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	gpa0 = rd(BANK_GPA0 + BANK_DAT);
	gpa2 = rd(BANK_GPA2 + BANK_DAT);
	for (unsigned i = 0; i < NKEYS; i++) {
		struct key *k = &keys[i];
		uint32_t con = (rd(k->bank + BANK_CON) >> (4 * k->pin)) & 0xf;

		k->usable = con == 0x0 || con == 0xf;
		k->last = key_held(k, gpa0, gpa2);
		k->live = k->usable && !k->last;
		say("exynos_keys: %s: bank 0x%x pin %u, CON %x (%s), %s\n", k->name, k->bank, k->pin, con,
		    con == 0 ? "input" : con == 0xf ? "interrupt" : "SOMETHING ELSE: not a key here, left alone",
		    k->last ? "reads as held: believed once it has been seen released" : "released");
	}
	(void) hakios_acpm_init(say);
	say("exynos_keys: watching every %u ms: power is the side button, Bixby the home button\n", POLL_MS);
	for (unsigned tick = 1;; tick++) {
		keys_poll();
		/* (hakios, metal 381) WHICH PMIC REGISTER MOVES: the side key is not a GPIO on this phone,
		 * it is the S2MPS19's PWRON, reached through the APM (ACPM). This reads the PMIC's first
		 * blocks twice a second and prints a register whose value changed: press the side key and
		 * the line names the block and the register. Remove with the answer.
		 */
		if (tick % 50 == 0) {
			static uint8_t was[3][16];
			static bool began;

			for (unsigned t = 0; t < 3; t++) {
				for (unsigned r = 0; r < 16; r++) {
					uint8_t v = 0;

					if (hakios_acpm_pmic_read(t, r, &v) == 0 && began && v != was[t][r])
						say("exynos_keys: pmic type %u reg %02x: %02x (was %02x)\n", t, r, v, was[t][r]);
					was[t][r] = v;
				}
			}
			began = true;
		}
		if (tick % MINUTE_TICKS == 0) {
			say("exynos_keys: a minute: presses volume-up %u, volume-down %u, bixby %u\n",
			    keys[0].presses, keys[1].presses, keys[2].presses);
		}
		delay_for_interval(POLL_MS, NSEC_PER_MSEC);
	}
}

void
hakios_exynos_keys_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("exynos_keys", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
