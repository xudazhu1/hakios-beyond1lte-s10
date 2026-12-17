/*
 * libhi.dylib: AppSync-style signature validation bypass for HakiOS installd.
 * Injected into installd via /redwood/etc/inject.conf.
 *
 * In iOS 16.5, MobileInstallation.framework and libmis.dylib both live in the dyld shared cache,
 * so __DATA,__interpose does not intercept intra-cache calls. Swizzling
 * +[MICodeSigningVerifier _validateSignatureAndCopyInfoForURL:withOptions:error:] via the ObjC
 * runtime cleanly intercepts all signature checks in installd.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdint.h>

extern const CFStringRef kMISValidationInfoSigningID;
extern const CFStringRef kMISValidationInfoTeamID;
extern const CFStringRef kMISValidationInfoSignerType;
extern const CFStringRef kMISValidationInfoEntitlements;
extern const CFStringRef kMISValidationInfoValidatedByProfile;
extern const CFStringRef kMISValidationInfoValidatedByLocalProfile;
extern const CFStringRef kMISValidationInfoValidatedByUniversalProfile;
extern const CFStringRef kMISValidationInfoCdHash;
extern const CFStringRef kMISValidationInfoCDVersion;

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

__attribute__((constructor)) static void
hakios_installd_init(void)
{
	Class cls = objc_getClass("MICodeSigningVerifier");
	if (cls == Nil) {
		return;
	}
	SEL sel = @selector(_validateSignatureAndCopyInfoForURL:withOptions:error:);
	Method m = class_getClassMethod(cls, sel);
	if (m != NULL) {
		orig_validate = (validate_imp_t)method_setImplementation(m, (IMP)hakios_validate_sig);
	}
	Method mAdhoc = class_getInstanceMethod(cls, @selector(allowAdhocSigning));
	if (mAdhoc != NULL) {
		method_setImplementation(mAdhoc, (IMP)hakios_allow_adhoc);
	}
}
