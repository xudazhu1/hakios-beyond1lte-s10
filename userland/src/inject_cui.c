/*
 * libhc.dylib: injected into third-party apps (@app) so CoreUI falls back from
 * sRGB (displayGamut=0) to Display P3 (displayGamut=1) when an asset catalog only
 * ships P3 renditions, while keeping the display device tree in sRGB so Safari
 * and WebKit do not switch to 10-bit surfaces.
 * Address verified on iOS 16.5 (20F66) dyld_shared_cache_arm64.
 */
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <stdint.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL
#define CUI_RESOLVED_KEY_IMP 0x19ee465f0UL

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
	try_hook();
	if (!hooked) {
		_dyld_register_func_for_add_image(image_added);
	}
}
