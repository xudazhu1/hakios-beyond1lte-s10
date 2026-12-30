/*
 * hakios_boot_gate.h — Open, event-driven IPC boot prewarm barrier.
 *
 * Any process/dylib that performs boot-time prewarming signals completion via:
 *   hakios_boot_ready_signal("<item>");
 * which sets the Darwin notification state to 1 and posts:
 *   com.hakios.boot.ready.<item>
 *
 * backboardd (inject.c) holds the first BootUI overlay dismissal until every
 * registered item in hakios_boot_gate_default_items[] (plus any extra item names
 * listed line-by-line in /private/var/db/hakios-boot-warm.items) has signaled
 * ready, then immediately releases the Apple logo overlay. A generous safety
 * fuse (HAKIOS_BOOT_GATE_TIMEOUT_SEC) guarantees the boot logo can never hang
 * permanently if an optional daemon or wallpaper extension is absent.
 */
#ifndef HAKIOS_BOOT_GATE_H
#define HAKIOS_BOOT_GATE_H

#include <notify.h>
#include <stdint.h>
#include <stdio.h>

#define HAKIOS_BOOT_READY_PREFIX       "com.hakios.boot.ready."
#define HAKIOS_BOOT_WARM_ITEMS_FILE    "/private/var/db/hakios-boot-warm.items"
#define HAKIOS_BOOT_GATE_MAX_ITEMS     32
#define HAKIOS_BOOT_GATE_TIMEOUT_SEC   15

/* Built-in boot prewarm items waited on before dismissing the Apple boot logo.
 * Adding a new prewarm task only requires:
 *   1) calling hakios_boot_ready_signal("new_item") when it finishes, and
 *   2) listing "new_item" here or in /private/var/db/hakios-boot-warm.items. */
static const char *const hakios_boot_gate_default_items[] = {
	"cawarm",
	"wallpaper",
	"sb",
};

static inline void
hakios_boot_ready_signal(const char *item_name)
{
	char topic[128];
	int tok = 0;

	if (item_name == NULL || item_name[0] == '\0') {
		return;
	}
	if (snprintf(topic, sizeof(topic), "%s%s", HAKIOS_BOOT_READY_PREFIX, item_name) >= (int)sizeof(topic)) {
		return;
	}
	if (notify_register_check(topic, &tok) == NOTIFY_STATUS_OK) {
		(void)notify_set_state(tok, 1);
		(void)notify_post(topic);
		(void)notify_cancel(tok);
	} else {
		(void)notify_post(topic);
	}
}

#endif /* HAKIOS_BOOT_GATE_H */
