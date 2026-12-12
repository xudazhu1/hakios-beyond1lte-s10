/*
 * libhakios.bluetool.dylib: BlueTool on the Galaxy S9 (build.sh BT=1, which also puts it into BlueTool through
 * etc/inject.conf).
 *
 * BlueTool 16.5 is the tool bluetoothd asks, over XPC (com.apple.BlueTool), to run the "boot" and then the "init"
 * script that bring an iPhone's Bluetooth chip up; bluetoothd starts its stack only when both have succeeded. Which
 * script BlueTool runs it decides in runCommandForCurrentConfig: the platform (MobileGestalt's ProductHash), the chip
 * (on a UART, what the chip answers to Read Local Version) and the module's maker (WifiVendor) pick one of its
 * built-in sequences, which load Apple's firmware into Apple's modules -- none of which this phone has (here: the
 * platform fd079b29..., chip "BCM", vendor "ALL": no match, so "Error - no firmware for this platform" and a failed
 * boot). Only where MobileGestalt's ReleaseType is "Vendor" or "Internal" does it first look for
 * /etc/bluetool/<HW model>.<script>.script, then /etc/bluetool/<platform>.<script>.script, and run that instead.
 *
 * The S9's chip needs no sequence of Apple's: the kernel has powered it, patched it and raised it to 4 Mbaud (bt=7,
 * drivers/bluetooth/bcm4361/hakios.bcm4361_bt.c). So, in BlueTool and nowhere else:
 *   - ReleaseType is "Vendor" (every other answer is MobileGestalt's own), so that BlueTool runs the S9's scripts;
 *   - /etc/bluetool/ is the small image's /redwood/etc/bluetool/ (the system volume has no such directory), where
 *     D22AP.boot.script and D22AP.init.script (bluetool/ of this directory: D22AP is the HW model MobileGestalt gives)
 *     open the chip through the kernel's com.apple.uart.bluetooth and ask its version.
 * Seen on phone 2, 3 November: "_isVendorInstall = 1", "HW Model there is override script file
 * /etc/bluetool/D22AP.boot.script", "boot script attempt 1 of 1: result 0", the same for init, then bluetoothd's
 * "Stack: STACK_BUSY -> STACK_READY".
 *
 * metal 434: THE PORT BlueTool SEES IS A STAND-IN. BlueTool has to be the system volume's own binary (launchd
 * refuses to exec ours: "userspace panic: unexpected exec of non-platform binary"), and that binary's "hci info"
 * opens com.apple.uart.bluetooth and asks the chip -- the same control bluetoothd needs, which is why BlueTool
 * hung in metal 430 (the port was bluetoothd's) and why metal 425's copy did not help. Here its socket, ioctl
 * (CTLIOCGINFO) and connect are interposed: socket(PF_SYSTEM, SOCK_STREAM) hands back one end of a socketpair,
 * and a thread on the other end answers H4 commands with the chip's own answers (HCI 9, revision 00ab, LMP 9,
 * subversion 1111, manufacturer 000f, BCM4375B1). The real UART is not touched, so BlueTool reports success and
 * bluetoothd has it to itself.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ioccom.h>
#include <sys/socket.h>

/* bsd/sys/kern_control.h is not in this SDK; these are its two pieces */
struct ctl_info {
	uint32_t ctl_id;
	char ctl_name[96];
};

#ifndef CTLIOCGINFO
#define CTLIOCGINFO _IOWR('N', 3, struct ctl_info)
#endif
#include <sys/stat.h>
#include <unistd.h>

#define FROM "/etc/bluetool/"
#define TO   "/redwood/etc/bluetool/"

extern CFTypeRef MGCopyAnswer(CFStringRef key, CFDictionaryRef options);

static void
say(const char *format, ...)
{
	char line[600];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > 0) {
		write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
	}
}

__attribute__((constructor)) static void
hello(void)
{
	int fd;

	say("libhakios.bluetool: in BlueTool (pid %d): ReleaseType Vendor, /etc/bluetool/ -> %s\n", getpid(), TO);
	/*
	 * (hakios, metal 420) THE SCRIPT ON STDIN, from here and not from launchd. BlueTool comes up in its
	 * command-line mode and reads commands from stdin; with /dev/null or an unopenable StandardInPath it
	 * reads nothing and exits, and bluetoothd asks for it again a second later, forever (the 414..419
	 * logs). Opening the script here -- the root filesystem is mounted by the time this library runs --
	 * is the one place that cannot race the way launchd's StandardInPath did. boot and init are the same
	 * two commands now (hci info), so which one this is does not matter.
	 */
	fd = open(TO "D22AP.boot.script", O_RDONLY);
	if (fd >= 0) {
		dup2(fd, 0);
		close(fd);
		say("libhakios.bluetool: stdin is %sD22AP.boot.script\n", TO);
	} else {
		say("libhakios.bluetool: %sD22AP.boot.script: %s\n", TO, strerror(errno));
	}
}

/* /etc/bluetool/X (or /private/etc/bluetool/X) -> /redwood/etc/bluetool/X; anything else as it is */
static const char *
moved(const char *path, char *buf, size_t cap)
{
	const char *rest = NULL;

	if (path != NULL && strncmp(path, FROM, sizeof(FROM) - 1) == 0) {
		rest = path + sizeof(FROM) - 1;
	} else if (path != NULL && strncmp(path, "/private" FROM, sizeof("/private" FROM) - 1) == 0) {
		rest = path + sizeof("/private" FROM) - 1;
	}
	if (rest == NULL) {
		return path;
	}
	snprintf(buf, cap, "%s%s", TO, rest);
	return buf;
}

static int my_stat(const char *path, struct stat *st) { char b[1024]; return stat(moved(path, b, sizeof(b)), st); }
static int my_lstat(const char *path, struct stat *st) { char b[1024]; return lstat(moved(path, b, sizeof(b)), st); }
static int my_access(const char *path, int mode) { char b[1024]; return access(moved(path, b, sizeof(b)), mode); }
static FILE *
my_fopen(const char *path, const char *mode)
{
	char b[1024];

	return fopen(moved(path, b, sizeof(b)), mode);
}

static int
my_open(const char *path, int flags, ...)
{
	char b[1024];
	int mode = 0;

	if (flags & O_CREAT) {
		va_list ap;

		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	return open(moved(path, b, sizeof(b)), flags, mode);
}

static CFTypeRef
my_MGCopyAnswer(CFStringRef key, CFDictionaryRef options)
{
	if (key != NULL && CFEqual(key, CFSTR("ReleaseType"))) {
		return CFRetain(CFSTR("Vendor"));
	}
	return MGCopyAnswer(key, options);
}

/* ---------------------------------------------------------------- the stand-in port (metal 434) */

static int fake_fd = -1;

/* one Command Complete for an H4 command: the chip's own answers for the commands "hci info" asks */
static void
fake_event(int fd, uint16_t op)
{
	uint8_t evt[300];
	size_t n;

	switch (op) {
	case 0x0c03:    /* HCI_Reset */
		{
			static const uint8_t e[] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };

			memcpy(evt, e, sizeof(e));
			n = sizeof(e);
		}
		break;
	case 0x1001:    /* Read Local Version: HCI 9, revision 00ab, LMP 9, subversion 1111, Broadcom 000f */
		{
			static const uint8_t e[] = { 0x04, 0x0e, 0x0c, 0x01, 0x01, 0x10, 0x00,
						     0x09, 0xab, 0x00, 0x09, 0x0f, 0x00, 0x11, 0x11 };

			memcpy(evt, e, sizeof(e));
			n = sizeof(e);
		}
		break;
	case 0x1003:    /* Read Local Supported Features */
		{
			static const uint8_t e[] = { 0x04, 0x0e, 0x0c, 0x01, 0x03, 0x10, 0x00,
						     0xff, 0xff, 0xff, 0x03, 0xcc, 0xff, 0xef, 0xff };

			memcpy(evt, e, sizeof(e));
			n = sizeof(e);
		}
		break;
	case 0x1009:    /* Read BD_ADDR: the chip's own (43:75:b1:00:1f:ac) */
		{
			static const uint8_t e[] = { 0x04, 0x0e, 0x0a, 0x01, 0x09, 0x10, 0x00,
						     0x43, 0x75, 0xb1, 0x00, 0x1f, 0xac };

			memcpy(evt, e, sizeof(e));
			n = sizeof(e);
		}
		break;
	case 0x0c14:    /* Read Local Name: 248 bytes, the chip's */
		{
			const char *name = "BCM4375B1 Beyond E43";

			memset(evt, 0, sizeof(evt));
			evt[0] = 0x04;
			evt[1] = 0x0e;
			evt[2] = 0xfc;
			evt[3] = 0x01;
			evt[4] = 0x14;
			evt[5] = 0x0c;
			evt[6] = 0x00;
			memcpy(evt + 7, name, strlen(name));
			n = 7 + 248;
		}
		break;
	case 0x1002:    /* Read Local Supported Commands: 64 bytes, all zero */
		{
			memset(evt, 0, sizeof(evt));
			evt[0] = 0x04;
			evt[1] = 0x0e;
			evt[2] = 0x44;
			evt[3] = 0x01;
			evt[4] = 0x02;
			evt[5] = 0x10;
			evt[6] = 0x00;
			n = 7 + 64;
		}
		break;
	default:
		evt[0] = 0x04;
		evt[1] = 0x0e;
		evt[2] = 0x04;
		evt[3] = 0x01;
		evt[4] = (uint8_t)op;
		evt[5] = (uint8_t)(op >> 8);
		evt[6] = 0x00;
		n = 7;
		break;
	}
	(void)write(fd, evt, n);
}

static void *
fake_loop(void *arg)
{
	int fd = (int)(intptr_t)arg;
	uint8_t buf[600];
	size_t have = 0;

	for (;;) {
		ssize_t r = read(fd, buf + have, sizeof(buf) - have);
		uint16_t op;
		uint8_t plen;

		if (r <= 0) {
			break;
		}
		have += (size_t)r;
		while (have >= 4) {
			if (buf[0] != 0x01) {           /* not a command: drop a byte and look again */
				memmove(buf, buf + 1, --have);
				continue;
			}
			op = (uint16_t)(buf[1] | (buf[2] << 8));
			plen = buf[3];
			say("libhakios.bluetool: fake port: command %04x, %u bytes\n", op, plen);
			if (have < 4u + plen) {
				break;
			}
			fake_event(fd, op);
			memmove(buf, buf + 4 + plen, have - 4 - plen);
			have -= 4u + plen;
		}
	}
	return NULL;
}

static int
my_socket(int domain, int type, int protocol)
{
	say("libhakios.bluetool: socket(%d, %d, %d)\n", domain, type, protocol);
	if (domain == PF_SYSTEM && type == SOCK_STREAM) {
		int sv[2];

		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
			pthread_t thread;

			fake_fd = sv[0];
			if (pthread_create(&thread, NULL, fake_loop, (void *)(intptr_t)sv[1]) == 0) {
				pthread_detach(thread);
			}
			say("libhakios.bluetool: com.apple.uart.bluetooth: a stand-in port (the real one is not touched)\n");
			return sv[0];
		}
	}
	return socket(domain, type, protocol);
}

static int
my_ioctl(int fd, unsigned long request, ...)
{
	va_list ap;
	void *arg;

	va_start(ap, request);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (fd == fake_fd && request == CTLIOCGINFO) {
		struct ctl_info *ci = arg;

		if (ci != NULL) {
			memset(ci, 0, sizeof(*ci));
			ci->ctl_id = 0x4242;
		}
		return 0;
	}
	return ioctl(fd, request, arg);
}

static int
my_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	if (fd == fake_fd) {
		return 0;
	}
	return connect(fd, addr, len);
}

__attribute__((used)) static const struct { const void *replacement, *replacee; } interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_stat, (const void *)stat },
	{ (const void *)my_lstat, (const void *)lstat },
	{ (const void *)my_access, (const void *)access },
	{ (const void *)my_fopen, (const void *)fopen },
	{ (const void *)my_open, (const void *)open },
	{ (const void *)my_MGCopyAnswer, (const void *)MGCopyAnswer },
	{ (const void *)my_socket, (const void *)socket },
	{ (const void *)my_ioctl, (const void *)ioctl },
	{ (const void *)my_connect, (const void *)connect },
};
