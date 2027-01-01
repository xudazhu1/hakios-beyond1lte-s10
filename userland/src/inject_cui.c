/*
 * libhc.dylib: injected into third-party apps (@app) so CoreUI falls back from
 * sRGB (displayGamut=0) to Display P3 (displayGamut=1) when an asset catalog only
 * ships P3 renditions, while keeping the display device tree in sRGB so Safari
 * and WebKit do not switch to 10-bit surfaces.
 * Address verified on iOS 16.5 (20F66) dyld_shared_cache_arm64.
 *
 * Also gives a third-party app its own OpenGL ES (the port's libhakios.gl.dylib: EAGLContext,
 * CAEAGLLayer handed over as IOSurfaces) when its main program links OpenGLES or, with appgl_lazy
 * on by default, when it first asks for an EAGLContext. References:
 * xiongnemo/hakios-alioth devices/redmi-k40/overlays/userland/src/inject_ui.c (MIT).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL
#define CUI_RESOLVED_KEY_IMP 0x19ee465f0UL

#define HAKIOS_GL "/redwood/lib/libhakios.gl.dylib"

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

static void
say(const char *format, ...)
{
	static int console = -1;
	char line[512];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	va_start(arguments, format);
	k += vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (k < 0) {
		return;
	}
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, line, (size_t)k);
}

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

/* ---- OpenGL ES for a third-party application ------------------------------------------------------ */

static bool app_gl;                     /* this application draws OpenGL ES of ours (app_opengl_es()) */

/* The main program's image: the one of type MH_EXECUTE (not image 0: with libraries inserted that is the first). */
static uint32_t
main_image(void)
{
	for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
		const struct mach_header *header = _dyld_get_image_header(i);

		if (header != NULL && header->filetype == MH_EXECUTE) {
			return i;
		}
	}
	return 0;
}

/* Whether the main program itself names OpenGLES among its libraries. */
static bool
main_links_opengles(void)
{
	const struct mach_header_64 *header = (const struct mach_header_64 *)_dyld_get_image_header(main_image());
	const struct load_command *command;

	if (header == NULL || header->magic != MH_MAGIC_64) {
		return false;
	}
	command = (const struct load_command *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (command->cmd == LC_LOAD_DYLIB || command->cmd == LC_LOAD_WEAK_DYLIB) {
			const struct dylib_command *library = (const struct dylib_command *)command;

			if (strstr((const char *)library + library->dylib.name.offset, "/OpenGLES.framework/OpenGLES") != NULL) {
				return true;
			}
		}
		command = (const struct load_command *)((const char *)command + command->cmdsize);
	}
	return false;
}

static void gl_lazy_hooks(void);
static IMP fr_hook(Class cls, const char *name, IMP imp);
static bool gl_lazy_wanted;             /* an EAGLContext asked for loads the library (gl_lazy_hooks()) */

static void
app_gl_load(const char *why)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

	os_unfair_lock_lock(&lock);
	if (!app_gl) {
		if (dlopen(HAKIOS_GL, RTLD_NOW) == NULL) {
			say("%s: %s\n", HAKIOS_GL, dlerror());
		} else {
			app_gl = true;
			say("OpenGL ES of its own for %s (%s): %s\n", _dyld_get_image_name(main_image()), why, HAKIOS_GL);
		}
	}
	os_unfair_lock_unlock(&lock);
}

/*
 * An application whose main program does not link OpenGLES gets it at the first EAGLContext it asks for
 * (an engine that is an embedded framework, SpriteKit/SceneKit/GLKit, CoreImage). appgl_lazy=0: only the
 * main program's own OpenGLES (appgl=0: none at all).
 */
static void
app_opengl_es(void)
{
	const char *path = _dyld_get_image_name(main_image());
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (path == NULL || strncmp(path, "/Applications/", 14) == 0 || strncmp(path, "/System/", 8) == 0 ||
	    strncmp(path, "/private/var/staged_system_apps/", 32) == 0) {
		return;
	}
	(void)sysctlbyname("kern.bootargs", arguments, &size, NULL, 0);
	if (strstr(arguments, "appgl=0") != NULL) {
		return;
	}
	if (access(HAKIOS_GL, R_OK) != 0) {
		return;                 /* (an image without the library) */
	}
	if (main_links_opengles()) {
		app_gl_load("its program links OpenGLES");
	} else if (strstr(arguments, "appgl_lazy=0") == NULL) {
		gl_lazy_wanted = true;
		gl_lazy_hooks();
	}
}

/*
 * EAGLContext's initialisers while the library is not loaded: the first one called loads it -- its
 * constructor puts its own initialisers in their place -- and the call goes on to what EAGLContext has
 * then (Apple's, if the library could not be loaded).
 */
static IMP gl_lazy_api_original, gl_lazy_share_original, gl_lazy_props_original;

static IMP
gl_lazy_now(id self, SEL selector, IMP lazy, IMP original)
{
	Method m;
	IMP now;

	app_gl_load("an EAGLContext asked for");
	m = class_getInstanceMethod(object_getClass(self), selector);
	now = m != NULL ? method_getImplementation(m) : NULL;
	return now == NULL || now == lazy ? original : now;
}

static id
gl_lazy_api(id self, SEL selector, unsigned long api)
{
	IMP now = gl_lazy_now(self, selector, (IMP)gl_lazy_api, gl_lazy_api_original);

	return ((id (*)(id, SEL, unsigned long))now)(self, selector, api);
}

static id
gl_lazy_share(id self, SEL selector, unsigned long api, id sharegroup)
{
	IMP now = gl_lazy_now(self, selector, (IMP)gl_lazy_share, gl_lazy_share_original);

	return ((id (*)(id, SEL, unsigned long, id))now)(self, selector, api, sharegroup);
}

static id
gl_lazy_props(id self, SEL selector, unsigned long api, id properties)
{
	IMP now = gl_lazy_now(self, selector, (IMP)gl_lazy_props, gl_lazy_props_original);

	return ((id (*)(id, SEL, unsigned long, id))now)(self, selector, api, properties);
}

static void
gl_lazy_hooks(void)
{
	static int done;
	Class context;

	if (!gl_lazy_wanted || app_gl || __atomic_load_n(&done, __ATOMIC_ACQUIRE) ||
	    (context = objc_getClass("EAGLContext")) == Nil || __atomic_exchange_n(&done, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	gl_lazy_api_original = fr_hook(context, "initWithAPI:", (IMP)gl_lazy_api);
	gl_lazy_share_original = fr_hook(context, "initWithAPI:sharegroup:", (IMP)gl_lazy_share);
	gl_lazy_props_original = fr_hook(context, "initWithAPI:properties:", (IMP)gl_lazy_props);
}

/* ---- CoreVideo texture cache and OpenGLES's bundle for an application with app_gl ------------------ */

extern int CVOpenGLESTextureCacheCreate(const void *allocator, const void *cache_attributes, void *context,
    const void *texture_attributes, void **cache) __attribute__((weak_import));

static int
cv_cache_create(const void *allocator, const void *cache_attributes, void *context, const void *texture_attributes,
    void **cache)
{
	void *given = context;
	int result;

	if (app_gl && context == NULL) {
		Class class = objc_getClass("EAGLContext");
		void *(*last)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "hakios_gl_app_context");

		context = class ? ((void *(*)(Class, SEL))objc_msgSend)(class, sel_registerName("currentContext")) : NULL;
		if (context == NULL && last != NULL) {
			context = last();
		}
	}
	result = CVOpenGLESTextureCacheCreate(allocator, cache_attributes, context, texture_attributes, cache);
	if (app_gl && given != context) {
		say("CVOpenGLESTextureCacheCreate(context %p%s): %d\n", context,
		    context != NULL ? ", made the current one" : ", and none is current", result);
	}
	return result;
}

#define OPENGLES_DIR    "/System/Library/Frameworks/OpenGLES.framework"
#define OSMESA          "/redwood/lib/libOSMesa.8.dylib"
static int appgl_bundle = -1;           /* (-1: the boot-args not read yet) */
static void *(*osmesa_proc)(const char *);

static bool
is_opengles_id(CFStringRef identifier)
{
	char name[64];

	return identifier != NULL && CFStringGetCString(identifier, name, sizeof(name), kCFStringEncodingUTF8) &&
	    strcasecmp(name, "com.apple.opengles") == 0;
}

static bool
gl_bundle_fix(void)
{
	if (appgl_bundle < 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		(void)sysctlbyname("kern.bootargs", arguments, &size, NULL, 0);
		appgl_bundle = strstr(arguments, "appgl_bundle=0") == NULL;
	}
	return appgl_bundle == 1;
}

static CFBundleRef
gl_bundle_with_identifier(CFStringRef identifier)
{
	CFBundleRef bundle = CFBundleGetBundleWithIdentifier(identifier);

	if (!(app_gl || gl_lazy_wanted) || !is_opengles_id(identifier)) {
		return bundle;
	}
	if (bundle == NULL && gl_bundle_fix()) {
		static CFBundleRef made;

		if (made == NULL) {
			CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)OPENGLES_DIR,
			    (CFIndex)strlen(OPENGLES_DIR), true);

			if (url != NULL) {
				made = CFBundleCreate(NULL, url);
				CFRelease(url);
			}
		}
		bundle = made;
	}
	return bundle;
}

static void *
gl_bundle_function(CFBundleRef bundle, CFStringRef name)
{
	static unsigned missed_told;
	static void *opengles;
	void *p = CFBundleGetFunctionPointerForName(bundle, name);
	char fn[96] = "";

	if (!(app_gl || gl_lazy_wanted)) {
		return p;
	}
	if (name != NULL) {
		(void)CFStringGetCString(name, fn, sizeof(fn), kCFStringEncodingUTF8);
	}
	if (bundle == NULL || !is_opengles_id(CFBundleGetIdentifier(bundle)) || p != NULL) {
		return p;
	}
	if (gl_bundle_fix() && fn[0] != '\0') {
		const char *from = "OpenGLES's image";

		if (opengles == NULL) {
			opengles = dlopen(OPENGLES_DIR "/OpenGLES", RTLD_LAZY | RTLD_NOLOAD);
		}
		p = opengles != NULL ? dlsym(opengles, fn) : NULL;
		if (p == NULL && app_gl) {
			if (osmesa_proc == NULL) {
				void *osmesa = dlopen(OSMESA, RTLD_LAZY | RTLD_NOLOAD);

				osmesa_proc = osmesa != NULL ?
				    (void *(*)(const char *))dlsym(osmesa, "OSMesaGetProcAddress") : NULL;
			}
			p = osmesa_proc != NULL ? osmesa_proc(fn) : NULL;
			from = "Mesa's own";
		}
		if (missed_told++ < 8) {
			say("OpenGLES's bundle: %s -> NULL (its executable loaded: %s); appgl_bundle: %s %p\n",
			    fn, CFBundleIsExecutableLoaded(bundle) ? "yes" : "no", from, p);
		}
		return p;
	}
	return p;
}

static int wk_should_hooked;
static BOOL (*orig_wk_should_load)(id, SEL, id);

static bool
is_poster_proc(void)
{
	const char *p = getprogname();
	return p != NULL && (strcmp(p, "CollectionsPoster") == 0 || strcmp(p, "PosterBoard") == 0);
}

static BOOL
wk_should_load_hook(id self, SEL _cmd, id url)
{
	BOOL r = orig_wk_should_load(self, _cmd, url);
	if (!r && url != NULL) {
		id pstr = ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path"));
		if (pstr != NULL && CFGetTypeID((CFTypeRef)pstr) == CFStringGetTypeID()) {
			char buf[256] = "";
			CFStringGetCString((CFStringRef)pstr, buf, sizeof(buf), kCFStringEncodingUTF8);
			if (strstr(buf, "375w-812h@3x~iphone") != NULL) {
				return YES;
			}
		}
	}
	return r;
}

static void
try_hook_wk_should_load(void)
{
	if (wk_should_hooked || !is_poster_proc()) {
		return;
	}
	Class bnd = objc_getClass("WKWallpaperBundle");
	if (bnd == NULL) {
		return;
	}
	Method m = class_getClassMethod(bnd, sel_registerName("shouldLoadWallpaperBundleAtURL:"));
	if (m != NULL) {
		orig_wk_should_load = (BOOL (*)(id, SEL, id))method_setImplementation(m, (IMP)wk_should_load_hook);
	}
	wk_should_hooked = 1;
}

/* (dyld's interposing: this library is inserted, DYLD_INSERT_LIBRARIES) */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposed[] = {
	{ (const void *)cv_cache_create, (const void *)CVOpenGLESTextureCacheCreate },
	{ (const void *)gl_bundle_with_identifier, (const void *)CFBundleGetBundleWithIdentifier },
	{ (const void *)gl_bundle_function, (const void *)CFBundleGetFunctionPointerForName },
};

static int crash_console_fd = -1;       /* /dev/console, kept for the crash handler and stdout */

/*
 * gl1207 diagnostic: the Metal driver (userland/src/hakiosmetal_air.m) logs through stdout, which a
 * third-party application's launchd job does not connect to the console. Give Bilibili's process the
 * console on fd 1 so the driver's messages reach the serial log; the same console fd is kept for the
 * crash handler. HAKIOS_METAL_LOG=0 leaves stdout as it was.
 */
static void
metal_log_to_console(void)
{
	const char *setting;
	int console;

	const char *prog = getprogname();

	/* gl1232: also route Aweme stdout to /dev/console for Metal driver logs */
	if (prog == NULL || (strcmp(prog, "bili-universal") != 0 && strcmp(prog, "Aweme") != 0)) {
		return;
	}
	setting = getenv("HAKIOS_METAL_LOG");
	if (setting != NULL && strcmp(setting, "0") == 0) {
		return;
	}
	console = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (console < 0) {
		return;
	}
	if (dup2(console, STDOUT_FILENO) >= 0) {
		setvbuf(stdout, NULL, _IONBF, 0);
		crash_console_fd = console;
		console = -1;                   /* kept: the crash handler writes here */
		say("stdout to /dev/console for the Metal driver's log\n");
	}
	if (console >= 0) {
		close(console);
	}
}

/*
 * gl1210 diagnostic: the crashes of Bilibili's own background threads (SIGABRT inside CoreGraphics
 * from YYTextLayout, SIGSEGV elsewhere) left no stack on the serial console. Install handlers for the
 * fatal signals that write the fault address, PC/LR/FP/SP and a frame-pointer backtrace, naming the
 * image each address belongs to, to the console fd, and then die of the same signal as before.
 * The handler is installed once in the constructor and again about two seconds later on a global
 * queue (after the application and its libraries have installed their own). sigaction is not
 * interposed and image_added does no dyld lookups; both were found to freeze Bilibili in gl1209.
 * Only bili-universal is touched.
 */
#define CRASH_IMAGES 768
#define CRASH_NAME   160

struct crash_image {
	uintptr_t start, end;
	char name[CRASH_NAME];
};

static struct crash_image crash_images[CRASH_IMAGES];
static int crash_image_count;
static int crash_diag_on;
static volatile sig_atomic_t crash_in_handler;
static int (*crash_real_sigaction)(int, const struct sigaction *, struct sigaction *);

static int
crash_is_bili(void)
{
	return getprogname() != NULL && strcmp(getprogname(), "bili-universal") == 0;
}

static void
crash_image_add(const struct mach_header_64 *h, intptr_t slide_i, const char *path)
{
	const struct load_command *lc;
	const char *base;
	uint64_t vmaddr = 0, vmsize = 0;
	uintptr_t start, end;
	int count, known = 0;

	if (h == NULL || h->magic != MH_MAGIC_64 || path == NULL) {
		return;
	}
	count = __atomic_load_n(&crash_image_count, __ATOMIC_ACQUIRE);
	if (count >= CRASH_IMAGES) {
		return;
	}
	lc = (const struct load_command *)((const char *)h + sizeof(*h));
	for (uint32_t c = 0; c < h->ncmds; c++) {
		if (lc->cmdsize < sizeof(struct load_command)) {
			break;
		}
		if (lc->cmd == LC_SEGMENT_64) {
			const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;

			if (strncmp(seg->segname, "__TEXT", sizeof(seg->segname)) == 0) {
				vmaddr = seg->vmaddr;
				vmsize = seg->vmsize;
				break;
			}
		}
		lc = (const struct load_command *)((const char *)lc + lc->cmdsize);
	}
	if (vmaddr == 0 || vmsize == 0) {
		return;
	}
	start = (uintptr_t)(vmaddr + (uint64_t)slide_i);
	end = start + (uintptr_t)vmsize;
	for (int k = 0; k < count; k++) {
		if (crash_images[k].start == start) {
			known = 1;
			break;
		}
	}
	if (known) {
		return;
	}
	base = strrchr(path, '/');
	base = base != NULL ? base + 1 : path;
	crash_images[count].start = start;
	crash_images[count].end = end;
	strlcpy(crash_images[count].name, base, sizeof(crash_images[count].name));
	__atomic_store_n(&crash_image_count, count + 1, __ATOMIC_RELEASE);
}

static void
crash_images_refresh(void)
{
	uint32_t n = _dyld_image_count();

	for (uint32_t i = 0; i < n; i++) {
		crash_image_add((const struct mach_header_64 *)_dyld_get_image_header(i),
		    _dyld_get_image_vmaddr_slide(i), _dyld_get_image_name(i));
	}
}

static void
crash_put(char *line, size_t *n, size_t cap, const char *s)
{
	while (*s != '\0' && *n + 1 < cap) {
		line[(*n)++] = *s++;
	}
}

static void
crash_hex(char *line, size_t *n, size_t cap, uint64_t v)
{
	static const char digits[] = "0123456789abcdef";
	char tmp[16];
	int k = 0;

	if (v == 0) {
		tmp[k++] = '0';
	} else {
		while (v != 0 && k < (int)sizeof(tmp)) {
			tmp[k++] = digits[v & 15];
			v >>= 4;
		}
	}
	crash_put(line, n, cap, "0x");
	while (k > 0 && *n + 1 < cap) {
		line[(*n)++] = tmp[--k];
	}
}

static void
crash_addr(char *line, size_t *n, size_t cap, uintptr_t addr)
{
	int count = __atomic_load_n(&crash_image_count, __ATOMIC_ACQUIRE);

	crash_hex(line, n, cap, addr);
	for (int i = count - 1; i >= 0; i--) {
		if (addr >= crash_images[i].start && addr < crash_images[i].end) {
			crash_put(line, n, cap, "@");
			crash_put(line, n, cap, crash_images[i].name);
			crash_put(line, n, cap, "+");
			crash_hex(line, n, cap, addr - crash_images[i].start);
			break;
		}
	}
}

static void
crash_handler(int sig, siginfo_t *info, void *context)
{
	char line[1024];
	size_t n = 0;
	ucontext_t *uc = (ucontext_t *)context;
	uintptr_t pc = 0, lr = 0, fp = 0, sp = 0;
	const char *name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGABRT ? "SIGABRT" :
	    sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" : sig == SIGTRAP ? "SIGTRAP" : "signal";
	int fd;

	if (crash_in_handler != 0) {
		_exit(128 + sig);               /* never hang in a nested fault */
	}
	crash_in_handler = 1;
	fd = crash_console_fd >= 0 ? crash_console_fd : STDERR_FILENO;

#if defined(__arm64__) || defined(__aarch64__)
	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
		sp = (uintptr_t)uc->uc_mcontext->__ss.__sp;
	}
#else
	(void)uc;
#endif
	crash_put(line, &n, sizeof(line), "hakios: bili-universal[");
	crash_hex(line, &n, sizeof(line), (uint64_t)getpid());
	crash_put(line, &n, sizeof(line), "]: crash ");
	crash_put(line, &n, sizeof(line), name);
	crash_put(line, &n, sizeof(line), " sig=");
	crash_hex(line, &n, sizeof(line), (uint64_t)sig);
	crash_put(line, &n, sizeof(line), " fault=");
	crash_hex(line, &n, sizeof(line), info != NULL ? (uintptr_t)info->si_addr : 0);
	crash_put(line, &n, sizeof(line), " code=");
	crash_hex(line, &n, sizeof(line), info != NULL ? (uint64_t)info->si_code : 0);
	crash_put(line, &n, sizeof(line), " pc=");
	crash_addr(line, &n, sizeof(line), pc);
	crash_put(line, &n, sizeof(line), " lr=");
	crash_addr(line, &n, sizeof(line), lr);
	crash_put(line, &n, sizeof(line), " fp=");
	crash_hex(line, &n, sizeof(line), fp);
	crash_put(line, &n, sizeof(line), " sp=");
	crash_hex(line, &n, sizeof(line), sp);
	crash_put(line, &n, sizeof(line), "\n");
	(void)write(fd, line, n);

	for (unsigned frame = 0; frame < 24 && fp != 0; frame++) {
		uintptr_t next, ret;

		if (fp < sp || fp < 0x1000 || (fp & 7) != 0 || fp > sp + (32u << 20)) {
			break;
		}
		next = ((const uintptr_t *)fp)[0];
		ret = ((const uintptr_t *)fp)[1];
		if (ret == 0) {
			break;
		}
		n = 0;
		crash_put(line, &n, sizeof(line), "hakios: bili-universal[");
		crash_hex(line, &n, sizeof(line), (uint64_t)getpid());
		crash_put(line, &n, sizeof(line), "]:   frame ");
		crash_hex(line, &n, sizeof(line), frame);
		crash_put(line, &n, sizeof(line), " ret=");
		crash_addr(line, &n, sizeof(line), ret);
		crash_put(line, &n, sizeof(line), " fp=");
		crash_hex(line, &n, sizeof(line), fp);
		crash_put(line, &n, sizeof(line), "\n");
		(void)write(fd, line, n);
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	{
		struct sigaction dfl = { 0 };

		dfl.sa_handler = SIG_DFL;
		if (crash_real_sigaction != NULL) {
			crash_real_sigaction(sig, &dfl, NULL);
		}
		raise(sig);
	}
	_exit(128 + sig);
}

static void
crash_resolve(void)
{
	if (crash_real_sigaction == NULL) {
		crash_real_sigaction = (int (*)(int, const struct sigaction *, struct sigaction *))
		    dlsym(RTLD_NEXT, "sigaction");
	}
}

static void
crash_install_handlers(void)
{
	static const int sigs[] = { SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGTRAP };
	struct sigaction sa;

	if (crash_real_sigaction == NULL) {
		return;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = crash_handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		crash_real_sigaction(sigs[i], &sa, NULL);
	}
}

/* Two seconds after launch, once the application and its libraries installed their own handlers. */
static void
crash_rearm(void *context)
{
	(void)context;
	if (!crash_diag_on) {
		return;
	}
	crash_install_handlers();
	crash_images_refresh();
	say("crash diagnostic re-armed (%d images)\n", crash_image_count);
}

static void
crash_diag_init(void)
{
	if (!crash_is_bili()) {
		return;
	}
	crash_resolve();
	if (crash_real_sigaction == NULL) {
		say("crash diagnostic: sigaction not found\n");
		return;
	}
	crash_images_refresh();
	if (crash_console_fd < 0) {
		crash_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	crash_diag_on = 1;
	crash_install_handlers();
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * 1000000000LL)),
	    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, crash_rearm);
	say("crash diagnostic installed (SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGTRAP, %d images, console fd %d)\n",
	    crash_image_count, crash_console_fd);
}

static IMP
fr_hook(Class cls, const char *name, IMP imp)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));

	return m != NULL ? method_setImplementation(m, imp) : NULL;
}

/* ---- Software CMDeviceMotion fusion (accel + magnetometer) for devices without Apple SPU ------------ */

typedef struct {
	double x;
	double y;
	double z;
} dm_vec3;

typedef struct {
	dm_vec3 field;
	int32_t accuracy;
} dm_cal_mag;

#define DM_CAL_MAX_PTS 64

static bool dm_hooked;
static bool dm_active;
static bool dm_has_grav;
static bool dm_has_mag;
static bool dm_has_prev_raw;
static bool dm_has_heading;
static bool dm_upright;
static bool dm_prefs_loaded;
static bool dm_cal_2d_ok;
static bool dm_cal_3d_ok;
static dm_vec3 dm_grav = { 0.0, 0.0, -1.0 };
static dm_vec3 dm_user_acc = { 0.0, 0.0, 0.0 };
static dm_vec3 dm_mag = { 0.0, 0.0, 0.0 };
static dm_vec3 dm_mag_raw = { 0.0, 0.0, 0.0 };
static dm_vec3 dm_prev_raw = { 0.0, 0.0, 0.0 };
static dm_vec3 dm_bias = { 0.0, 0.0, 0.0 };
static dm_vec3 dm_saved_bias = { 0.0, 0.0, 0.0 };
static double dm_cal_radius = 0.0;
static dm_vec3 dm_cal_pts[DM_CAL_MAX_PTS];
static unsigned dm_cal_count;
static unsigned dm_cal_head;
static unsigned dm_cal_since_fit;
static double dm_heading = 0.0;
static double dm_timestamp = 0.0;
static id dm_singleton;
static os_unfair_lock dm_lock = OS_UNFAIR_LOCK_INIT;
/* diag_start_xudaz */
static unsigned dm_mag_log_cnt;
/* diag_end_xudaz */

static bool
dm_solve_linear(int n, double a[4][5], double out[4])
{
	for (int i = 0; i < n; i++) {
		int piv = i;
		double best = fabs(a[i][i]);
		for (int r = i + 1; r < n; r++) {
			if (fabs(a[r][i]) > best) {
				best = fabs(a[r][i]);
				piv = r;
			}
		}
		if (best < 1e-9) {
			return false;
		}
		if (piv != i) {
			for (int c = i; c <= n; c++) {
				double tmp = a[i][c];
				a[i][c] = a[piv][c];
				a[piv][c] = tmp;
			}
		}
		double diag = a[i][i];
		for (int c = i; c <= n; c++) {
			a[i][c] /= diag;
		}
		for (int r = 0; r < n; r++) {
			if (r == i) {
				continue;
			}
			double f = a[r][i];
			for (int c = i; c <= n; c++) {
				a[r][c] -= f * a[i][c];
			}
		}
	}
	for (int i = 0; i < n; i++) {
		out[i] = a[i][n];
	}
	return true;
}

static bool
dm_pref_read_double(CFStringRef key, double *out)
{
	CFPropertyListRef v = CFPreferencesCopyAppValue(key, kCFPreferencesCurrentApplication);
	bool ok = false;

	if (v != NULL) {
		if (CFGetTypeID(v) == CFNumberGetTypeID()) {
			ok = CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, out);
		}
		CFRelease(v);
	}
	return ok;
}

static void
dm_pref_write_double(CFStringRef key, double val)
{
	CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &val);
	if (n != NULL) {
		CFPreferencesSetAppValue(key, n, kCFPreferencesCurrentApplication);
		CFRelease(n);
	}
}

static void
dm_prefs_load(void)
{
	double bx = 0.0, by = 0.0, bz = 0.0, br = 0.0;

	if (dm_prefs_loaded) {
		return;
	}
	dm_prefs_loaded = true;
	if (dm_pref_read_double(CFSTR("hakios_mag_bias_x"), &bx) &&
	    dm_pref_read_double(CFSTR("hakios_mag_bias_y"), &by) &&
	    dm_pref_read_double(CFSTR("hakios_mag_bias_z"), &bz) &&
	    dm_pref_read_double(CFSTR("hakios_mag_bias_r"), &br) &&
	    br >= 5.0 && br <= 80.0 &&
	    fabs(bx) < 500.0 && fabs(by) < 500.0 && fabs(bz) < 500.0) {
		dm_bias.x = bx;
		dm_bias.y = by;
		dm_bias.z = bz;
		dm_saved_bias = dm_bias;
		dm_cal_radius = br;
		dm_cal_3d_ok = true;
		dm_cal_2d_ok = true;
		/* diag_start_xudaz */
		say("[gl1508-diag] CAL loaded prefs bias=(%.2f,%.2f,%.2f) R=%.2f\n", bx, by, bz, br);
		/* diag_end_xudaz */
	}
}

static void
dm_prefs_save_if_changed(void)
{
	double dx = dm_bias.x - dm_saved_bias.x;
	double dy = dm_bias.y - dm_saved_bias.y;
	double dz = dm_bias.z - dm_saved_bias.z;

	if (dm_saved_bias.x != 0.0 || dm_saved_bias.y != 0.0 || dm_saved_bias.z != 0.0) {
		if (sqrt(dx * dx + dy * dy + dz * dz) < 0.5) {
			return;
		}
	}
	dm_pref_write_double(CFSTR("hakios_mag_bias_x"), dm_bias.x);
	dm_pref_write_double(CFSTR("hakios_mag_bias_y"), dm_bias.y);
	dm_pref_write_double(CFSTR("hakios_mag_bias_z"), dm_bias.z);
	dm_pref_write_double(CFSTR("hakios_mag_bias_r"), dm_cal_radius);
	CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
	dm_saved_bias = dm_bias;
}

static void
dm_cal_update(dm_vec3 m)
{
	/* Reject sudden strong-magnet spikes (> 12 uT jump between consecutive samples). */
	if (dm_has_prev_raw) {
		double dx = m.x - dm_prev_raw.x;
		double dy = m.y - dm_prev_raw.y;
		double dz = m.z - dm_prev_raw.z;
		if (dx * dx + dy * dy + dz * dz > 144.0) {
			dm_prev_raw = m;
			return;
		}
	}
	dm_prev_raw = m;
	dm_has_prev_raw = true;

	/* Once 3D sphere is known, reject outliers far from the Earth field sphere. */
	if (dm_cal_3d_ok && dm_cal_radius >= 5.0) {
		double dx = m.x - dm_bias.x;
		double dy = m.y - dm_bias.y;
		double dz = m.z - dm_bias.z;
		double r = sqrt(dx * dx + dy * dy + dz * dz);
		if (r < 0.5 * dm_cal_radius || r > 1.8 * dm_cal_radius) {
			return;
		}
	}

	/* Only accept spatially distinct points (>= 1.2 uT from every buffered sample). */
	for (unsigned i = 0; i < dm_cal_count; i++) {
		double dx = m.x - dm_cal_pts[i].x;
		double dy = m.y - dm_cal_pts[i].y;
		double dz = m.z - dm_cal_pts[i].z;
		if (dx * dx + dy * dy + dz * dz < 1.44) {
			return;
		}
	}
	dm_cal_pts[dm_cal_head] = m;
	dm_cal_head = (dm_cal_head + 1) % DM_CAL_MAX_PTS;
	if (dm_cal_count < DM_CAL_MAX_PTS) {
		dm_cal_count++;
	}
	dm_cal_since_fit++;
	if (dm_cal_count < 10 || dm_cal_since_fit < 4) {
		return;
	}
	dm_cal_since_fit = 0;

	/* Compute bounds and mean for numerical centering. */
	double minx = dm_cal_pts[0].x, maxx = minx;
	double miny = dm_cal_pts[0].y, maxy = miny;
	double minz = dm_cal_pts[0].z, maxz = minz;
	double mx = 0.0, my = 0.0, mz = 0.0;
	for (unsigned i = 0; i < dm_cal_count; i++) {
		dm_vec3 p = dm_cal_pts[i];
		if (p.x < minx) minx = p.x;
		if (p.x > maxx) maxx = p.x;
		if (p.y < miny) miny = p.y;
		if (p.y > maxy) maxy = p.y;
		if (p.z < minz) minz = p.z;
		if (p.z > maxz) maxz = p.z;
		mx += p.x;
		my += p.y;
		mz += p.z;
	}
	mx /= (double)dm_cal_count;
	my /= (double)dm_cal_count;
	mz /= (double)dm_cal_count;

	double spanx = maxx - minx;
	double spany = maxy - miny;
	double spanz = maxz - minz;

	/* 3D Kasa sphere fit when all 3 axes have sufficient spread. */
	if (dm_cal_count >= 16 && spanx >= 8.0 && spany >= 8.0 && spanz >= 8.0) {
		double mat[4][5];
		double sol[4];
		memset(mat, 0, sizeof(mat));
		for (unsigned i = 0; i < dm_cal_count; i++) {
			double x = dm_cal_pts[i].x - mx;
			double y = dm_cal_pts[i].y - my;
			double z = dm_cal_pts[i].z - mz;
			double row[4] = { 2.0 * x, 2.0 * y, 2.0 * z, 1.0 };
			double rhs = x * x + y * y + z * z;
			for (int r = 0; r < 4; r++) {
				for (int c = 0; c < 4; c++) {
					mat[r][c] += row[r] * row[c];
				}
				mat[r][4] += row[r] * rhs;
			}
		}
		if (dm_solve_linear(4, mat, sol)) {
			double rad2 = sol[0] * sol[0] + sol[1] * sol[1] + sol[2] * sol[2] + sol[3];
			if (rad2 > 25.0 && rad2 < 6400.0) {
				double rad = sqrt(rad2);
				double bx = sol[0] + mx;
				double by = sol[1] + my;
				double bz = sol[2] + mz;
				double err2 = 0.0;
				for (unsigned i = 0; i < dm_cal_count; i++) {
					double dx = dm_cal_pts[i].x - bx;
					double dy = dm_cal_pts[i].y - by;
					double dz = dm_cal_pts[i].z - bz;
					double e = sqrt(dx * dx + dy * dy + dz * dz) - rad;
					err2 += e * e;
				}
				double rms = sqrt(err2 / (double)dm_cal_count);
				if (rms < 0.25 * rad) {
					dm_bias.x = bx;
					dm_bias.y = by;
					dm_bias.z = bz;
					dm_cal_radius = rad;
					dm_cal_3d_ok = true;
					dm_cal_2d_ok = true;
					dm_prefs_save_if_changed();
					/* diag_start_xudaz */
					say("[gl1508-diag] CAL 3D N=%u bias=(%.2f,%.2f,%.2f) R=%.2f rms=%.2f\n",
					    dm_cal_count, bx, by, bz, rad, rms);
					/* diag_end_xudaz */
					return;
				}
			}
		}
	}

	/* 2D horizontal circle fallback before 3D figure-8 completes. */
	if (!dm_cal_3d_ok && dm_cal_count >= 10 && spanx >= 8.0 && spany >= 8.0) {
		double mat[4][5];
		double sol[4];
		memset(mat, 0, sizeof(mat));
		for (unsigned i = 0; i < dm_cal_count; i++) {
			double x = dm_cal_pts[i].x - mx;
			double y = dm_cal_pts[i].y - my;
			double row[3] = { 2.0 * x, 2.0 * y, 1.0 };
			double rhs = x * x + y * y;
			for (int r = 0; r < 3; r++) {
				for (int c = 0; c < 3; c++) {
					mat[r][c] += row[r] * row[c];
				}
				mat[r][3] += row[r] * rhs;
			}
		}
		if (dm_solve_linear(3, mat, sol)) {
			double rad2 = sol[0] * sol[0] + sol[1] * sol[1] + sol[2];
			if (rad2 > 16.0 && rad2 < 4225.0) {
				double rad = sqrt(rad2);
				double bx = sol[0] + mx;
				double by = sol[1] + my;
				double err2 = 0.0;
				for (unsigned i = 0; i < dm_cal_count; i++) {
					double dx = dm_cal_pts[i].x - bx;
					double dy = dm_cal_pts[i].y - by;
					double e = sqrt(dx * dx + dy * dy) - rad;
					err2 += e * e;
				}
				double rms = sqrt(err2 / (double)dm_cal_count);
				if (rms < 0.25 * rad) {
					dm_bias.x = bx;
					dm_bias.y = by;
					dm_cal_2d_ok = true;
					/* diag_start_xudaz */
					say("[gl1508-diag] CAL 2D N=%u bias=(%.2f,%.2f,%.2f) Rh=%.2f rms=%.2f\n",
					    dm_cal_count, bx, by, dm_bias.z, rad, rms);
					/* diag_end_xudaz */
				}
			}
		}
	}
}

static id (*orig_dm_deviceMotion)(id, SEL);
static BOOL (*orig_dm_isAvailable)(id, SEL);
static BOOL (*orig_dm_isActive)(id, SEL);
static void (*orig_dm_start)(id, SEL);
static void (*orig_dm_startRef)(id, SEL, unsigned long);
static void (*orig_dm_stop)(id, SEL);

static double
dm_now_sec(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)mach_absolute_time() * (double)tb.numer / ((double)tb.denom * 1e9);
}

static id dm_retain_noop(id self, SEL _cmd) { (void)_cmd; return self; }
static void dm_release_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static double dm_get_heading(id self, SEL _cmd) { (void)self; (void)_cmd; return dm_heading; }
static dm_vec3 dm_get_gravity(id self, SEL _cmd) { (void)self; (void)_cmd; return dm_grav; }
static dm_vec3 dm_get_user_acc(id self, SEL _cmd) { (void)self; (void)_cmd; return dm_user_acc; }
static dm_vec3 dm_get_rot_rate(id self, SEL _cmd) { (void)self; (void)_cmd; dm_vec3 z = { 0.0, 0.0, 0.0 }; return z; }
static dm_cal_mag dm_get_mag_field(id self, SEL _cmd) { (void)self; (void)_cmd; dm_cal_mag m = { dm_mag, 2 }; return m; }
static int dm_get_cal_level(id self, SEL _cmd) { (void)self; (void)_cmd; return 3; }
static double dm_get_timestamp(id self, SEL _cmd) { (void)self; (void)_cmd; return dm_timestamp; }
static id dm_get_attitude(id self, SEL _cmd) { (void)self; (void)_cmd; return nil; }
static double dm_get_heading_acc(id self, SEL _cmd) { (void)self; (void)_cmd; return 15.0; }

static void
dm_create_singleton(void)
{
	if (dm_singleton != nil) {
		return;
	}
	Class base = objc_getClass("NSObject");
	if (base == NULL) {
		return;
	}
	Class cls = objc_allocateClassPair(base, "HakiosDeviceMotion", 0);
	if (cls == NULL) {
		cls = objc_getClass("HakiosDeviceMotion");
	} else {
		class_addMethod(cls, sel_registerName("retain"), (IMP)dm_retain_noop, "@@:");
		class_addMethod(cls, sel_registerName("autorelease"), (IMP)dm_retain_noop, "@@:");
		class_addMethod(cls, sel_registerName("release"), (IMP)dm_release_noop, "v@:");
		class_addMethod(cls, sel_registerName("heading"), (IMP)dm_get_heading, "d@:");
		class_addMethod(cls, sel_registerName("gravity"), (IMP)dm_get_gravity, "{?=ddd}@:");
		class_addMethod(cls, sel_registerName("userAcceleration"), (IMP)dm_get_user_acc, "{?=ddd}@:");
		class_addMethod(cls, sel_registerName("rotationRate"), (IMP)dm_get_rot_rate, "{?=ddd}@:");
		class_addMethod(cls, sel_registerName("magneticField"), (IMP)dm_get_mag_field, "{?={?=ddd}i}@:");
		class_addMethod(cls, sel_registerName("magneticFieldCalibrationLevel"), (IMP)dm_get_cal_level, "i@:");
		class_addMethod(cls, sel_registerName("headingAccuracy"), (IMP)dm_get_heading_acc, "d@:");
		class_addMethod(cls, sel_registerName("timestamp"), (IMP)dm_get_timestamp, "d@:");
		class_addMethod(cls, sel_registerName("attitude"), (IMP)dm_get_attitude, "@@:");
		objc_registerClassPair(cls);
	}
	if (cls != NULL) {
		id obj = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));
		dm_singleton = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("init"));
	}
}

static void
dm_start_sensors(id self)
{
	((void (*)(id, SEL, double))objc_msgSend)(self, sel_registerName("setAccelerometerUpdateInterval:"), 0.02);
	((void (*)(id, SEL, double))objc_msgSend)(self, sel_registerName("setMagnetometerUpdateInterval:"), 0.025);
	((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("startAccelerometerUpdates"));
	((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("startMagnetometerUpdates"));
	os_unfair_lock_lock(&dm_lock);
	dm_prefs_load();
	dm_active = true;
	os_unfair_lock_unlock(&dm_lock);
}

static BOOL
hakios_dm_isAvailable(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static BOOL
hakios_dm_isActive(id self, SEL _cmd)
{
	if (dm_active) {
		return YES;
	}
	return orig_dm_isActive ? orig_dm_isActive(self, _cmd) : NO;
}

static void
hakios_dm_start(id self, SEL _cmd)
{
	if (orig_dm_start) {
		orig_dm_start(self, _cmd);
	}
	dm_start_sensors(self);
	/* diag_start_xudaz */
	say("[gl1504-diag] CMMotionManager startDeviceMotionUpdates -> accel+mag fusion active\n");
	/* diag_end_xudaz */
}

static void
hakios_dm_startRef(id self, SEL _cmd, unsigned long frame)
{
	if (orig_dm_startRef) {
		orig_dm_startRef(self, _cmd, frame);
	}
	dm_start_sensors(self);
	/* diag_start_xudaz */
	say("[gl1504-diag] CMMotionManager startDeviceMotionUpdatesUsingReferenceFrame:%lu -> accel+mag fusion active\n", frame);
	/* diag_end_xudaz */
}

static void
hakios_dm_stop(id self, SEL _cmd)
{
	if (dm_active) {
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("stopAccelerometerUpdates"));
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("stopMagnetometerUpdates"));
		os_unfair_lock_lock(&dm_lock);
		dm_active = false;
		os_unfair_lock_unlock(&dm_lock);
	}
	if (orig_dm_stop) {
		orig_dm_stop(self, _cmd);
	}
}

static id
hakios_dm_deviceMotion(id self, SEL _cmd)
{
	if (orig_dm_deviceMotion) {
		id orig = orig_dm_deviceMotion(self, _cmd);
		if (orig != nil) {
			return orig;
		}
	}
	if (!dm_active) {
		return nil;
	}
	dm_create_singleton();
	if (dm_singleton == nil) {
		return nil;
	}

	id accData = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("accelerometerData"));
	id magData = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("magnetometerData"));

	os_unfair_lock_lock(&dm_lock);
	if (accData != nil) {
		dm_vec3 a = ((dm_vec3 (*)(id, SEL))objc_msgSend)(accData, sel_registerName("acceleration"));
		if (!dm_has_grav) {
			dm_grav = a;
			dm_has_grav = true;
		} else {
			const double alpha = 0.2;
			dm_grav.x += alpha * (a.x - dm_grav.x);
			dm_grav.y += alpha * (a.y - dm_grav.y);
			dm_grav.z += alpha * (a.z - dm_grav.z);
		}
		dm_user_acc.x = a.x - dm_grav.x;
		dm_user_acc.y = a.y - dm_grav.y;
		dm_user_acc.z = a.z - dm_grav.z;
	}
	if (magData != nil) {
		dm_vec3 m = ((dm_vec3 (*)(id, SEL))objc_msgSend)(magData, sel_registerName("magneticField"));
		double mnorm = sqrt(m.x * m.x + m.y * m.y + m.z * m.z);

		if (mnorm > 0.01 && mnorm < 500.0) {
			dm_mag_raw = m;
			dm_cal_update(m);
			dm_vec3 mc = {
				m.x - dm_bias.x,
				m.y - dm_bias.y,
				m.z - dm_bias.z,
			};
			if (!dm_has_mag) {
				dm_mag = mc;
				dm_has_mag = true;
			} else {
				const double malpha = 0.25;
				dm_mag.x += malpha * (mc.x - dm_mag.x);
				dm_mag.y += malpha * (mc.y - dm_mag.y);
				dm_mag.z += malpha * (mc.z - dm_mag.z);
			}
		}

		/* Tilt-compensated magnetic heading using gravity unit up vector u = -g/|g|. */
		double gnorm = sqrt(dm_grav.x * dm_grav.x + dm_grav.y * dm_grav.y + dm_grav.z * dm_grav.z);
		if (gnorm > 0.1) {
			double ux = -dm_grav.x / gnorm;
			double uy = -dm_grav.y / gnorm;
			double uz = -dm_grav.z / gnorm;

			/* East = M x u */
			double ex = dm_mag.y * uz - dm_mag.z * uy;
			double ey = dm_mag.z * ux - dm_mag.x * uz;
			double ez = dm_mag.x * uy - dm_mag.y * ux;
			double enorm = sqrt(ex * ex + ey * ey + ez * ez);
			if (enorm > 0.1) {
				ex /= enorm;
				ey /= enorm;
				ez /= enorm;
				/* North = u x E */
				double nx = uy * ez - uz * ey;
				double ny = uz * ex - ux * ez;
				double nz = ux * ey - uy * ex;

				/* Hysteresis between flat (+Y forward) and upright (-Z forward). */
				if (fabs(uz) < 0.25) {
					dm_upright = true;
				} else if (fabs(uz) > 0.35) {
					dm_upright = false;
				}
				double east_p = dm_upright ? -ez : ey;
				double north_p = dm_upright ? -nz : ny;

				double h = atan2(east_p, north_p) * (180.0 / M_PI);
				if (h < 0.0) {
					h += 360.0;
				}
				if (!dm_has_heading) {
					dm_heading = h;
					dm_has_heading = true;
				} else {
					double diff = h - dm_heading;
					while (diff > 180.0) diff -= 360.0;
					while (diff < -180.0) diff += 360.0;
					dm_heading += 0.25 * diff;
					if (dm_heading < 0.0) dm_heading += 360.0;
					if (dm_heading >= 360.0) dm_heading -= 360.0;
				}
			}
		}
		/* diag_start_xudaz */
		if (dm_mag_log_cnt < 3 || (dm_mag_log_cnt <= 3600 && (dm_mag_log_cnt % 30) == 0)) {
			say("[gl1508-diag] DM_MAG[%u] g=(%.2f,%.2f,%.2f) raw=(%.1f,%.1f,%.1f) cal=(%.1f,%.1f,%.1f) bias=(%.1f,%.1f,%.1f) up=%d h=%.1f\n",
			    dm_mag_log_cnt, dm_grav.x, dm_grav.y, dm_grav.z,
			    dm_mag_raw.x, dm_mag_raw.y, dm_mag_raw.z,
			    dm_mag.x, dm_mag.y, dm_mag.z,
			    dm_bias.x, dm_bias.y, dm_bias.z,
			    dm_upright ? 1 : 0, dm_heading);
		}
		dm_mag_log_cnt++;
		/* diag_end_xudaz */
	}
	dm_timestamp = dm_now_sec();
	os_unfair_lock_unlock(&dm_lock);
	return dm_singleton;
}

static void
try_hook_device_motion(void)
{
	if (dm_hooked) {
		return;
	}
	Class cls = objc_getClass("CMMotionManager");
	if (cls == NULL) {
		return;
	}
	orig_dm_isAvailable = (BOOL (*)(id, SEL))fr_hook(cls, "isDeviceMotionAvailable", (IMP)hakios_dm_isAvailable);
	orig_dm_isActive = (BOOL (*)(id, SEL))fr_hook(cls, "isDeviceMotionActive", (IMP)hakios_dm_isActive);
	orig_dm_start = (void (*)(id, SEL))fr_hook(cls, "startDeviceMotionUpdates", (IMP)hakios_dm_start);
	orig_dm_startRef = (void (*)(id, SEL, unsigned long))fr_hook(cls, "startDeviceMotionUpdatesUsingReferenceFrame:",
	    (IMP)hakios_dm_startRef);
	orig_dm_stop = (void (*)(id, SEL))fr_hook(cls, "stopDeviceMotionUpdates", (IMP)hakios_dm_stop);
	orig_dm_deviceMotion = (id (*)(id, SEL))fr_hook(cls, "deviceMotion", (IMP)hakios_dm_deviceMotion);
	dm_hooked = true;
}

static void
image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	if (!hooked) {
		try_hook();
	}
	if (!wk_should_hooked) {
		try_hook_wk_should_load();
	}
	if (!dm_hooked) {
		try_hook_device_motion();
	}
	gl_lazy_hooks();
}

__attribute__((constructor))
static void
hakios_cui_init(void)
{
	size_t length = 0;

	metal_log_to_console();
	crash_diag_init();
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	try_hook();
	try_hook_wk_should_load();
	try_hook_device_motion();
	_dyld_register_func_for_add_image(image_added);
	app_opengl_es();
}
