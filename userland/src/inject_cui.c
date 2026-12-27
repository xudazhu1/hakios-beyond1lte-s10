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
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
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

/* (dyld's interposing: this library is inserted, DYLD_INSERT_LIBRARIES) */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposed[] = {
	{ (const void *)cv_cache_create, (const void *)CVOpenGLESTextureCacheCreate },
	{ (const void *)gl_bundle_with_identifier, (const void *)CFBundleGetBundleWithIdentifier },
	{ (const void *)gl_bundle_function, (const void *)CFBundleGetFunctionPointerForName },
};

static IMP
fr_hook(Class cls, const char *name, IMP imp)
{
	Method m = class_getInstanceMethod(cls, sel_registerName(name));

	return m != NULL ? method_setImplementation(m, imp) : NULL;
}

static void
image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	if (!hooked) {
		try_hook();
	}
	gl_lazy_hooks();
}

/*
 * gl1207 diagnostic: the Metal driver (userland/src/hakiosmetal_air.m) logs through stdout, which a
 * third-party application's launchd job does not connect to the console. Give Bilibili's process the
 * console on fd 1 so the driver's refusals and failures reach the serial log. HAKIOS_METAL_LOG=0
 * leaves stdout as it was.
 */
static void
metal_log_to_console(void)
{
	const char *setting;
	int console;

	if (getprogname() == NULL || strcmp(getprogname(), "bili-universal") != 0) {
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
		say("stdout to /dev/console for the Metal driver's log\n");
	}
	close(console);
}

__attribute__((constructor))
static void
hakios_cui_init(void)
{
	size_t length = 0;

	metal_log_to_console();
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	try_hook();
	_dyld_register_func_for_add_image(image_added);
	app_opengl_es();
}
