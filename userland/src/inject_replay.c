/*
 * libhakios.replay.dylib: compatibility hooks for replayd and assetsd.
 *
 * 1. assetsd: replayd holds kTCCServicePhotos (ReadWrite) without kTCCServicePhotosAdd (AddOnly).
 *    When replayd asks PLPrivacy for AddOnly (scope=1) and it fails, fall back to ReadWrite (2)
 *    without affecting other clients such as MobileSafari that only hold kTCCServicePhotosAdd.
 * 2. replayd: map Photos AddOnly (1) -> ReadWrite (2), and temporarily register VCPHEVC software
 *    encoder + retarget AVAssetWriterInput avc1 -> hvc1 until Exynos MFC hardware avc1 encoder is
 *    wired up.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void _dyld_register_func_for_add_image(void (*func)(const struct mach_header *mh, intptr_t vmaddr_slide));

static bool is_assetsd_proc;

static const char *
id_to_utf8(id obj, char *buf, size_t room)
{
	id desc;
	const char *s;

	if (obj == nil || room == 0) {
		return "(nil)";
	}
	desc = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("description"));
	if (desc == nil) {
		return "(nil-desc)";
	}
	s = ((const char *(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String"));
	if (s == NULL) {
		return "(no-utf8)";
	}
	snprintf(buf, room, "%s", s);
	return buf;
}

static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ?
	    (int (*)(uint32_t, CFDictionaryRef, void *))dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ?
	    (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	CFDictionaryRef info;
	const void *keys[3], *values[3];

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		return;
	}
	keys[0] = *id_key;
	keys[1] = *name_key;
	keys[2] = *hardware_key;
	values[0] = CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp");
	values[1] = CFSTR("HEVC (VCPHEVC, software)");
	values[2] = kCFBooleanFalse;
	info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) {
		return;
	}
	(void)register_encoder('hvc1', info, create);
	CFRelease(info);
}

static void
hevc_fix_tree(CFMutableDictionaryRef dict, int depth)
{
	CFIndex n = CFDictionaryGetCount(dict);
	CFIndex i;
	const void **keys, **vals;

	keys = malloc((size_t)(n > 0 ? n : 1) * sizeof(*keys));
	vals = malloc((size_t)(n > 0 ? n : 1) * sizeof(*vals));
	if (keys == NULL || vals == NULL) {
		free(keys);
		free(vals);
		return;
	}
	CFDictionaryGetKeysAndValues(dict, keys, vals);
	for (i = 0; i < n; i++) {
		char kb[64];
		CFTypeRef v = vals[i];

		kb[0] = '\0';
		if (CFGetTypeID(keys[i]) == CFStringGetTypeID()) {
			(void)CFStringGetCString((CFStringRef)keys[i], kb, sizeof(kb), kCFStringEncodingUTF8);
		}
		if (strcmp(kb, "AVVideoProfileLevelKey") == 0 || strcmp(kb, "ProfileLevel") == 0) {
			CFDictionarySetValue(dict, keys[i], CFSTR("HEVC_Main_AutoLevel"));
			continue;
		}
		if (strcmp(kb, "AVVideoH264EntropyMode") == 0 || strcmp(kb, "AVVideoH264EntropyModeKey") == 0 ||
		    strcmp(kb, "H264EntropyMode") == 0 || strcmp(kb, "AVVideoEncoderSpecificationKey") == 0 ||
		    strcmp(kb, "EncoderSpecification") == 0) {
			CFDictionaryRemoveValue(dict, keys[i]);
			continue;
		}
		if (depth < 3 && v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
			CFMutableDictionaryRef sub = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0,
			    (CFDictionaryRef)v);

			if (sub != NULL) {
				hevc_fix_tree(sub, depth + 1);
				CFDictionarySetValue(dict, keys[i], sub);
				CFRelease(sub);
			}
		}
	}
	free(keys);
	free(vals);
}

static CFDictionaryRef
hevc_settings_from_avc(CFDictionaryRef in)
{
	CFTypeRef codec;
	CFMutableDictionaryRef out;

	if (in == NULL || CFGetTypeID(in) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	codec = CFDictionaryGetValue(in, CFSTR("AVVideoCodecKey"));
	if (codec == NULL || CFGetTypeID(codec) != CFStringGetTypeID() || !CFEqual(codec, CFSTR("avc1"))) {
		return NULL;
	}
	out = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, in);
	if (out == NULL) {
		return NULL;
	}
	CFDictionarySetValue(out, CFSTR("AVVideoCodecKey"), CFSTR("hvc1"));
	hevc_fix_tree(out, 0);
	return out;
}

static IMP old_avawi_init, old_avawi_init_hint, old_avawi_init_attr, old_avawi_class, old_avawi_class_attr;

static id
hook_avawi_init(id self, SEL cmd, id mediaType, id outputSettings)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out = old_avawi_init != NULL ? ((id (*)(id, SEL, id, id))(uintptr_t)old_avawi_init)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings) : nil;

	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
hook_avawi_init_hint(id self, SEL cmd, id mediaType, id outputSettings, const void *sourceFormatHint)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out = old_avawi_init_hint != NULL ?
	    ((id (*)(id, SEL, id, id, const void *))(uintptr_t)old_avawi_init_hint)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings, sourceFormatHint) : nil;

	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
hook_avawi_init_attr(id self, SEL cmd, id mediaType, id outputSettings, id attributes)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out = old_avawi_init_attr != NULL ? ((id (*)(id, SEL, id, id, id))(uintptr_t)old_avawi_init_attr)(self, cmd,
	    mediaType, fixed != NULL ? (id)fixed : outputSettings, attributes) : nil;

	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
hook_avawi_class(id self, SEL cmd, id mediaType, id outputSettings)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out = old_avawi_class != NULL ? ((id (*)(id, SEL, id, id))(uintptr_t)old_avawi_class)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings) : nil;

	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
hook_avawi_class_attr(id self, SEL cmd, id mediaType, id outputSettings, id attributes)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out = old_avawi_class_attr != NULL ? ((id (*)(id, SEL, id, id, id))(uintptr_t)old_avawi_class_attr)(self,
	    cmd, mediaType, fixed != NULL ? (id)fixed : outputSettings, attributes) : nil;

	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static bool avf_hooks_installed;
static pthread_mutex_t avf_hooks_lock = PTHREAD_MUTEX_INITIALIZER;

static void
install_avf_hooks(void)
{
	Class cls;
	Method m;

	if (__atomic_load_n(&avf_hooks_installed, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&avf_hooks_lock);
	if (__atomic_load_n(&avf_hooks_installed, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&avf_hooks_lock);
		return;
	}
	cls = objc_getClass("AVAssetWriterInput");
	if (cls == NULL) {
		pthread_mutex_unlock(&avf_hooks_lock);
		return;
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:"));
	if (m != NULL) {
		old_avawi_init = method_setImplementation(m, (IMP)hook_avawi_init);
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:sourceFormatHint:"));
	if (m != NULL) {
		old_avawi_init_hint = method_setImplementation(m, (IMP)hook_avawi_init_hint);
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:sourcePixelBufferAttributes:"));
	if (m != NULL) {
		old_avawi_init_attr = method_setImplementation(m, (IMP)hook_avawi_init_attr);
	}
	m = class_getClassMethod(cls, sel_registerName("assetWriterInputWithMediaType:outputSettings:"));
	if (m != NULL) {
		old_avawi_class = method_setImplementation(m, (IMP)hook_avawi_class);
	}
	m = class_getClassMethod(cls,
	    sel_registerName("assetWriterInputWithMediaType:outputSettings:sourcePixelBufferAttributes:"));
	if (m != NULL) {
		old_avawi_class_attr = method_setImplementation(m, (IMP)hook_avawi_class_attr);
	}
	__atomic_store_n(&avf_hooks_installed, true, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&avf_hooks_lock);
}

static IMP old_ph_auth_status_level, old_ph_req_auth_level;
static IMP old_pl_access_scope, old_pl_access_scope_audit, old_pl_check_scope, old_pl_check_scope_handler;

static long
hook_ph_auth_status_level(id self, SEL cmd, long level)
{
	long mapped = (level == 1) ? 2 : level;

	return old_ph_auth_status_level != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_ph_auth_status_level)(self, cmd, mapped) : 3;
}

static void
hook_ph_req_auth_level(id self, SEL cmd, long level, id handler)
{
	long mapped = (level == 1) ? 2 : level;

	if (old_ph_req_auth_level != NULL) {
		((void (*)(id, SEL, long, id))(uintptr_t)old_ph_req_auth_level)(self, cmd, mapped, handler);
	}
}

static long
hook_pl_access_scope(id self, SEL cmd, long scope)
{
	long mapped = (scope == 1) ? 2 : scope;

	return old_pl_access_scope != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_pl_access_scope)(self, cmd, mapped) : 0;
}

static long
hook_pl_access_scope_audit(id self, SEL cmd, long scope, audit_token_t token, id clientAuth)
{
	long r = old_pl_access_scope_audit != NULL ?
	    ((long (*)(id, SEL, long, audit_token_t, id))(uintptr_t)old_pl_access_scope_audit)(
	        self, cmd, scope, token, clientAuth) : 0;

	if (scope == 1 && r != 0 && old_pl_access_scope_audit != NULL) {
		char abuf[160];
		const char *auth_s = id_to_utf8(clientAuth, abuf, sizeof(abuf));

		if (auth_s != NULL && strstr(auth_s, "replayd") != NULL) {
			r = ((long (*)(id, SEL, long, audit_token_t, id))(uintptr_t)old_pl_access_scope_audit)(
			    self, cmd, 2, token, clientAuth);
		}
	}
	return r;
}

static long
hook_pl_check_scope(id self, SEL cmd, long scope)
{
	long mapped = (scope == 1) ? 2 : scope;

	return old_pl_check_scope != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_pl_check_scope)(self, cmd, mapped) : 0;
}

static void
hook_pl_check_scope_handler(id self, SEL cmd, long scope, id handler)
{
	long mapped = (scope == 1) ? 2 : scope;

	if (old_pl_check_scope_handler != NULL) {
		((void (*)(id, SEL, long, id))(uintptr_t)old_pl_check_scope_handler)(self, cmd, mapped, handler);
	}
}

static bool ph_hooks_installed, pl_hooks_installed;
static pthread_mutex_t photos_hooks_lock = PTHREAD_MUTEX_INITIALIZER;

static void
install_photos_hooks(void)
{
	Class cls;
	Method m;
	const char *types;

	if (__atomic_load_n(&ph_hooks_installed, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&pl_hooks_installed, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&photos_hooks_lock);
	if (!__atomic_load_n(&ph_hooks_installed, __ATOMIC_RELAXED)) {
		cls = objc_getClass("PHPhotoLibrary");
		if (cls != NULL) {
			m = class_getClassMethod(cls, sel_registerName("authorizationStatusForAccessLevel:"));
			if (m != NULL) {
				old_ph_auth_status_level = method_setImplementation(m, (IMP)hook_ph_auth_status_level);
			}
			m = class_getClassMethod(cls, sel_registerName("requestAuthorizationForAccessLevel:handler:"));
			if (m != NULL) {
				old_ph_req_auth_level = method_setImplementation(m, (IMP)hook_ph_req_auth_level);
			}
			__atomic_store_n(&ph_hooks_installed, true, __ATOMIC_RELEASE);
		}
	}
	if (!__atomic_load_n(&pl_hooks_installed, __ATOMIC_RELAXED)) {
		cls = objc_getClass("PLPrivacy");
		if (cls != NULL) {
			if (!is_assetsd_proc) {
				m = class_getInstanceMethod(cls, sel_registerName("photosAccessAllowedWithScope:"));
				if (m != NULL) {
					old_pl_access_scope = method_setImplementation(m, (IMP)hook_pl_access_scope);
				}
				m = class_getInstanceMethod(cls, sel_registerName("checkPhotosAccessAllowedWithScope:"));
				if (m != NULL) {
					old_pl_check_scope = method_setImplementation(m, (IMP)hook_pl_check_scope);
				}
				m = class_getInstanceMethod(cls, sel_registerName("checkPhotosAccessAllowedWithScope:handler:"));
				if (m != NULL) {
					old_pl_check_scope_handler = method_setImplementation(m, (IMP)hook_pl_check_scope_handler);
				}
			}
			m = class_getInstanceMethod(cls,
			    sel_registerName("photosAccessAllowedWithScope:auditToken:clientAuthorization:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				if (types != NULL && strstr(types, "[8I]") != NULL) {
					old_pl_access_scope_audit = method_setImplementation(m,
					    (IMP)hook_pl_access_scope_audit);
				}
			}
			__atomic_store_n(&pl_hooks_installed, true, __ATOMIC_RELEASE);
		}
	}
	pthread_mutex_unlock(&photos_hooks_lock);
}

static void
image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	if (!is_assetsd_proc) {
		install_avf_hooks();
	}
	install_photos_hooks();
}

__attribute__((constructor)) static void
hakios_replay_init(void)
{
	const char *name = getprogname();

	if (name != NULL && strcmp(name, "assetsd") == 0) {
		is_assetsd_proc = true;
		__atomic_store_n(&ph_hooks_installed, true, __ATOMIC_RELEASE);
		install_photos_hooks();
		_dyld_register_func_for_add_image(image_added);
		return;
	}
	register_hevc_encoder();
	install_avf_hooks();
	install_photos_hooks();
	_dyld_register_func_for_add_image(image_added);
}
