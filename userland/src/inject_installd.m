/*
 * libhakios.installd.dylib: AppSync-style signature validation bypass for HakiOS installd.
 * Injected into installd (and MobileInstallationHelperService) via /redwood/etc/inject.conf.
 * HakiOS XNU already accepts unsigned / ad-hoc binaries in AMFI; this lets installd accept
 * unsigned or expired-profile decrypted IPAs (e.g. open-source / decrypted apps installed via i4Tools).
 */
#import <Foundation/Foundation.h>
#include <stdint.h>

extern int MISValidateSignature(CFStringRef path, CFDictionaryRef opts);
extern int MISValidateSignatureAndCopyInfo(CFStringRef path, CFDictionaryRef opts, CFDictionaryRef *info);
extern int MISValidateSignatureAndCopyInfoWithProgress(CFStringRef path, CFDictionaryRef opts,
    CFDictionaryRef *info, void *progress);
extern int MISProfileValidateSignature(void *profile);
extern int MISProvisioningProfileValidateSignature(void *profile);
extern int MISValidateUPP(CFStringRef path, CFDictionaryRef opts);

static void
fill_fake_mis_info(CFDictionaryRef *info)
{
	if (info == NULL || *info != NULL) {
		return;
	}
	NSDictionary *d = @{
		@"ValidatedByProfile": @YES,
		@"ProfileValidated": @YES,
		@"SignerIdentity": @"Apple iPhone OS Application Signing",
		@"Entitlements": @{},
	};
	*info = (__bridge_retained CFDictionaryRef)d;
}

static int
my_MISValidateSignature(CFStringRef path, CFDictionaryRef opts)
{
	(void)path;
	(void)opts;
	return 0;
}

static int
my_MISValidateSignatureAndCopyInfo(CFStringRef path, CFDictionaryRef opts, CFDictionaryRef *info)
{
	int r = MISValidateSignatureAndCopyInfo(path, opts, info);
	if (r != 0) {
		fill_fake_mis_info(info);
		return 0;
	}
	return 0;
}

static int
my_MISValidateSignatureAndCopyInfoWithProgress(CFStringRef path, CFDictionaryRef opts,
    CFDictionaryRef *info, void *progress)
{
	int r = MISValidateSignatureAndCopyInfoWithProgress(path, opts, info, progress);
	if (r != 0) {
		fill_fake_mis_info(info);
		return 0;
	}
	return 0;
}

static int
my_MISProfileValidateSignature(void *profile)
{
	(void)profile;
	return 0;
}

static int
my_MISProvisioningProfileValidateSignature(void *profile)
{
	(void)profile;
	return 0;
}

static int
my_MISValidateUPP(CFStringRef path, CFDictionaryRef opts)
{
	(void)path;
	(void)opts;
	return 0;
}

__attribute__((used)) static const struct { const void *replacement, *replacee; } interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_MISValidateSignature, (const void *)MISValidateSignature },
	{ (const void *)my_MISValidateSignatureAndCopyInfo, (const void *)MISValidateSignatureAndCopyInfo },
	{ (const void *)my_MISValidateSignatureAndCopyInfoWithProgress, (const void *)MISValidateSignatureAndCopyInfoWithProgress },
	{ (const void *)my_MISProfileValidateSignature, (const void *)MISProfileValidateSignature },
	{ (const void *)my_MISProvisioningProfileValidateSignature, (const void *)MISProvisioningProfileValidateSignature },
	{ (const void *)my_MISValidateUPP, (const void *)MISValidateUPP },
};
