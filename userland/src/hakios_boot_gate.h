/*
 * hakios_boot_gate.h — Open, event-driven IPC boot prewarm barrier.
 *
 * Any process/dylib that performs boot-time prewarming signals completion via:
 *   hakios_boot_ready_signal("<item>");
 * which:
 *   1) creates a marker file in /private/var/db/hakios-metal-cache/boot-ready/<item>
 *      (world-writable dir so sandboxed extensions like CollectionsPoster never lose state),
 *   2) posts the Darwin notification com.hakios.boot.ready.<item> to wake backboardd immediately.
 *
 * backboardd (inject.c) clears stale markers from the previous boot on early startup,
 * then holds the first Apple logo overlay dismissal until every registered item in
 * hakios_boot_gate_default_items[] (plus any extra item names listed line-by-line in
 * /private/var/db/hakios-boot-warm.items) is ready. While holding, it resets the user
 * idle timer every second so the Apple logo stays brightly lit and never dims/sleeps.
 */
#ifndef HAKIOS_BOOT_GATE_H
#define HAKIOS_BOOT_GATE_H

#include <dirent.h>
#include <fcntl.h>
#include <notify.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define HAKIOS_BOOT_READY_PREFIX       "com.hakios.boot.ready."
#define HAKIOS_BOOT_GATE_RELEASED_NOTE "com.hakios.boot.gate.released"
#define HAKIOS_BOOT_READY_DIR          "/private/var/db/hakios-metal-cache/boot-ready"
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
hakios_boot_ready_ensure_dir(void)
{
	(void)mkdir("/private/var/db/hakios-metal-cache", 0777);
	(void)chmod("/private/var/db/hakios-metal-cache", 0777);
	(void)mkdir(HAKIOS_BOOT_READY_DIR, 0777);
	(void)chmod(HAKIOS_BOOT_READY_DIR, 0777);
}

static inline void
hakios_boot_ready_reset_dir(void)
{
	hakios_boot_ready_ensure_dir();
	DIR *d = opendir(HAKIOS_BOOT_READY_DIR);

	if (d == NULL) {
		return;
	}
	struct dirent *ent;

	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.') {
			continue;
		}
		char path[256];

		if (snprintf(path, sizeof(path), "%s/%s", HAKIOS_BOOT_READY_DIR, ent->d_name) < (int)sizeof(path)) {
			(void)unlink(path);
		}
	}
	closedir(d);
}

static inline int
hakios_boot_ready_check_file(const char *item_name)
{
	char path[256];

	if (item_name == NULL || item_name[0] == '\0') {
		return 0;
	}
	if (snprintf(path, sizeof(path), "%s/%s", HAKIOS_BOOT_READY_DIR, item_name) >= (int)sizeof(path)) {
		return 0;
	}
	return access(path, F_OK) == 0 ? 1 : 0;
}

static inline void
hakios_boot_ready_signal(const char *item_name)
{
	char path[256];
	char topic[128];

	if (item_name == NULL || item_name[0] == '\0') {
		return;
	}
	hakios_boot_ready_ensure_dir();
	if (snprintf(path, sizeof(path), "%s/%s", HAKIOS_BOOT_READY_DIR, item_name) < (int)sizeof(path)) {
		int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0666);

		if (fd >= 0) {
			(void)write(fd, "1\n", 2);
			close(fd);
		}
	}
	if (snprintf(topic, sizeof(topic), "%s%s", HAKIOS_BOOT_READY_PREFIX, item_name) < (int)sizeof(topic)) {
		(void)notify_post(topic);
	}
}

#endif /* HAKIOS_BOOT_GATE_H */
