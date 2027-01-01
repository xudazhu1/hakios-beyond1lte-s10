/*
 * What the drivers share, kept apart from any one of them, so that each can be left out of the kernel on its own
 * (drivers/<subsystem>/conf, CONFIG_HAKIOS_*: docs/drivers-config.md).
 *
 *   the locks      of the hardware several drivers take turns at: the PMIC arbiter (the buttons, the flashlight, the
 *                  camera's regulators, the PMIC survey), the always-on processor's mailbox, the shared memory's
 *                  allocation and RPMh's sequencer (the Wi-Fi, audio DSP and modem bring-ups, the touch screen's
 *                  supply), and the SMMU's free match registers (Wi-Fi, sound, camera, modem). They were in
 *                  hakios.buttons.c and hakios.wifi.c, which the others then needed in the kernel to link.
 *   kern.hakios    the sysctl node the drivers hang theirs under (it was hakios.battery.c's)
 *   the list       of the drivers this kernel was built with: sysctl kern.hakios.drivers, and a line in the boot log,
 *                  so that a run says what was in it (hakios.drivers.h is made by tools/hakios-config.py kernel).
 */
#include <IOKit/IOLib.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.log.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.xnu.h>
#include <sys/hakios.input.h>
#include <vm/vm_kern.h>

#include "hakios.drivers.h"

/* kern.hakios: the node every driver of this port hangs its sysctls under (it was hakios.battery.c's) */
SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "redwood phone bits");

static LCK_GRP_DECLARE(hakios_platform_lock_group, "hakios-platform");

/*
 * One transfer at a time through the PMIC arbiter for this system, whoever asks: with two at once the arbiter drops
 * one ("the transfer was dropped"), as Linux never lets happen (one lock for the bus). A spin lock: it is taken
 * around a transfer of some tens of microseconds.
 */
static LCK_SPIN_DECLARE(spmi_lock, &hakios_platform_lock_group);

void
hakios_spmi_lock(void)
{
	lck_spin_lock(&spmi_lock);
}

void
hakios_spmi_unlock(void)
{
	lck_spin_unlock(&spmi_lock);
}

/*
 * What the DSPs' starts use while another may be at work beside them: the mailbox to the always-on processor, one
 * message at a time, and the allocation of items in the shared memory (whose hardware lock both take under the same
 * number, so it does not keep the two apart); RPMh's sequencer (TCS 0 of the RSC); a free match register and context
 * of the SMMU, found and taken.
 */
LCK_MTX_DECLARE(hakios_aop_mailbox_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_smem_alloc_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_rsc_lock, &hakios_platform_lock_group);
LCK_MTX_DECLARE(hakios_smmu_lock, &hakios_platform_lock_group);

static char hakios_drivers_string[] = HAKIOS_DRIVERS_LIST;
const char hakios_builtin_args[] = HAKIOS_BUILTIN_ARGS;     /* pexpert/gen/bootargs.c, after the command line */

SYSCTL_STRING(_kern_hakios, OID_AUTO, drivers, CTLFLAG_RD | CTLFLAG_LOCKED, hakios_drivers_string, 0,
    "the drivers this kernel was built with (CONFIG_HAKIOS_* of its configuration, lowercase)");

extern volatile int hakios_fps_osd_visible;
extern void hakios_fps_overlay_erase(void);
extern void hakios_fps_overlay_redraw(void);

static int
hakios_fps_visible_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	int val = hakios_fps_osd_visible ? 1 : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		int next = val ? 1 : 0;
		hakios_fps_osd_visible = next;
		if (next == 0) {
			hakios_fps_overlay_erase();
		} else {
			hakios_fps_overlay_redraw();
		}
	}
	return err;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, fps_visible, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, hakios_fps_visible_sysctl, "I", "show or hide the top-left FPS/CPU OSD");

extern void halt_all_cpus(boolean_t reboot);    /* osfmk/arm64/machine_routines.c */

/* reset_test=N: a test of the reset path (and its marker), N seconds after boot. */
static void
hakios_reset_test_thread(void *arg, __unused wait_result_t w)
{
	uint32_t seconds = (uint32_t)(uintptr_t)arg;

	IOSleep(seconds * 1000);
	printf("hakios: reset_test: %u s, a reset through halt_all_cpus\n", seconds);
	halt_all_cpus(TRUE);
}

static void
hakios_reset_test(void)
{
	uint32_t seconds = 0;
	thread_t thread;

	if (PE_parse_boot_argn("reset_test", &seconds, sizeof(seconds)) && seconds != 0) {
		if (kernel_thread_start(hakios_reset_test_thread, (void *)(uintptr_t)seconds, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_reset_test);

/*
 * S2MPS19 WTSR/SMPL (RTC register 0x01 bits 6 and 7, CAPSEL 0x03 bit 3): S-Boot leaves WTSR/SMPL armed and nothing in
 * this kernel feeds them; when PS_HOLD goes low the PMIC cuts power and the WTSR/SMPL timer then powers the phone
 * back on about 20 s later. Samsung's RTC driver clears them during shutdown (s2m_rtc_shutdown); clear them over ACPM
 * before the APM is stopped and PS_HOLD is dropped. (Same S2MPS19 fix as Galaxy S20 mainline, z3s-mainline-linux
 * docs/POWEROFF.md: ACPM channel 2, RTC type 0x02, register 0x01.)
 */
static int
hakios_quiet_say(__unused const char *format, ...)
{
	return 0;
}

void
hakios_pmic_wtsr_clear(void)
{
	uint8_t v = 0, v3 = 0;

	if (!hakios_acpm_init(hakios_quiet_say)) {
		return;
	}
	if (hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_RTC, 0x01, &v) == 0 && (v & 0xc0) != 0) {
		(void)hakios_acpm_pmic_write(HAKIOS_ACPM_PMIC_RTC, 0x01, (uint8_t)(v & ~0xc0));
	}
	if (hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_RTC, 0x03, &v3) == 0 && (v3 & 0x08) != 0) {
		(void)hakios_acpm_pmic_write(HAKIOS_ACPM_PMIC_RTC, 0x03, (uint8_t)(v3 & ~0x08));
	}
}

/*
 * wtsr_off=1: the S2MPS19's RTC watchdog (WTSR, RTC register 0x01 bit 6) and SMPL (bit 7), left armed by S-Boot, are
 * cleared over ACPM. The WTSR resets the AP when it expires, which on this port is what a PINRESET is, and nothing here
 * had fed it.
 */
static void
hakios_pmic_wtsr(void)
{
	uint32_t on = 0, src_read = 0;
	uint8_t v = 0;

	if ((!PE_parse_boot_argn("wtsr_off", &on, sizeof(on)) || on == 0) &&
	    (!PE_parse_boot_argn("pmic_src", &src_read, sizeof(src_read)) || src_read == 0)) {
		return;
	}
	if (!hakios_acpm_init(hakios_say)) {
		hakios_say("wtsr: no ACPM on this SoC\n");
		return;
	}
	{
		uint32_t dump = 0;

		if (PE_parse_boot_argn("acpm_log", &dump, sizeof(dump)) && dump != 0) {
			hakios_acpm_log_dump(hakios_say);
		}
	}
	{
		uint8_t src = 0;

		if (hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x10, &src) == 0) {
			hakios_say("pmic: PWRONSRC %02x (SMPL %s, WTSR %s, MRST %s)\n", src, (src & 0x40) ? "yes" : "no",
			    (src & 0x80) ? "yes" : "no", (src & 0x08) ? "yes" : "no");
		} else {
			hakios_say("pmic: PWRONSRC cannot be read\n");
		}
		if (hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x11, &src) == 0) {
			hakios_say("pmic: OFFSRC %02x\n", src);
		}
		/* The latched interrupt registers: which warning fired before this reset (reading clears it) */
		{
			uint8_t i1 = 0, i2 = 0, i3 = 0, i4 = 0, i5 = 0, i6 = 0, i7 = 0;
			uint8_t s1 = 0, s2 = 0, c1 = 0, c2 = 0, c3 = 0;

			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x00, &i1);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x01, &i2);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x02, &i3);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x03, &i4);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x04, &i5);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x05, &i6);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x06, &i7);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x0e, &s1);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x0f, &s2);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x14, &c1);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x15, &c2);
			(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x16, &c3);
			hakios_say("pmic: the interrupts at boot: INT %02x %02x %02x %02x %02x %02x %02x; STATUS %02x %02x; "
			    "CTRL %02x %02x %02x\n", i1, i2, i3, i4, i5, i6, i7, s1, s2, c1, c2, c3);
		}
	}
	if (!on) {
		return;         /* pmic_src=1: read only, nothing cleared */
	}
	if (hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_RTC, 0x01, &v) != 0) {
		hakios_say("wtsr: the RTC's 0x01 cannot be read\n");
		return;
	}
	hakios_say("wtsr: the RTC's 0x01 is %02x (WTSR %s, SMPL %s)\n", v, (v & 0x40) ? "armed" : "off", (v & 0x80) ? "armed" : "off");
	if ((v & 0xc0) != 0) {
		uint8_t want = (uint8_t)(v & ~0xc0), back = 0;
		int error = hakios_acpm_pmic_write(HAKIOS_ACPM_PMIC_RTC, 0x01, want);

		(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_RTC, 0x01, &back);
		hakios_say("wtsr: wrote %02x (%d), it reads %02x\n", want, error, back);
	}
}
/* pmic_irq=SECONDS: the S2MPS19's latched interrupts, read that often (a line only when one is set) */
static void
hakios_pmic_int_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t every = 0;

	(void)PE_parse_boot_argn("pmic_irq", &every, sizeof(every));
	for (;;) {
		uint8_t i1 = 0, i2 = 0, i3 = 0, i4 = 0, i5 = 0, i6 = 0, i7 = 0;

		IOSleep(every * 1000);
		if (!hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x00, &i1) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x01, &i2) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x02, &i3) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x03, &i4) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x04, &i5) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x05, &i6) &&
		    !hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, 0x06, &i7) &&
		    (i1 | i2 | i3 | i4 | i5 | i6 | i7) != 0) {
			hakios_say("pmic: the interrupts now: INT %02x %02x %02x %02x %02x %02x %02x\n", i1, i2, i3, i4, i5, i6, i7);
		}
	}
}

static void
hakios_pmic_irq_start(void)
{
	uint32_t every = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("pmic_irq", &every, sizeof(every)) || every < 1 || every > 60) {
		return;
	}
	if (!hakios_acpm_init(hakios_say)) {
		return;
	}
	if (kernel_thread_start(hakios_pmic_int_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_pmic_irq_start);
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_pmic_wtsr);

/* the APM's TMU's last reading, Celsius; -273 until one. cpufreq_gov_acpm_temp=1 feeds it to the governor where the
   TMU driver has no zones (the Exynos 9820 here). */
static volatile int32_t acpm_tmu_c = -273;

int32_t
hakios_acpm_tmu_celsius(void)
{
	return __atomic_load_n(&acpm_tmu_c, __ATOMIC_RELAXED);
}

/* acpm_tmu=1: the APM's TMU (channel 9, d2s exynos9820.dts), zone 0 every 5 s, from the thread */
static void
hakios_acpm_tmu_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t ch = (uint32_t)(uintptr_t)arg;
	int inited = 0;

	for (;;) {
		uint32_t r[4] = { 0, 0, 0, 0 };

		IOSleep(5000);
		if (!inited) {
			int e = hakios_acpm_tmu_send(ch, 0x01, 0, r);

			inited = 1;
			hakios_say("acpm: tmu ch%u: init %d, ret %u (cap %#x)\n", ch, e, (r[1] >> 8) & 0xff,
			    (r[1] >> 8) & 0xff);
		}
		if (hakios_acpm_tmu_send(ch, 0x02, 0, r) == 0) {
			int c = (int)((r[1] >> 24) & 0xff);

			if (c > 0 && c < 150) {
				__atomic_store_n(&acpm_tmu_c, (int32_t)c, __ATOMIC_RELAXED);
			}
			hakios_say("acpm: tmu %d C\n", c);
		}
	}
}

/* acpm_log_watch=SECONDS: the APM's log ring, the entries added since the last look (1 to 60 s) */
static void
hakios_acpm_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t every = (uint32_t)(uintptr_t)arg;

	for (;;) {
		IOSleep(every * 1000);
		hakios_acpm_log_new(hakios_say);
	}
}

static void
hakios_acpm_tmu_start(void)
{
	uint32_t on = 0, watch = 0;
	thread_t thread;

	if (!hakios_acpm_init(hakios_say)) {
		return;
	}
	if (PE_parse_boot_argn("acpm_tmu", &on, sizeof(on)) && on != 0) {
		if (kernel_thread_start(hakios_acpm_tmu_thread, (void *)(uintptr_t)9, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
	if (PE_parse_boot_argn("acpm_log_watch", &watch, sizeof(watch)) && watch >= 1 && watch <= 60) {
		if (kernel_thread_start(hakios_acpm_log_thread, (void *)(uintptr_t)watch, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_acpm_tmu_start);

/* ufs_test=N: N threads reading random 64 KB pieces of SYSTEM through this kernel's own driver, from 10 s on */
static uint8_t ufs_test_buf[8][65536] __attribute__((aligned(4096)));
static volatile uint64_t ufs_test_reads, ufs_test_errors;

static void
hakios_ufs_test_thread(void *arg, __unused wait_result_t wr)
{
	uint32_t i = (uint32_t)(uintptr_t)arg;
	uint64_t n = 0, last = 0;

	IOSleep(10000);
	for (;;) {
		uint64_t off = ((n + 1) * 2654435761u) & ((64u << 20) - 1), got = 0;
		int e = hakios_ufs_read_partition("system", off, ufs_test_buf[i], sizeof(ufs_test_buf[i]), &got);

		if (e != 0) {
			__atomic_add_fetch(&ufs_test_errors, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_add_fetch(&ufs_test_reads, 1, __ATOMIC_RELAXED);
		}
		if (i == 0 && ++last == 5000) {
			last = 0;
			hakios_say("ufs_test: %llu reads, %llu errors so far\n", ufs_test_reads, ufs_test_errors);
		}
		n++;
	}
}

static void
hakios_ufs_test_start(void)
{
	uint32_t n = 0;

	if (!PE_parse_boot_argn("ufs_test", &n, sizeof(n)) || n == 0 || n > 8) {
		return;
	}
	hakios_say("ufs_test: %u threads reading 64 KB of SYSTEM at random, from 10 s on\n", n);
	for (uint32_t i = 0; i < n; i++) {
		thread_t thread;

		if (kernel_thread_start(hakios_ufs_test_thread, (void *)(uintptr_t)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_ufs_test_start);

/* spin_test=N: N threads of pure arithmetic, for the load question (see the header comment of the patch) */
static volatile uint64_t spin_loops;
static uint8_t spin_buf[1u << 20] __attribute__((aligned(64)));         /* (spin_mem=1: the shared buffer) */
static int spin_mem;

static void
hakios_spin_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t x = (uint32_t)(uintptr_t)arg * 2654435761u + 1u;

	if (spin_mem != 0) {
		for (;;) {
			volatile uint8_t *m = spin_buf;

			for (uint32_t i = 0; i < sizeof(spin_buf); i += 64) {
				m[i] = (uint8_t)(m[i] + 1u);
			}
			__atomic_add_fetch(&spin_loops, sizeof(spin_buf) / 64, __ATOMIC_RELAXED);
		}
	}
	for (;;) {
		for (uint32_t i = 0; i < 100000; i++) {
			x = x * 1103515245u + 12345u;
		}
		__atomic_add_fetch(&spin_loops, 100000, __ATOMIC_RELAXED);
	}
}

static void
hakios_spin_start(void)
{
	uint32_t n = 0;

	if (!PE_parse_boot_argn("spin_test", &n, sizeof(n)) || n == 0 || n > 8) {
		return;
	}
	(void)PE_parse_boot_argn("spin_mem", &spin_mem, sizeof(spin_mem));
	hakios_say("spin: %u threads of %s: the kernel's own load\n", n,
	    spin_mem != 0 ? "memory traffic (1 MB shared, a line at a time)" : "arithmetic, no memory, no I/O");
	for (uint32_t i = 0; i < n; i++) {
		thread_t thread;

		if (kernel_thread_start(hakios_spin_thread, (void *)(uintptr_t)(i + 1), &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			hakios_say("spin: thread %u did not start\n", i);
		}
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_spin_start);

/*
 * fwlog_dump=1: the firmware's own logs, from the Exynos 9820 vendor kernel's layout (GPL):
 *
 *   debug-snapshot (DSS_START_ADDR 0xFD900000): header 0xFD900000 (64K), log_kernel 0xFD910000 (2M),
 *   log_platform 0xFDB10000 (4M, S-Boot's log), log_pstore 0xEB308000 (32K);
 *   secure world seclog: 0xC0000000, 64K a CPU, struct sec_log_info then log_header_info + text;
 *   sec_debug_magic: 0x80000000 (4K), the block S-Boot prints as "EL3 Monitor information".
 *
 * The seclog region is last: everything else is printed before it in case the secure world protects it.
 */
static void
hakios_fwlog_region(const char *name, uint64_t base, uint64_t size, unsigned maxlines, unsigned hexbytes)
{
	vm_offset_t va;
	char line[192];
	unsigned n = 0, printed = 0;
	uint64_t nz = 0, sample = size < 0x10000 ? size : 0x10000;

	hakios_say("fwlog: %s: reading %#llx..%#llx\n", name, base, base + size - 1);
	va = ml_io_map(base, size);
	if (va == 0) {
		hakios_say("fwlog: %s: cannot be mapped\n", name);
		return;
	}
	for (uint64_t i = 0; i < sample; i++) {
		if (*(volatile unsigned char *)(va + i) != 0) {
			nz++;
		}
	}
	hakios_say("fwlog: %s: %llu bytes, %llu nonzero in the first %llu\n", name, size, nz, sample);
	for (unsigned off = 0; off < hexbytes; off += 16) {
		hakios_say("fwlog: %s %04x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    name, off,
		    *(volatile unsigned char *)(va + off + 0), *(volatile unsigned char *)(va + off + 1),
		    *(volatile unsigned char *)(va + off + 2), *(volatile unsigned char *)(va + off + 3),
		    *(volatile unsigned char *)(va + off + 4), *(volatile unsigned char *)(va + off + 5),
		    *(volatile unsigned char *)(va + off + 6), *(volatile unsigned char *)(va + off + 7),
		    *(volatile unsigned char *)(va + off + 8), *(volatile unsigned char *)(va + off + 9),
		    *(volatile unsigned char *)(va + off + 10), *(volatile unsigned char *)(va + off + 11),
		    *(volatile unsigned char *)(va + off + 12), *(volatile unsigned char *)(va + off + 13),
		    *(volatile unsigned char *)(va + off + 14), *(volatile unsigned char *)(va + off + 15));
	}
	for (uint64_t i = 0; i < size && printed < maxlines; i++) {
		unsigned char c = *(volatile unsigned char *)(va + i);

		if (c == '\n' || c == '\r' || (c >= 0x20 && c < 0x7f)) {
			if (n < sizeof(line) - 1) {
				line[n++] = (char)(c == '\n' || c == '\r' ? ' ' : c);
			}
		} else if (n >= 8) {
			line[n] = 0;
			hakios_say("fwlog: %s: %s\n", name, line);
			printed++;
			n = 0;
		} else {
			n = 0;
		}
		if ((c == '\n' || c == '\r') && n >= 8) {
			line[n] = 0;
			hakios_say("fwlog: %s: %s\n", name, line);
			printed++;
			n = 0;
		}
	}
	if (n >= 8 && printed < maxlines) {
		line[n] = 0;
		hakios_say("fwlog: %s: %s\n", name, line);
		printed++;
	}
	hakios_say("fwlog: %s: done, %u lines\n", name, printed);
}

void
hakios_fwlog_dump(uint32_t mask)
{
	vm_offset_t va;

	hakios_say("fwlog: mask %u after the console is up\n", mask);
	if (mask & 1) {
		hakios_fwlog_region("secmagic", 0x80000000ULL, 0x1000, 30, 128);
	}
	if (mask & 2) {
		hakios_fwlog_region("pstore", 0xEB308000ULL, 0x8000, 40, 0);
	}
	if (mask & 4) {
		/* the secure world's log, 64 KiB a CPU: struct sec_log_info { wr, rd, ret, pad, start, initial } */
		va = ml_io_map(0xC0000000ULL, 0x80000ULL);
		if (va != 0) {
			for (unsigned cpu = 0; cpu < 8; cpu++) {
				volatile unsigned char *c = (volatile unsigned char *)(va + (uint64_t)cpu * 0x10000);
				uint32_t wr = *(volatile uint32_t *)(c + 0), rd = *(volatile uint32_t *)(c + 4),
				    ret = *(volatile uint32_t *)(c + 8);
				uint64_t st = *(volatile uint64_t *)(c + 16), init = *(volatile uint64_t *)(c + 24);

				hakios_say("fwlog: seclog cpu%u: wr %u rd %u ret %u start %#llx initial %#llx\n", cpu, wr, rd,
				    ret, st, init);
			}
			va = 0;
		}
		hakios_fwlog_region("seclog", 0xC0000000ULL, 0x80000, 300, 64);
	}
	if (mask & 8) {
		hakios_fwlog_region("dss-header", 0xFD900000ULL, 0x1000, 20, 128);
	}
	if (mask & 16) {
		hakios_fwlog_region("dss-platform", 0xFDB10000ULL, 0x200000, 320, 0);
	}
	if (mask & 32) {
		hakios_fwlog_region("dss-kernel", 0xFD910000ULL, 0x100000, 60, 0);
	}
}

/*
 * param_dump=1: the param and up_param partitions, read and printed. S-Boot keeps the reset reason and its own log
 * there (store_reset_reason_to_param, sec_debug_*_param, sec_debug_auto_comment in sboot.bin).
 */
static void
hakios_param_dump_thread(__unused void *arg, __unused wait_result_t wr)
{
	static uint8_t buf[1u << 20];
	static const char *const names[] = { "param", "up_param" };
	char line[192];
	uint32_t on = 0;

	if (!PE_parse_boot_argn("param_dump", &on, sizeof(on)) || on == 0) {
		return;
	}

	for (unsigned n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
		uint64_t size = 0;
		int e = -1;

		for (int i = 0; i < 120; i++) {
			e = hakios_ufs_read_partition(names[n], 0, NULL, 0, &size);
			if (e == 0) {
				break;
			}
			IOSleep(1000);
		}
		hakios_say("param: %s: size %llu (error %d)\n", names[n], size, e);
		if (e != 0 || size == 0) {
			continue;
		}
		uint64_t len = size < sizeof(buf) ? size : sizeof(buf);
		e = hakios_ufs_read_partition(names[n], 0, buf, len, NULL);
		hakios_say("param: %s: read %llu (error %d); first 32: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    names[n], len, e, buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7], buf[8], buf[9], buf[10],
		    buf[11], buf[12], buf[13], buf[14], buf[15]);
		if (e != 0) {
			continue;
		}
		if (n == 0) {
			/* dprm scan: the values the last reset left in the header/entries */
			static const struct { const char *name; uint8_t p[4]; } pats[] = {
				{ "INFORM2 4e4e0000", { 0x00, 0x00, 0x4e, 0x4e } },
				{ "INFORM3 25b7ce71", { 0x71, 0xce, 0xb7, 0x25 } },
				{ "RST_STAT 20000000", { 0x00, 0x00, 0x00, 0x20 } },
				{ "DPRM", { 0x44, 0x50, 0x52, 0x4d } },
			};
			for (unsigned q = 0; q < sizeof(pats) / sizeof(pats[0]); q++) {
				unsigned found = 0;

				for (uint64_t i = 0; i + 4 <= len && found < 6; i++) {
					if (buf[i] == pats[q].p[0] && buf[i + 1] == pats[q].p[1] && buf[i + 2] == pats[q].p[2] &&
					    buf[i + 3] == pats[q].p[3]) {
						hakios_say("param: %s at %#llx\n", pats[q].name, i);
						for (unsigned w = 0; w < 64 && i + w + 16 <= len; w += 16) {
							hakios_say("param:   %#06llx: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
							    i + w, buf[i + w + 0], buf[i + w + 1], buf[i + w + 2], buf[i + w + 3],
							    buf[i + w + 4], buf[i + w + 5], buf[i + w + 6], buf[i + w + 7],
							    buf[i + w + 8], buf[i + w + 9], buf[i + w + 10], buf[i + w + 11],
							    buf[i + w + 12], buf[i + w + 13], buf[i + w + 14], buf[i + w + 15]);
						}
						found++;
						break;
					}
				}
			}
			/* hex of the DPRM history: header and reset entries (0xEB308000's text was empty; this is where
			 * store_reset_reason_to_param / store_debug_hist / fill_auto_comment put it) */
			for (unsigned off = 0; off < 4096 && off + 16 <= len; off += 16) {
				hakios_say("param: %04x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
				    off, buf[off + 0], buf[off + 1], buf[off + 2], buf[off + 3], buf[off + 4], buf[off + 5],
				    buf[off + 6], buf[off + 7], buf[off + 8], buf[off + 9], buf[off + 10], buf[off + 11],
				    buf[off + 12], buf[off + 13], buf[off + 14], buf[off + 15]);
			}
		}
		unsigned k = 0, printed = 0;

		for (uint64_t i = 0; i < len && printed < 800; i++) {
			unsigned char c = buf[i];

			if (c == '\n' || c == '\r') {
				if (k >= 6) {
					line[k] = 0;
					hakios_say("param: %s: %s\n", names[n], line);
					printed++;
				}
				k = 0;
			} else if ((c >= 0x20 && c < 0x7f) || c == '\t') {
				if (k < sizeof(line) - 1) {
					line[k++] = (char)c;
				}
			} else {
				if (k >= 6) {
					line[k] = 0;
					hakios_say("param: %s: %s\n", names[n], line);
					printed++;
				}
				k = 0;
			}
		}
		if (k >= 6 && printed < 800) {
			line[k] = 0;
			hakios_say("param: %s: %s\n", names[n], line);
			printed++;
		}
		hakios_say("param: %s: done (%u lines)\n", names[n], printed);
	}
}

static void
hakios_param_dump_start(void)
{
	uint32_t on = 0;
	thread_t thread;

	if ((!PE_parse_boot_argn("param_dump", &on, sizeof(on)) || on == 0) &&
	    (!PE_parse_boot_argn("fwlog_dump", &on, sizeof(on)) || on == 0)) {
		return;
	}
	if (kernel_thread_start(hakios_param_dump_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_param_dump_start);

static void
hakios_platform_init(void)
{
	printf("hakios-kernel: arguments built in: %s\n", hakios_builtin_args);
	printf("hakios-kernel: %d drivers built in (%s): %s\n", HAKIOS_DRIVERS_COUNT, HAKIOS_DRIVERS_CONFIG, hakios_drivers_string);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_platform_init);


int
hakios_say(const char *format, ...)
{
	char line[600];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	return printf("%s", line);
}
