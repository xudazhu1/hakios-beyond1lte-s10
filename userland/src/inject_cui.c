/*
 * libhc.dylib: injected into third-party apps (@app) so CoreUI falls back from
 * sRGB (displayGamut=0) to Display P3 (displayGamut=1) when an asset catalog only
 * ships P3 renditions, while keeping the display device tree in sRGB so Safari
 * and WebKit do not switch to 10-bit surfaces.
 * Address verified on iOS 16.5 (20F66) dyld_shared_cache_arm64.
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL
#define CUI_RESOLVED_KEY_IMP 0x19ee465f0UL

/*
 * gl1010 temporary diagnostics: Bilibili (bili-universal) leaves no crash report when it
 * dies of SIGTRAP. For that process only, send stderr to the console (Swift fatal errors
 * are written there), keep the loaded images' ranges, and catch the fatal signals to
 * print the registers and the stack. The signal handlers are installed before anything
 * else, and no Metal/GPU call is made here (gl1009 called MTLCreateSystemDefaultDevice
 * before installing the handlers and crashed Bilibili at launch). Removed once the crash
 * is understood.
 */
#define DIAG_PREFIX "[gl1010-diag] libhc: "
#define DIAG_MAX_IMAGES 512

static int diag_console = -1;
static uintptr_t diag_slide;
static uintptr_t diag_cache_start;
static uintptr_t diag_cache_length;
static const char *diag_prog = "?";
static volatile sig_atomic_t diag_busy;
static struct {
	uintptr_t base;
	uintptr_t lo;
	uintptr_t hi;
	uintptr_t text_vmaddr;
	const char *name;
} diag_images[DIAG_MAX_IMAGES];
static volatile sig_atomic_t diag_image_count;

static void
diag_printf(const char *fmt, ...)
{
	char line[640];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0 && diag_console >= 0) {
		size_t length = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
		(void)write(diag_console, line, length);
	}
}

static void
diag_add_image(uintptr_t base, const char *name)
{
	const struct mach_header_64 *header;
	const struct load_command *command;
	uintptr_t text_vmaddr = 0, lo = UINTPTR_MAX, hi = 0;
	int have_text = 0, n;

	if (base == 0 || name == NULL) {
		return;
	}
	/* System libraries live in the dyld shared cache and are named by (address - slide). */
	if (base >= diag_cache_start && base < diag_cache_start + diag_cache_length) {
		return;
	}
	n = diag_image_count;
	if (n >= DIAG_MAX_IMAGES) {
		return;
	}
	for (int i = 0; i < n; i++) {
		if (diag_images[i].base == base) {
			return;
		}
	}
	header = (const struct mach_header_64 *)base;
	if (header->magic != MH_MAGIC_64) {
		return;
	}
	command = (const struct load_command *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (command->cmd == LC_SEGMENT_64 &&
		    (strncmp(((const struct segment_command_64 *)command)->segname, "__TEXT", 16) == 0 ||
		    ((const struct segment_command_64 *)command)->fileoff == 0)) {
			text_vmaddr = ((const struct segment_command_64 *)command)->vmaddr;
			have_text = 1;
			break;
		}
		command = (const struct load_command *)((const char *)command + command->cmdsize);
	}
	if (!have_text) {
		return;
	}
	command = (const struct load_command *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (command->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)command;
			if (seg->vmsize != 0 && seg->vmaddr >= text_vmaddr) {
				uintptr_t start = base + (uintptr_t)(seg->vmaddr - text_vmaddr);
				uintptr_t end = start + (uintptr_t)seg->vmsize;
				if (start < lo) lo = start;
				if (end > hi) hi = end;
			}
		}
		command = (const struct load_command *)((const char *)command + command->cmdsize);
	}
	if (lo >= hi) {
		return;
	}
	diag_images[n].base = base;
	diag_images[n].lo = lo;
	diag_images[n].hi = hi;
	diag_images[n].text_vmaddr = text_vmaddr;
	diag_images[n].name = name;
	diag_image_count = n + 1;
}

static void
diag_image_added(const struct mach_header *mh, intptr_t slide)
{
	Dl_info info;

	(void)slide;
	if (dladdr((const void *)mh, &info) != 0 && info.dli_fname != NULL) {
		diag_add_image((uintptr_t)mh, info.dli_fname);
	}
}

static void
diag_frame(int index, uintptr_t addr)
{
	if (addr == 0) {
		return;
	}
	if (addr >= diag_cache_start && addr < diag_cache_start + diag_cache_length) {
		diag_printf(DIAG_PREFIX "#%d 0x%lx cache 0x%lx\n", index, (unsigned long)addr,
		    (unsigned long)(addr - diag_slide));
		return;
	}
	for (int i = 0; i < diag_image_count; i++) {
		if (addr >= diag_images[i].lo && addr < diag_images[i].hi) {
			diag_printf(DIAG_PREFIX "#%d 0x%lx %s+0x%lx\n", index, (unsigned long)addr,
			    diag_images[i].name,
			    (unsigned long)(addr - diag_images[i].base + diag_images[i].text_vmaddr));
			return;
		}
	}
	diag_printf(DIAG_PREFIX "#%d 0x%lx ?\n", index, (unsigned long)addr);
}

static void
diag_signal(int signo, siginfo_t *info, void *context)
{
	ucontext_t *uc = (ucontext_t *)context;
	uintptr_t pc = 0, lr = 0, fp = 0, sp = 0;
	void *frames[40];
	int count, index = 0;

	if (diag_busy) {
		signal(signo, SIG_DFL);
		raise(signo);
		return;
	}
	diag_busy = 1;
	diag_printf(DIAG_PREFIX "=== signal %d pid=%d prog=%s ===\n", signo, (int)getpid(), diag_prog);
	if (info != NULL) {
		diag_printf(DIAG_PREFIX "code=%d addr=0x%lx\n", (int)info->si_code,
		    (unsigned long)(uintptr_t)info->si_addr);
	}
#if defined(__arm64__)
	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
		sp = (uintptr_t)uc->uc_mcontext->__ss.__sp;
		diag_printf(DIAG_PREFIX "pc=0x%lx lr=0x%lx fp=0x%lx sp=0x%lx x0=0x%lx x1=0x%lx\n",
		    (unsigned long)pc, (unsigned long)lr, (unsigned long)fp, (unsigned long)sp,
		    (unsigned long)uc->uc_mcontext->__ss.__x[0],
		    (unsigned long)uc->uc_mcontext->__ss.__x[1]);
	}
#endif
	diag_printf(DIAG_PREFIX "-- frame pointer chain --\n");
	diag_frame(index++, pc);
	diag_frame(index++, lr);
	if ((fp & 7) == 0 && fp >= 0x100000000UL && fp < 0x8000000000UL) {
		uintptr_t cur = fp;
		for (int i = 0; i < 36 && cur != 0; i++) {
			uintptr_t next = *(volatile uintptr_t *)cur;
			uintptr_t ret = *(volatile uintptr_t *)(cur + 8);
			if (ret == 0) {
				break;
			}
			diag_frame(index++, ret);
			if (next <= cur || next - cur > 0x100000UL) {
				break;
			}
			cur = next;
		}
	}
	diag_printf(DIAG_PREFIX "-- backtrace --\n");
	count = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
	for (int i = 0; i < count; i++) {
		diag_frame(index++, (uintptr_t)frames[i]);
	}
	diag_printf(DIAG_PREFIX "=== end signal %d ===\n", signo);
	signal(signo, SIG_DFL);
	raise(signo);
}

static void
diag_setup(void)
{
	static const int signals[] = { SIGTRAP, SIGABRT, SIGILL, SIGSEGV, SIGBUS, SIGSYS, SIGFPE };
	struct sigaction action, previous[sizeof(signals) / sizeof(signals[0])];
	int installed[sizeof(signals) / sizeof(signals[0])];
	const char *name = getprogname();
	size_t length = 0;

	if (name == NULL || strstr(name, "bili") == NULL) {
		return;
	}
	diag_prog = name;
	diag_console = open("/dev/console", O_WRONLY | O_NOCTTY);
	diag_cache_start = (uintptr_t)_dyld_get_shared_cache_range(&length);
	diag_cache_length = length;
	diag_slide = diag_cache_start - CACHE_BASE;
	/*
	 * The handlers go in first, before the stderr redirection, the image scan or any
	 * print, so a fault in any of those is caught and shown as well.
	 */
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = diag_signal;
	action.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND;
	sigemptyset(&action.sa_mask);
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		memset(&previous[i], 0, sizeof(previous[i]));
		installed[i] = sigaction(signals[i], &action, &previous[i]) == 0;
	}
	if (diag_console >= 0) {
		(void)dup2(diag_console, STDERR_FILENO);
	}
	_dyld_register_func_for_add_image(diag_image_added);
	diag_printf(DIAG_PREFIX "start pid=%d prog=%s images=%d cache=0x%lx+0x%lx slide=0x%lx stderr=%s\n",
	    (int)getpid(), name, (int)diag_image_count, (unsigned long)diag_cache_start,
	    (unsigned long)diag_cache_length, (unsigned long)diag_slide,
	    diag_console >= 0 ? "console" : "unchanged");
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		if (!installed[i]) {
			diag_printf(DIAG_PREFIX "signal %d: could not install\n", signals[i]);
			continue;
		}
		void *old = (void *)(previous[i].sa_flags & SA_SIGINFO ?
		    (void *)previous[i].sa_sigaction : (void *)previous[i].sa_handler);
		diag_printf(DIAG_PREFIX "signal %d: installed (previous 0x%lx flags 0x%x)\n", signals[i],
		    (unsigned long)(uintptr_t)old, previous[i].sa_flags);
	}
}

typedef id (*resolved_key_fn)(id self, SEL _cmd,
    unsigned long themeRef, id baseKey, double scaleFactor,
    long deviceIdiom, unsigned long deviceSubtype, long displayGamut,
    long layoutDirection, long sizeClassH, long sizeClassV,
    unsigned long memoryClass, unsigned long graphicsClass,
    id graphicsFallBackOrder, id deviceSubtypeFallBackOrder,
    id adjustBlock);

static uintptr_t slide;
static resolved_key_fn orig_resolved_key;
static int hooked;

static id
hakios_resolved_key(id self, SEL _cmd,
    unsigned long themeRef, id baseKey, double scaleFactor,
    long deviceIdiom, unsigned long deviceSubtype, long displayGamut,
    long layoutDirection, long sizeClassH, long sizeClassV,
    unsigned long memoryClass, unsigned long graphicsClass,
    id graphicsFallBackOrder, id deviceSubtypeFallBackOrder,
    id adjustBlock)
{
	id res = orig_resolved_key(self, _cmd, themeRef, baseKey, scaleFactor,
	    deviceIdiom, deviceSubtype, displayGamut, layoutDirection,
	    sizeClassH, sizeClassV, memoryClass, graphicsClass,
	    graphicsFallBackOrder, deviceSubtypeFallBackOrder, adjustBlock);
	if (res == NULL && displayGamut == 0) {
		res = orig_resolved_key(self, _cmd, themeRef, baseKey, scaleFactor,
		    deviceIdiom, deviceSubtype, 1, layoutDirection,
		    sizeClassH, sizeClassV, memoryClass, graphicsClass,
		    graphicsFallBackOrder, deviceSubtypeFallBackOrder, adjustBlock);
	}
	return res;
}

static void
try_hook(void)
{
	if (hooked) {
		return;
	}
	Class cls = objc_getClass("CUICatalog");
	if (cls == NULL) {
		return;
	}
	SEL sel = sel_registerName(
	    "_resolvedRenditionKeyFromThemeRef:withBaseKey:scaleFactor:"
	    "deviceIdiom:deviceSubtype:displayGamut:layoutDirection:"
	    "sizeClassHorizontal:sizeClassVertical:memoryClass:graphicsClass:"
	    "graphicsFallBackOrder:deviceSubtypeFallBackOrder:"
	    "adjustRenditionKeyWithBlock:");
	Method m = class_getInstanceMethod(cls, sel);
	if (m == NULL) {
		return;
	}
	IMP orig = method_getImplementation(m);
	if ((uintptr_t)orig != CUI_RESOLVED_KEY_IMP + slide) {
		return;
	}
	orig_resolved_key = (resolved_key_fn)orig;
	method_setImplementation(m, (IMP)hakios_resolved_key);
	hooked = 1;
}

static void
image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	if (!hooked) {
		try_hook();
	}
}

__attribute__((constructor))
static void
hakios_cui_init(void)
{
	size_t length = 0;
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	diag_setup();
	try_hook();
	if (!hooked) {
		_dyld_register_func_for_add_image(image_added);
	}
}
