/*
 * libhakios.call.dylib (gl959): inside callservicesd, let the stock Phone app act as a
 * public CallKit provider.  MobilePhone.app's own Info.plist only declares the audio background
 * mode, and the LaunchServices record of the pristine bundle therefore has no "voip" mode.  The
 * in-process NSBundle swizzle in MobilePhone (inject_phone.m) passes CallKit's client-side check,
 * but callservicesd still resets the provider as soon as it connects because its own
 * LSApplicationRecord check (csd_hasVoIPBackgroundMode) says no.  This library patches that
 * getter (and CSDVoIPApplication's hasVoIPBackgroundMode) for com.apple.mobilephone only.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface LSApplicationRecord : NSObject
- (NSString *)bundleIdentifier;
@end

@interface CSDVoIPApplication : NSObject
- (NSString *)bundleIdentifier;
@end

static void
call_diag(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl959-diag] callservicesd: ");
	if (n > 0 && n < (int)sizeof(line)) {
		va_start(ap, format);
		vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
		va_end(ap);
	}
	n = (int)strlen(line);
	if (n > 0 && line[n - 1] != '\n' && n + 1 < (int)sizeof(line)) {
		line[n++] = '\n';
		line[n] = 0;
	}
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

static BOOL
is_phone_bundle(id object)
{
	if (![object respondsToSelector:@selector(bundleIdentifier)]) {
		return NO;
	}
	id identifier = [object bundleIdentifier];
	return [identifier isKindOfClass:NSString.class] &&
	    [identifier isEqualToString:@"com.apple.mobilephone"];
}

static BOOL (*original_ls_has_voip)(id, SEL);
static BOOL (*original_app_has_voip)(id, SEL);

static BOOL
hook_ls_has_voip(id self, SEL command)
{
	BOOL original = original_ls_has_voip(self, command);
	if (is_phone_bundle(self)) {
		static BOOL reported;
		if (!original && !reported) {
			reported = YES;
			call_diag("forcing csd_hasVoIPBackgroundMode=1 for com.apple.mobilephone (was 0)");
		}
		return YES;
	}
	return original;
}

static BOOL
hook_app_has_voip(id self, SEL command)
{
	BOOL original = original_app_has_voip(self, command);
	if (is_phone_bundle(self)) {
		static BOOL reported;
		if (!original && !reported) {
			reported = YES;
			call_diag("forcing hasVoIPBackgroundMode=1 for com.apple.mobilephone (was 0)");
		}
		return YES;
	}
	return original;
}

static void
hook_voip_getter(const char *class_name, const char *selector_name, IMP replacement, void **original_out)
{
	Class cls = (Class)objc_getClass(class_name);
	SEL selector = sel_registerName(selector_name);
	Method method = cls != Nil ? class_getInstanceMethod(cls, selector) : NULL;

	if (method == NULL) {
		call_diag("%s -%s not found", class_name, selector_name);
		return;
	}
	*original_out = (void *)method_getImplementation(method);
	method_setImplementation(method, replacement);
	call_diag("%s -%s hooked", class_name, selector_name);
}

__attribute__((constructor)) static void
install_callservicesd_voip_override(void)
{
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "callservicesd") != 0) {
		return;
	}
	hook_voip_getter("LSApplicationRecord", "csd_hasVoIPBackgroundMode",
	    (IMP)hook_ls_has_voip, (void **)&original_ls_has_voip);
	hook_voip_getter("CSDVoIPApplication", "hasVoIPBackgroundMode",
	    (IMP)hook_app_has_voip, (void **)&original_app_has_voip);
}
