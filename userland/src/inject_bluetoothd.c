/*
 * libhakios.bluetoothd.dylib: bluetoothd on the Galaxy S9 (build.sh BT=1, which also puts it into bluetoothd through
 * etc/inject.conf).
 *
 * When an accessory offers iAP over Bluetooth (the Sony WH-1000XM3 does, on an RFCOMM channel), bluetoothd 16.5 opens
 * the "Wireless IAP" profile as soon as the device is paired: it makes a PTY (openpty: "Tried to open PTY with central
 * = 17, peripheral = 18"), hands the peripheral end to the accessory server (com.apple.accessories.transport-server,
 * accessoryd: not on this system, "Could not establish connection to IAP") and from then on writes what the
 * accessory sends over iAP into the central end -- from its stack thread, holding the stack's mutex. Nobody reads the
 * other end, so after a few hundred bytes the PTY is full and that write() sleeps in the kernel ("ptcout") for good;
 * 20 s later bluetoothd's own watchdog finds the mutex still taken ("Stack Mutex try lock failed and watchdog has
 * struck twice -- abort"), bluetoothd exits and the headphones are dropped (phone 1, 3 November, 15:26).
 *
 * bluetoothd itself makes the central end non-blocking in one of its configurations (after openpty: fcntl(F_GETFL),
 * "Flags are 0x%08x", fcntl(F_SETFL, | O_NONBLOCK)), only not in the one this phone gets. So here, in bluetoothd and
 * nowhere else, openpty's central end is always made non-blocking: a write the PTY has no room for fails (EAGAIN) and
 * is dropped instead of stopping the stack. iAP itself goes nowhere (there is no accessory server); A2DP, AVRCP and
 * HFP do not use the PTY.
 *
 * metal 424: the 424 log has the same 20 s watchdog abort even with the central end non-blocking (eight times in a
 * row; "Watchdog_Timer - Stack Mutex try lock failed and watchdog has struck twice -- abort" is in bluetoothd's
 * strings, and every other thread waits on one mutex, so the one that holds it is stuck somewhere else), but the
 * kernel's "ustacks:" lines are raw addresses -- bluetoothd is PIE and each run's slide differs. So on SIGABRT this
 * now prints, for every thread, its pc, lr and fp as an image and an offset (dladdr, which resolves the shared
 * cache too), and the aborting thread's backtrace: the addresses can then be read in the binaries from the IPSW.
 * It changes nothing else.
 */
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <mach/arm/thread_status.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>

typedef struct _xpc_connection_s *xpc_connection_t;
typedef struct dispatch_queue_s *dispatch_queue_t;

extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags);

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > 0) {
		write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
	}
}

static const char *
short_name(const char *path)
{
	const char *slash = path != NULL ? strrchr(path, '/') : NULL;

	return slash != NULL ? slash + 1 : (path != NULL ? path : "?");
}

/* one address as "image+offset (symbol+offset)" */
static void
say_addr(uint64_t addr)
{
	Dl_info info;

	if (dladdr((void *)(uintptr_t)addr, &info) && info.dli_fname != NULL) {
		say("0x%llx %s+0x%llx", (unsigned long long)addr, short_name(info.dli_fname),
		    (unsigned long long)(addr - (uint64_t)(uintptr_t)info.dli_fbase));
		if (info.dli_sname != NULL && info.dli_saddr != NULL) {
			say(" (%s+0x%llx)", info.dli_sname,
			    (unsigned long long)(addr - (uint64_t)(uintptr_t)info.dli_saddr));
		}
	} else {
		say("0x%llx ?", (unsigned long long)addr);
	}
}

/*
 * SIGABRT: bluetoothd's own watchdog calls abort() when the stack's mutex has been taken for 20 s. Say where every
 * thread is, by name and offset, then leave (the default action -- and the crash report -- would only give numbers).
 */
static void
crash_trace(int sig)
{
	void *frames[32];
	int n, i;
	thread_act_array_t threads = NULL;
	mach_msg_type_number_t count = 0;

	say("\nlibhakios.bluetoothd: signal %d, pid %d: every thread, by image and offset\n", sig, getpid());
	n = backtrace(frames, 32);
	for (i = 0; i < n; i++) {
		say("libhakios.bluetoothd: abort frame %d ", i);
		say_addr((uint64_t)(uintptr_t)frames[i]);
		say("\n");
	}
	if (task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS) {
		for (i = 0; i < (int)count; i++) {
			arm_thread_state64_t st;
			mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;

			if (thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&st, &sc) == KERN_SUCCESS) {
				say("libhakios.bluetoothd: thread %d pc ", i);
				say_addr(arm_thread_state64_get_pc(st));
				say(" lr ");
				say_addr(arm_thread_state64_get_lr(st));
				say(" fp ");
				say_addr(arm_thread_state64_get_fp(st));
				say("\n");
			}
			mach_port_deallocate(mach_task_self(), threads[i]);
		}
		vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
	}
	_exit(1);
}

/*
 * (hakios, gl783) In iOS 16.5 bluetoothd, when Wireless IAP fails to connect to accessoryd
 * (com.apple.accessories.transport-server: not present here), the error path at bluetoothd+0x4eaa7c
 * ("Could not establish connection to IAP") locks the global non-recursive StackMutex (bluetoothd+0x84b010)
 * at +0x4eaa9c, then calls vtable +0x50 (bluetoothd+0x4ea24c) while still holding the lock; +0x4ea24c locks
 * the same StackMutex again at +0x4ea26c -> 100% self-deadlock on the same thread, freezing StackLoop/RxLoop/
 * TxLoop until the 20 s watchdog aborts bluetoothd.
 *
 * Make ONLY bluetoothd's global StackMutex (bluetoothd+0x84b010) thread-reentrant in user space without
 * changing the underlying pthread_mutex_t type (so pthread_cond_wait in TxLoop and cross-thread
 * pthread_mutex_trylock in Watchdog_Timer continue to work natively).
 */
#define BLUETOOTHD_STACK_MUTEX_OFFSET 0x84b010u
static pthread_mutex_t *stack_mutex = NULL;
static _Thread_local int stack_lock_depth = 0;
static int reenter_logged = 0;

static int
my_pthread_mutex_lock(pthread_mutex_t *m)
{
	if (m != NULL && m == stack_mutex) {
		if (stack_lock_depth > 0) {
			int prev = stack_lock_depth++;
			if (reenter_logged < 8) {
				reenter_logged++;
				say("libhakios.bluetoothd: reentrant StackMutex lock avoided (depth %d -> %d)\n",
				    prev, stack_lock_depth);
			}
			return 0;
		}
		int r = pthread_mutex_lock(m);
		if (r == 0) {
			stack_lock_depth = 1;
		}
		return r;
	}
	return pthread_mutex_lock(m);
}

static int
my_pthread_mutex_trylock(pthread_mutex_t *m)
{
	if (m != NULL && m == stack_mutex) {
		if (stack_lock_depth > 0) {
			stack_lock_depth++;
			return 0;
		}
		int r = pthread_mutex_trylock(m);
		if (r == 0) {
			stack_lock_depth = 1;
		}
		return r;
	}
	return pthread_mutex_trylock(m);
}

static int
my_pthread_mutex_unlock(pthread_mutex_t *m)
{
	if (m != NULL && m == stack_mutex) {
		if (stack_lock_depth > 1) {
			stack_lock_depth--;
			return 0;
		}
		if (stack_lock_depth == 1) {
			stack_lock_depth = 0;
		}
		return pthread_mutex_unlock(m);
	}
	return pthread_mutex_unlock(m);
}

__attribute__((constructor)) static void
hello(void)
{
	struct sigaction sa;
	const struct mach_header *hdr = NULL;
	uint32_t i, count = _dyld_image_count();

	for (i = 0; i < count; i++) {
		const struct mach_header *h = _dyld_get_image_header(i);
		if (h != NULL && h->filetype == MH_EXECUTE) {
			hdr = h;
			break;
		}
	}
	if (hdr != NULL) {
		stack_mutex = (pthread_mutex_t *)((uintptr_t)hdr + BLUETOOTHD_STACK_MUTEX_OFFSET);
	}
	say("libhakios.bluetoothd: in bluetoothd (pid %d): exe %p -> StackMutex %p reentrant guard active\n",
	    getpid(), (const void *)hdr, (void *)stack_mutex);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = crash_trace;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGABRT, &sa, NULL);
}

static int
my_openpty(int *central, int *peripheral, char *name, struct termios *termp, struct winsize *winp)
{
	(void)central;
	(void)peripheral;
	(void)name;
	(void)termp;
	(void)winp;
	say("libhakios.bluetoothd: openpty refused: no Wireless IAP here (an accessory's iAP stops the stack)\n");
	errno = ENODEV;
	return -1;
}

/*
 * (hakios, metal 455) The accessory server (com.apple.accessories.transport-server) does not exist on this phone,
 * and bluetoothd's iAP path waits 20 s for its XPC reply with the stack's mutex held (metal 454: its watchdog
 * aborted at bluetoothd+0x5d7e1c). Returning no connection makes that path fail at once instead.
 */
static xpc_connection_t
my_xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags)
{
	if (name != NULL && strcmp(name, "com.apple.accessories.transport-server") == 0) {
		say("libhakios.bluetoothd: %s: no accessory server here (no connection)\n", name);
		return NULL;
	}
	return xpc_connection_create_mach_service(name, targetq, flags);
}

__attribute__((used)) static const struct { const void *replacement, *replacee; } interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_openpty, (const void *)openpty },
	{ (const void *)my_xpc_connection_create_mach_service, (const void *)xpc_connection_create_mach_service },
	{ (const void *)my_pthread_mutex_lock, (const void *)pthread_mutex_lock },
	{ (const void *)my_pthread_mutex_trylock, (const void *)pthread_mutex_trylock },
	{ (const void *)my_pthread_mutex_unlock, (const void *)pthread_mutex_unlock },
};
