#define HAKIOS_SOC_FIXED
/*
 * The Galaxy S9's keys, read from the ALIVE GPIO block, as button records for /dev/hakios-touch. Only with exynos_keys=1.
 *
 * Each pin is pulled up on the board and grounded by its key, so it reads 0 while held:
 *   volume up    gpa0 pin 3
 *   volume down  gpa0 pin 4
 *   Bixby        gpa0 pin 6
 *   power        gpa2 pin 4   (KEY_POWER in Samsung's exynos9820-beyond1lte_kor_26.dts gpio_keys)
 * A bank is CON +0x00 (a nibble per pin: 0 input, 0xF its wakeup interrupt), DAT +0x04, PUD +0x08, DRV +0x0C. DAT gives
 * the level whether the pin is an input or an interrupt.
 *
 * gl970: power was once read from the S2MPS19's PWRON edge bits (INT1 0x01/0x02), but that PMIC interrupt
 * bounces on the S10 (gl967 log: "power up (INT1 02)" then 89 ms later "power down (INT1 01)" with no release)
 * and cannot give a clean down/up pair. The S10's real power key is the gpa2-4 GPIO, as in Android's gpio_keys.
 *
 * Read only: the firmware has left the pins as Android wants them. A pin set to anything else is not taken for a key
 * (power, the side button, falls back to input mode if its pin was left in another state).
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
#include <sys/hakios.xnu.h>

#define ALIVE_PA        EXYNOS_GPIO_ALIVE_PA    /* pinctrl@15850000: the ALIVE GPIO block */
#define ALIVE_SIZE      0x1000
#define BANK_GPA0       EXYNOS_KEYS_BANK_GPA0
#define BANK_GPA2       EXYNOS_KEYS_BANK_GPA2
#define BANK_CON        0x00
#define BANK_DAT        0x04
#define BANK_PUD        0x08

#define POLL_MS         10

static struct key {
	uint32_t bank, pin;
	uint32_t button;                /* HAKIOS_BUTTON_* */
	bool usable;                    /* the pin is an input or its interrupt */
	bool live;                      /* seen released: what it says is believed */
	bool held;                      /* as last reported */
	bool last;                      /* the previous look */
} keys[] = {
	/* (hakios, metal 380) THE PINS AS THE PHONE ANSWERS. beyond1lte_eur_open_20.dts puts volume
	 * down on gpa0-3, up on gpa0-6 and Bixby on gpa0-4; pressed on the phone, 379 reported exactly
	 * the wrong three -- the key that answered "down" was the one the user called up, and the key
	 * that answered "up" was Bixby's. So this board is gpa0-3 volume up, gpa0-4 volume down,
	 * gpa0-6 Bixby. (gl970) Power is gpa2-4, KEY_POWER GPIO_ACTIVE_LOW in Samsung's beyond1lte dts.
	 */
	{ BANK_GPA0, 3, HAKIOS_BUTTON_VOLUME_UP },
	{ BANK_GPA0, 4, HAKIOS_BUTTON_VOLUME_DOWN },
	{ BANK_GPA0, 6, HAKIOS_BUTTON_HOME },
	{ BANK_GPA2, 4, HAKIOS_BUTTON_LOCK },
};
#define NKEYS (sizeof(keys) / sizeof(keys[0]))

static vm_offset_t alive;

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
			}
			continue;
		}
		if (now != k->held) {
			k->held = now;
			hakios_touch_post(now ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->button, 0, 0);
		}
	}
}

static void
keys_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t gpa0, gpa2;

	alive = ml_io_map(ALIVE_PA, ALIVE_SIZE);
	if (alive == 0) {
		thread_terminate(current_thread());
		return;
	}
	/* (hakios, metal 375) THE KEY PINS' PULL-UP. Samsung's pinctrl sets pud=1 on the key pins; S10's
	 * firmware left gpa0-3 without it, so it read as held from the first look and no release was ever
	 * believed. gpa2-4 (the power key) is pulled up too.
	 */
	{
		uint32_t *pud0 = (uint32_t *) (alive + BANK_GPA0 + BANK_PUD);
		uint32_t *pud2 = (uint32_t *) (alive + BANK_GPA2 + BANK_PUD);

		*pud0 |= (1u << (2 * 3)) | (1u << (2 * 4)) | (1u << (2 * 6));
		*pud2 |= (1u << (2 * 4));
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	gpa0 = rd(BANK_GPA0 + BANK_DAT);
	gpa2 = rd(BANK_GPA2 + BANK_DAT);
	for (unsigned i = 0; i < NKEYS; i++) {
		struct key *k = &keys[i];
		uint32_t con = (rd(k->bank + BANK_CON) >> (4 * k->pin)) & 0xf;

		/* gl970: the power key's pin is the key itself whatever state the firmware left its mux in:
		 * put it in input mode so DAT reads the switch. */
		if (k->button == HAKIOS_BUTTON_LOCK && con != 0x0 && con != 0xf) {
			uint32_t *creg = (uint32_t *) (alive + k->bank + BANK_CON);

			*creg &= ~(0xfu << (4 * k->pin));
			__asm__ volatile ("dsb sy" ::: "memory");
			con = 0;
		}
		k->usable = con == 0x0 || con == 0xf;
		k->last = key_held(k, gpa0, gpa2);
		k->live = k->usable && !k->last;
	}
	for (;;) {
		keys_poll();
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
