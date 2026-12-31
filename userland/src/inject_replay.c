/*
 * libhakios.replay.dylib: compatibility hooks for replayd and assetsd.
 *
 * 1. assetsd: replayd holds kTCCServicePhotos (ReadWrite) without kTCCServicePhotosAdd (AddOnly).
 *    When replayd asks PLPrivacy for AddOnly (scope=1) and it fails, fall back to ReadWrite (2)
 *    without affecting other clients such as MobileSafari that only hold kTCCServicePhotosAdd.
 * 2. replayd: map Photos AddOnly (1) -> ReadWrite (2), and register Exynos MFC hardware 'avc1'
 *    encoder into VideoToolbox so screen recording encodes natively in H.264 hardware.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void _dyld_register_func_for_add_image(void (*func)(const struct mach_header *mh, intptr_t vmaddr_slide));
extern void hakios_mfc_encoder_register(void);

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
	hakios_mfc_encoder_register();
	install_photos_hooks();
	_dyld_register_func_for_add_image(image_added);
}
