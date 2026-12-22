/*
 * libhi.dylib: AppSync-style signature validation bypass for HakiOS installd,
 * plus the App Store thinning device-list bypass (gl1006).
 * Injected into installd via /redwood/etc/inject.conf.
 *
 * In iOS 16.5, MobileInstallation.framework and libmis.dylib both live in the dyld shared cache,
 * so __DATA,__interpose does not intercept intra-cache calls. Swizzling
 * +[MICodeSigningVerifier _validateSignatureAndCopyInfoForURL:withOptions:error:] via the ObjC
 * runtime cleanly intercepts all signature checks in installd.
 *
 * A thinned App Store IPA carries UISupportedDevices for the models it was thinned for; when the
 * fake device model (iPhone10,3) is not in that list, installd's
 * -[MIBundle thinningMatchesCurrentDeviceWithError:] fails the install with
 * DeviceNotSupportedByThinning. Treat the current device as supported as well.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

extern const CFStringRef kMISValidationInfoSigningID;
extern const CFStringRef kMISValidationInfoTeamID;
extern const CFStringRef kMISValidationInfoSignerType;
extern const CFStringRef kMISValidationInfoEntitlements;
extern const CFStringRef kMISValidationInfoValidatedByProfile;
extern const CFStringRef kMISValidationInfoValidatedByLocalProfile;
extern const CFStringRef kMISValidationInfoValidatedByUniversalProfile;
extern const CFStringRef kMISValidationInfoCdHash;
extern const CFStringRef kMISValidationInfoCDVersion;

/* temporary gl1006 diagnostics (bounded, removed in the finalized build) */
static void
hi_diag(const char *format, ...)
{
	static int lines;
	char line[512];
	va_list ap;
	int n, fd;

	if (__sync_fetch_and_add(&lines, 1) >= 48) {
		return;
	}
	n = snprintf(line, sizeof(line), "[gl1006-diag] libhi: ");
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
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		close(fd);
	}
}

typedef NSDictionary *(*validate_imp_t)(id, SEL, NSURL *, NSDictionary *, NSError **);
static validate_imp_t orig_validate = NULL;

static NSString *
bundle_id_for_url(NSURL *url)
{
	if (url == nil) {
		return @"com.hakios.app";
	}
	NSString *p = url.path;
	if (p == nil) {
		return @"com.hakios.app";
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[p stringByAppendingPathComponent:@"Info.plist"]];
	if (info == nil) {
		info = [NSDictionary dictionaryWithContentsOfFile:[[p stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"Info.plist"]];
	}
	NSString *bid = info[@"CFBundleIdentifier"];
	return (bid != nil && bid.length > 0) ? bid : @"com.hakios.app";
}

static NSDictionary *
hakios_validate_sig(id self, SEL _cmd, NSURL *url, NSDictionary *options, NSError **error)
{
	NSError *localErr = nil;
	NSDictionary *res = orig_validate ? orig_validate(self, _cmd, url, options, &localErr) : nil;
	if (res != nil) {
		return res;
	}
	if (error != NULL) {
		*error = nil;
	}
	uint8_t zeroHash[20] = { 0 };
	NSString *bid = bundle_id_for_url(url);
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	if (kMISValidationInfoSigningID != NULL) {
		d[(__bridge NSString *)kMISValidationInfoSigningID] = bid;
	}
	if (kMISValidationInfoTeamID != NULL) {
		d[(__bridge NSString *)kMISValidationInfoTeamID] = @"0000000000";
	}
	if (kMISValidationInfoSignerType != NULL) {
		d[(__bridge NSString *)kMISValidationInfoSignerType] = @2; /* AppStore/valid without profile */
	}
	if (kMISValidationInfoEntitlements != NULL) {
		d[(__bridge NSString *)kMISValidationInfoEntitlements] = @{
			@"application-identifier": [NSString stringWithFormat:@"0000000000.%@", bid],
			@"com.apple.developer.team-identifier": @"0000000000",
		};
	}
	if (kMISValidationInfoValidatedByProfile != NULL) {
		d[(__bridge NSString *)kMISValidationInfoValidatedByProfile] = @NO;
	}
	if (kMISValidationInfoValidatedByLocalProfile != NULL) {
		d[(__bridge NSString *)kMISValidationInfoValidatedByLocalProfile] = @NO;
	}
	if (kMISValidationInfoValidatedByUniversalProfile != NULL) {
		d[(__bridge NSString *)kMISValidationInfoValidatedByUniversalProfile] = @NO;
	}
	if (kMISValidationInfoCdHash != NULL) {
		d[(__bridge NSString *)kMISValidationInfoCdHash] = [NSData dataWithBytes:zeroHash length:sizeof(zeroHash)];
	}
	if (kMISValidationInfoCDVersion != NULL) {
		d[(__bridge NSString *)kMISValidationInfoCDVersion] = @0x20400;
	}
	return d;
}

static BOOL
hakios_allow_adhoc(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

/* ---- gl1006: ignore the thinned IPA's UISupportedDevices model list ---- */

typedef NSArray *(*supported_imp_t)(id, SEL);
static supported_imp_t orig_supported_devices = NULL;

static NSString *
current_device_model(void)
{
	struct utsname u;

	if (uname(&u) == 0 && u.machine[0] != '\0') {
		return [NSString stringWithUTF8String:u.machine];
	}
	return @"iPhone10,3";
}

static BOOL
hakios_thinning_ok(id self, SEL _cmd, NSError **error)
{
	(void)self;
	(void)_cmd;
	if (error != NULL) {
		*error = nil;
	}
	hi_diag("thinningMatchesCurrentDeviceWithError bypassed\n");
	return YES;
}

static BOOL
hakios_skip_thinning_ok(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return YES;
}

static NSArray *
hakios_supported_devices(id self, SEL _cmd)
{
	NSArray *orig = orig_supported_devices ? orig_supported_devices(self, _cmd) : nil;
	NSArray *base = [orig isKindOfClass:[NSArray class]] ? orig : nil;
	NSMutableArray *devices = base != nil ? [base mutableCopy] : [NSMutableArray array];
	NSString *device = current_device_model();

	if (device != nil && ![devices containsObject:device]) {
		[devices addObject:device];
		hi_diag("supportedDevices: added %s (was %lu)\n",
		    device.UTF8String, (unsigned long)base.count);
	}
	return devices;
}

static void
hook_thinning_methods(void)
{
	Class bundle = objc_getClass("MIBundle");

	if (bundle == Nil) {
		hi_diag("MIBundle not loaded yet; trying InstalledContentLibrary\n");
		(void)dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_NOW);
		bundle = objc_getClass("MIBundle");
	}
	if (bundle == Nil) {
		hi_diag("MIBundle not found; trying MIExecutableBundle\n");
		bundle = objc_getClass("MIExecutableBundle");
	}
	if (bundle == Nil) {
		hi_diag("no MIBundle/MIExecutableBundle class\n");
		return;
	}

	Method thinning = class_getInstanceMethod(bundle, sel_registerName("thinningMatchesCurrentDeviceWithError:"));
	if (thinning != NULL) {
		IMP old = method_setImplementation(thinning, (IMP)hakios_thinning_ok);
		hi_diag("hooked -[%s thinningMatchesCurrentDeviceWithError:] old=%p\n",
		    class_getName(bundle), (void *)old);
	} else {
		hi_diag("-[%s thinningMatchesCurrentDeviceWithError:] not found\n", class_getName(bundle));
	}

	Method supported = class_getInstanceMethod(bundle, sel_registerName("supportedDevices"));
	if (supported != NULL) {
		orig_supported_devices = (supported_imp_t)method_setImplementation(supported, (IMP)hakios_supported_devices);
		hi_diag("hooked -[%s supportedDevices] old=%p\n",
		    class_getName(bundle), (void *)orig_supported_devices);
	} else {
		hi_diag("-[%s supportedDevices] not found\n", class_getName(bundle));
	}

	Class cfg = objc_getClass("MIDaemonConfiguration");
	if (cfg != Nil) {
		Method skip = class_getInstanceMethod(cfg, sel_registerName("skipThinningCheck"));
		if (skip != NULL) {
			(void)method_setImplementation(skip, (IMP)hakios_skip_thinning_ok);
			hi_diag("hooked -[MIDaemonConfiguration skipThinningCheck]\n");
		} else {
			hi_diag("-[MIDaemonConfiguration skipThinningCheck] not found\n");
		}
	}
}

__attribute__((constructor)) static void
hakios_installd_init(void)
{
	Class cls = objc_getClass("MICodeSigningVerifier");
	if (cls != Nil) {
		SEL sel = @selector(_validateSignatureAndCopyInfoForURL:withOptions:error:);
		Method m = class_getClassMethod(cls, sel);
		if (m != NULL) {
			orig_validate = (validate_imp_t)method_setImplementation(m, (IMP)hakios_validate_sig);
		}
		Method mAdhoc = class_getInstanceMethod(cls, @selector(allowAdhocSigning));
		if (mAdhoc != NULL) {
			method_setImplementation(mAdhoc, (IMP)hakios_allow_adhoc);
		}
	} else {
		hi_diag("MICodeSigningVerifier not found\n");
	}
	hook_thinning_methods();
}
