/*
 * hakios-usbmuxd: Apple USBMux bridge + Lockdown (port 62078, TLS 1.2) + AFC/AFC2/Services.
 * Enables iTunes / 3uTools / i4Tools (爱思助手) / libimobiledevice photo & data transfer over USB.
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <Security/SecureTransport.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "usbmux_proto.h"

extern SecIdentityRef SecIdentityCreate(CFAllocatorRef allocator, SecCertificateRef certificate, SecKeyRef privateKey);

#define DEVICE_UDID       @"00008020001A2B3C4D5E6F7A8B9C0D1E2F3A4B5C"
#define DEVICE_SERIAL     @"F2LVN123JCLJ"
#define STORE_DIR         @"/private/var/root/hakios-usbmux"
#define KEY_PATH          @"/private/var/root/hakios-usbmux/device_key.der"
#define LOCKDOWN_PORT     62078

static SecKeyRef g_priv_key = NULL;
static NSData *g_pub_pem = NULL;

static int
sysctl_int(const char *name, int fallback)
{
	int v = fallback;
	size_t sz = sizeof(v);
	if (sysctlbyname(name, &v, &sz, NULL, 0) != 0) {
		return fallback;
	}
	return v;
}

static NSData *
pem_to_der(NSData *pemData)
{
	if (pemData == nil) {
		return nil;
	}
	NSString *s = [[NSString alloc] initWithData:pemData encoding:NSASCIIStringEncoding];
	if (s == nil) {
		return pemData;
	}
	NSMutableString *b64 = [NSMutableString string];
	for (NSString *line in [s componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
		NSString *t = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
		if (t.length == 0 || [t hasPrefix:@"-----"]) {
			continue;
		}
		[b64 appendString:t];
	}
	return [[NSData alloc] initWithBase64EncodedString:b64 options:NSDataBase64DecodingIgnoreUnknownCharacters];
}

static NSData *
der_pubkey_to_pem(NSData *der)
{
	NSString *b64 = [der base64EncodedStringWithOptions:NSDataBase64Encoding64CharacterLineLength | NSDataBase64EncodingEndLineWithLineFeed];
	NSString *pem = [NSString stringWithFormat:@"-----BEGIN RSA PUBLIC KEY-----\n%@\n-----END RSA PUBLIC KEY-----\n", b64];
	return [pem dataUsingEncoding:NSASCIIStringEncoding];
}

static void
init_device_keys(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	[fm removeItemAtPath:STORE_DIR error:nil];
	[fm createDirectoryAtPath:STORE_DIR withIntermediateDirectories:YES attributes:nil error:nil];

	/* Always use SecKeyCreateRandomKey: SecKeyCreateWithData keys fail SecureTransport SSLHandshake with -50 on iOS 16.5 */
	NSDictionary *params = @{
		(__bridge id)kSecAttrKeyType: (__bridge id)kSecAttrKeyTypeRSA,
		(__bridge id)kSecAttrKeySizeInBits: @2048,
	};
	CFErrorRef err = NULL;
	g_priv_key = SecKeyCreateRandomKey((__bridge CFDictionaryRef)params, &err);
	if (err != NULL) {
		fprintf(stderr, "usbmuxd: SecKeyCreateRandomKey failed\n");
		CFRelease(err);
	}
	if (g_priv_key != NULL) {
		SecKeyRef pub = SecKeyCopyPublicKey(g_priv_key);
		if (pub != NULL) {
			CFDataRef pubDer = SecKeyCopyExternalRepresentation(pub, NULL);
			if (pubDer != NULL) {
				g_pub_pem = der_pubkey_to_pem((__bridge NSData *)pubDer);
				CFRelease(pubDer);
			}
			CFRelease(pub);
		}
	}
	fprintf(stderr, "usbmuxd: device RSA key %s\n", (g_priv_key && g_pub_pem) ? "ready" : "FAILED");
}

/* ---- Framed plist I/O (plain TCP or SecureTransport TLS) ---- */

struct ld_conn {
	int fd;
	SSLContextRef ssl;
	bool use_ssl;
};

static OSStatus
ssl_read_cb(SSLConnectionRef conn, void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, got = 0;
	while (got < want) {
		ssize_t r = recv(fd, (uint8_t *)data + got, want - got, 0);
		if (r > 0) {
			got += (size_t)r;
		} else if (r == 0) {
			*len = got;
			return errSSLClosedGraceful;
		} else if (errno == EINTR) {
			continue;
		} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
			*len = got;
			return errSSLWouldBlock;
		} else {
			*len = got;
			return errSSLClosedAbort;
		}
	}
	*len = got;
	return noErr;
}

static OSStatus
ssl_write_cb(SSLConnectionRef conn, const void *data, size_t *len)
{
	int fd = *(const int *)conn;
	size_t want = *len, sent = 0;
	while (sent < want) {
		ssize_t w = send(fd, (const uint8_t *)data + sent, want - sent, MSG_NOSIGNAL);
		if (w > 0) {
			sent += (size_t)w;
		} else if (w < 0 && errno == EINTR) {
			continue;
		} else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			*len = sent;
			return errSSLWouldBlock;
		} else {
			*len = sent;
			return errSSLClosedAbort;
		}
	}
	*len = sent;
	return noErr;
}

static bool
ld_read_exact(struct ld_conn *c, void *buf, size_t n)
{
	uint8_t *p = buf;
	size_t off = 0;
	while (off < n) {
		if (c->use_ssl) {
			size_t processed = 0;
			OSStatus st = SSLRead(c->ssl, p + off, n - off, &processed);
			off += processed;
			if (st == errSSLWouldBlock) {
				continue;
			}
			if (st != noErr && off < n) {
				return false;
			}
		} else {
			ssize_t r = recv(c->fd, p + off, n - off, 0);
			if (r <= 0) {
				if (r < 0 && errno == EINTR) {
					continue;
				}
				return false;
			}
			off += (size_t)r;
		}
	}
	return true;
}

static bool
ld_write_exact(struct ld_conn *c, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	size_t off = 0;
	while (off < n) {
		if (c->use_ssl) {
			size_t processed = 0;
			OSStatus st = SSLWrite(c->ssl, p + off, n - off, &processed);
			off += processed;
			if (st == errSSLWouldBlock) {
				continue;
			}
			if (st != noErr && off < n) {
				return false;
			}
		} else {
			ssize_t w = send(c->fd, p + off, n - off, MSG_NOSIGNAL);
			if (w <= 0) {
				if (w < 0 && errno == EINTR) {
					continue;
				}
				return false;
			}
			off += (size_t)w;
		}
	}
	return true;
}

static NSDictionary *
ld_recv_plist(struct ld_conn *c)
{
	uint32_t be_len = 0;
	if (!ld_read_exact(c, &be_len, 4)) {
		return nil;
	}
	uint32_t len = ntohl(be_len);
	if (len == 0 || len > 4 * 1024 * 1024) {
		return nil;
	}
	NSMutableData *d = [NSMutableData dataWithLength:len];
	if (!ld_read_exact(c, d.mutableBytes, len)) {
		return nil;
	}
	id obj = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:nil];
	return [obj isKindOfClass:[NSDictionary class]] ? obj : nil;
}

static bool
ld_send_plist(struct ld_conn *c, NSDictionary *dict)
{
	NSData *d = [NSPropertyListSerialization dataWithPropertyList:dict format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
	if (d == nil) {
		return false;
	}
	uint32_t be_len = htonl((uint32_t)d.length);
	return ld_write_exact(c, &be_len, 4) && ld_write_exact(c, d.bytes, d.length);
}

/* ---- Lightweight auxiliary services (notification_proxy, diagnostics_relay, installation_proxy, house_arrest) ---- */

static uint16_t
start_simple_service(void *(*fn)(void *))
{
	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		return 0;
	}
	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = 0;
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 4) < 0) {
		close(lfd);
		return 0;
	}
	socklen_t slen = sizeof(sa);
	if (getsockname(lfd, (struct sockaddr *)&sa, &slen) < 0) {
		close(lfd);
		return 0;
	}
	int *pfd = malloc(sizeof(int));
	*pfd = lfd;
	pthread_t th;
	if (pthread_create(&th, NULL, fn, pfd) != 0) {
		close(lfd);
		free(pfd);
		return 0;
	}
	pthread_detach(th);
	return ntohs(sa.sin_port);
}

static void *
svc_notification_proxy(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		while (ld_recv_plist(&c) != nil) {
			/* ObserveNotification / PostNotification expect no error */
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_diagnostics_relay(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *r = req[@"Request"];
			if ([r isEqualToString:@"Goodbye"]) {
				ld_send_plist(&c, @{ @"Status": @"Success" });
				break;
			}
			int cap = sysctl_int("kern.hakios.battery_capacity", 80);
			NSDictionary *diag = @{
				@"GasGauge": @{
					@"CycleCount": @10,
					@"DesignCapacity": @3400,
					@"FullChargeCapacity": @3400,
					@"Status": @"Success",
					@"CurrentCapacity": @(cap),
				},
			};
			ld_send_plist(&c, @{ @"Status": @"Success", @"Diagnostics": diag });
		}
	}
	close(cfd);
	return NULL;
}

@interface HakiMIInstallOptions : NSObject
- (instancetype)initWithLegacyOptionsDictionary:(NSDictionary *)dict;
@end

@interface HakiIXUninstallOptions : NSObject
@end

@interface HakiIXAppInstallCoordinator : NSObject
+ (void)installApplication:(NSURL *)url
             consumeSource:(BOOL)consume
                   options:(id)options
       legacyProgressBlock:(void (^)(NSDictionary *status))progress
                completion:(void (^)(id result, NSError *error))completion;
+ (BOOL)uninstallAppWithBundleID:(NSString *)bundleID
                         options:(id)options
                     disposition:(NSUInteger *)disposition
                           error:(NSError **)error
             legacyProgressBlock:(void (^)(NSDictionary *status))progress;
@end

static void
scan_apps_in_dir(NSString *dir, NSString *appType, NSMutableArray *apps)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	for (NSString *entry in [fm contentsOfDirectoryAtPath:dir error:nil]) {
		if (![entry hasSuffix:@".app"]) {
			continue;
		}
		NSString *path = [dir stringByAppendingPathComponent:entry];
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
		if (info[@"CFBundleIdentifier"] == nil) {
			continue;
		}
		[apps addObject:@{
			@"CFBundleIdentifier": info[@"CFBundleIdentifier"],
			@"CFBundleDisplayName": info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: entry,
			@"CFBundleName": info[@"CFBundleName"] ?: entry,
			@"CFBundleExecutable": info[@"CFBundleExecutable"] ?: @"",
			@"CFBundleShortVersionString": info[@"CFBundleShortVersionString"] ?: @"1.0",
			@"CFBundleVersion": info[@"CFBundleVersion"] ?: @"1",
			@"ApplicationType": appType,
			@"Path": path,
		}];
	}
}

static NSArray *
collect_all_apps(void)
{
	NSMutableArray *apps = [NSMutableArray array];
	scan_apps_in_dir(@"/Applications", @"System", apps);
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *userRoot = @"/private/var/containers/Bundle/Application";
	for (NSString *uuid in [fm contentsOfDirectoryAtPath:userRoot error:nil]) {
		scan_apps_in_dir([userRoot stringByAppendingPathComponent:uuid], @"User", apps);
	}
	return apps;
}

static void *
svc_installation_proxy(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *cmd = req[@"Command"] ?: @"";
			fprintf(stderr, "usbmuxd: install_proxy cmd=%s path=%s\n",
			    cmd.UTF8String, req[@"PackagePath"] ? [req[@"PackagePath"] UTF8String] : "-");
			if ([cmd isEqualToString:@"Browse"]) {
				NSString *wantType = req[@"ClientOptions"][@"ApplicationType"];
				NSArray *allApps = collect_all_apps();
				NSMutableArray *apps = [NSMutableArray array];
				for (NSDictionary *a in allApps) {
					if (wantType == nil || [wantType isEqualToString:@"Any"] ||
					    [wantType isEqualToString:a[@"ApplicationType"]]) {
						[apps addObject:a];
					}
				}
				ld_send_plist(&c, @{ @"Status": @"BrowsingApplications", @"CurrentAmount": @(apps.count), @"CurrentIndex": @0, @"CurrentList": apps });
				ld_send_plist(&c, @{ @"Status": @"Complete" });
			} else if ([cmd isEqualToString:@"Lookup"]) {
				NSDictionary *copts = req[@"ClientOptions"];
				static unsigned lk_log;
				if (lk_log < 3) {
					lk_log++;
					fprintf(stderr, "usbmuxd: Lookup opts=%s\n", copts ? [[copts description] UTF8String] : "nil");
				}
				NSString *wantType = copts[@"ApplicationType"];
				id rawBids = copts[@"BundleIDs"];
				NSArray *wantBids = nil;
				if ([rawBids isKindOfClass:[NSArray class]]) {
					wantBids = (NSArray *)rawBids;
				} else if ([rawBids isKindOfClass:[NSString class]]) {
					wantBids = @[rawBids];
				}
				NSArray *apps = collect_all_apps();
				NSMutableDictionary *res = [NSMutableDictionary dictionary];
				for (NSDictionary *a in apps) {
					NSString *bid = a[@"CFBundleIdentifier"];
					if (bid == nil) {
						continue;
					}
					if (wantType != nil && ![wantType isEqualToString:@"Any"] &&
					    ![wantType isEqualToString:a[@"ApplicationType"]]) {
						continue;
					}
					if (wantBids == nil || [wantBids containsObject:bid]) {
						res[bid] = a;
					}
				}
				ld_send_plist(&c, @{ @"Status": @"Complete", @"LookupResult": res });
			} else if ([cmd isEqualToString:@"Install"] || [cmd isEqualToString:@"Upgrade"] ||
			           [cmd isEqualToString:@"InstallForLaunchServices"]) {
				NSString *rel = req[@"PackagePath"] ?: @"";
				NSString *full;
				if ([rel hasPrefix:@"/private/var/"] || [rel hasPrefix:@"/var/"]) {
					full = rel;
				} else {
					while ([rel hasPrefix:@"/"]) {
						rel = [rel substringFromIndex:1];
					}
					full = [@"/private/var/mobile/Media" stringByAppendingPathComponent:rel];
				}
				NSDictionary *opts = req[@"ClientOptions"] ?: @{ @"PackageType": @"User" };
				(void)chown(full.UTF8String, 501, 501);
				(void)chmod(full.UTF8String, 0666);

				(void)dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
				(void)dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
				Class ixCls = NSClassFromString(@"IXAppInstallCoordinator");
				Class optCls = NSClassFromString(@"MIInstallOptions");
				SEL installSel = @selector(installApplication:consumeSource:options:legacyProgressBlock:completion:);
				if (ixCls == Nil || ![ixCls respondsToSelector:installSel]) {
					fprintf(stderr, "usbmuxd: IXAppInstallCoordinator unavailable (cls=%p)\n", (__bridge void *)ixCls);
					ld_send_plist(&c, @{ @"Error": @"APIInternalError", @"ErrorDescription": @"InstallCoordination unavailable" });
				} else {
					id miOpts = (optCls != Nil) ? [(HakiMIInstallOptions *)[optCls alloc] initWithLegacyOptionsDictionary:opts] : nil;
					if (miOpts != nil && [miOpts respondsToSelector:@selector(setValue:forKey:)]) {
						@try {
							[miOpts setValue:@NO forKey:@"performAPFSClone"];
						} @catch (NSException *ex) {
							(void)ex;
						}
					}
					NSURL *url = [NSURL fileURLWithPath:full];
					dispatch_semaphore_t sem = dispatch_semaphore_create(0);
					__block NSError *instErr = nil;
					__block BOOL gotErrDict = NO;
					struct ld_conn *cp = &c;
					fprintf(stderr, "usbmuxd: IXAppInstallCoordinator installing %s\n", full.UTF8String);
					[(Class)ixCls installApplication:url
					                   consumeSource:YES
					                         options:miOpts
					             legacyProgressBlock:^(NSDictionary *status) {
						if (status != nil) {
							if (status[@"Error"] != nil) {
								gotErrDict = YES;
								fprintf(stderr, "usbmuxd: install error dict: %s (%s)\n",
								    [status[@"Error"] UTF8String] ?: "-",
								    status[@"ErrorDescription"] ? [status[@"ErrorDescription"] UTF8String] : "-");
							} else {
								fprintf(stderr, "usbmuxd: install progress: %s (%d%%)\n",
								    status[@"Status"] ? [status[@"Status"] UTF8String] : "-",
								    status[@"PercentComplete"] ? [status[@"PercentComplete"] intValue] : -1);
							}
							ld_send_plist(cp, status);
						}
					}
					                      completion:^(id result, NSError *error) {
						if (error == nil && [result isKindOfClass:[NSError class]]) {
							error = (NSError *)result;
						}
						fprintf(stderr, "usbmuxd: install completion fired (res=%s err=%s)\n",
						    result ? [[result description] UTF8String] : "nil",
						    error ? error.localizedDescription.UTF8String : "nil");
						instErr = error;
						dispatch_semaphore_signal(sem);
					}];
					dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
					if (gotErrDict || instErr != nil) {
						NSString *mlog = [NSString stringWithContentsOfFile:@"/private/var/installd/Library/Logs/MobileInstallation/mobile_installation.log.0"
						                                           encoding:NSUTF8StringEncoding error:nil];
						if (mlog != nil) {
							NSArray *lines = [mlog componentsSeparatedByString:@"\n"];
							NSUInteger start = lines.count > 12 ? lines.count - 12 : 0;
							for (NSUInteger i = start; i < lines.count; i++) {
								if ([lines[i] length] > 0) {
									fprintf(stderr, "usbmuxd: installd.log: %s\n", [lines[i] UTF8String]);
								}
							}
						}
					}
					if (instErr == nil && !gotErrDict) {
						fprintf(stderr, "usbmuxd: install SUCCESS: %s\n", full.UTF8String);
						ld_send_plist(&c, @{ @"Status": @"Complete" });
					} else if (instErr != nil && !gotErrDict) {
						NSString *desc = [NSString stringWithFormat:@"%@ (%ld): %@",
						    instErr.domain ?: @"Error", (long)instErr.code,
						    instErr.localizedDescription ?: @""];
						fprintf(stderr, "usbmuxd: install FAILED: %s\n", desc.UTF8String);
						ld_send_plist(&c, @{
							@"Error": @"InstallFailed",
							@"ErrorDescription": desc,
						});
					}
				}
			} else if ([cmd isEqualToString:@"Uninstall"]) {
				NSString *bid = req[@"ApplicationIdentifier"] ?: @"";
				(void)dlopen("/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination", RTLD_NOW);
				Class ixCls = NSClassFromString(@"IXAppInstallCoordinator");
				Class uoptCls = NSClassFromString(@"IXUninstallOptions");
				SEL unSel = @selector(uninstallAppWithBundleID:options:disposition:error:legacyProgressBlock:);
				if (ixCls != Nil && [ixCls respondsToSelector:unSel]) {
					id uopts = (uoptCls != Nil) ? [[uoptCls alloc] init] : nil;
					NSUInteger disp = 0;
					NSError *uerr = nil;
					struct ld_conn *cp = &c;
					BOOL ok = [(Class)ixCls uninstallAppWithBundleID:bid
					                                         options:uopts
					                                     disposition:&disp
					                                           error:&uerr
					                             legacyProgressBlock:^(NSDictionary *status) {
						if (status != nil) {
							ld_send_plist(cp, status);
						}
					}];
					if (ok) {
						ld_send_plist(&c, @{ @"Status": @"Complete" });
					} else {
						ld_send_plist(&c, @{
							@"Error": @"UninstallFailed",
							@"ErrorDescription": uerr.localizedDescription ?: @"Uninstall failed",
						});
					}
				} else {
					ld_send_plist(&c, @{ @"Error": @"UninstallFailed" });
				}
			} else {
				ld_send_plist(&c, @{ @"Status": @"Complete" });
			}
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_misagent(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *msg = req[@"MessageType"] ?: @"";
			if ([msg isEqualToString:@"Copy"] || [msg isEqualToString:@"CopyAll"]) {
				ld_send_plist(&c, @{ @"Status": @0, @"Payload": @[] });
			} else {
				ld_send_plist(&c, @{ @"Status": @0 });
			}
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_image_mounter(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *cmd = req[@"Command"] ?: @"";
			if ([cmd isEqualToString:@"LookupImage"]) {
				ld_send_plist(&c, @{ @"ImageSignature": @[] });
			} else {
				ld_send_plist(&c, @{ @"Status": @"Complete" });
			}
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_atc(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			ld_send_plist(&c, @{ @"Status": @"Success" });
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_springboard(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *cmd = req[@"command"] ?: @"";
			if ([cmd isEqualToString:@"getInterfaceOrientation"]) {
				ld_send_plist(&c, @{ @"interfaceOrientation": @1 });
			} else if ([cmd isEqualToString:@"getIconState"]) {
				ld_send_plist(&c, @{ @"iconState": @[] });
			} else {
				ld_send_plist(&c, @{});
			}
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_heartbeat(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			ld_send_plist(&c, @{ @"Command": @"Polo" });
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_assertion_agent(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			ld_send_plist(&c, @{ @"Status": @"Success" });
		}
	}
	close(cfd);
	return NULL;
}

static void *
svc_house_arrest(void *arg)
{
	int lfd = *(int *)arg;
	free(arg);
	int cfd = accept(lfd, NULL, NULL);
	close(lfd);
	if (cfd < 0) {
		return NULL;
	}
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req = ld_recv_plist(&c);
		if (req != nil) {
			ld_send_plist(&c, @{ @"Status": @"Complete" });
			afc_serve_client(cfd, "/private/var/mobile/Media");
			return NULL;
		}
	}
	close(cfd);
	return NULL;
}

/* ---- Lockdown Values ---- */

static NSDictionary *
build_default_values(void)
{
	int cap = sysctl_int("kern.hakios.battery_capacity", 80);
	return @{
		@"ActivationState": @"Activated",
		@"ActivationStateAcknowledged": @YES,
		@"ActiveWirelessTechnology": @"WiFi",
		@"BasebandStatus": @"NoIcc",
		@"BasebandVersion": @"6.03.00",
		@"BluetoothAddress": @"02:00:00:10:98:21",
		@"BoardId": @6,
		@"BrickState": @NO,
		@"BuildVersion": @"20F66",
		@"CPUArchitecture": @"arm64",
		@"ChipID": @32789,
		@"DeviceBackingColor": @"1",
		@"DeviceClass": @"iPhone",
		@"DeviceColor": @"1",
		@"DeviceCoverGlassColor": @"1",
		@"DeviceEnclosureColor": @"1",
		@"DeviceHousingColor": @"1",
		@"DeviceName": @"HakiOS S10",
		@"DevicePublicKey": g_pub_pem ?: [NSData data],
		@"DieID": @0x0000109820001234ULL,
		@"FirmwareVersion": @"iBoot-8422.121.1",
		@"HardwareModel": @"D22AP",
		@"HardwarePlatform": @"t8015",
		@"HasSiDP": @YES,
		@"HostAttached": @YES,
		@"InternationalMobileEquipmentIdentity": @"356938035643809",
		@"ModelNumber": @"MQA52",
		@"PairRecordProtectionClass": @4,
		@"PartitionType": @"GUID_partition_scheme",
		@"PasswordProtected": @NO,
		@"ProductName": @"iPhone OS",
		@"ProductType": @"iPhone10,3",
		@"ProductVersion": @"16.5",
		@"ProtocolVersion": @"2",
		@"RegionInfo": @"CH/A",
		@"RegulatoryModelNumber": @"A1865",
		@"SerialNumber": DEVICE_SERIAL,
		@"SoftwareBehavior": [NSData dataWithBytes:"\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00" length:16],
		@"SupportedDeviceFamilies": @[@1],
		@"TelephonyCapability": @YES,
		@"TimeIntervalSince1970": @((double)time(NULL)),
		@"TimeZone": @"Asia/Shanghai",
		@"TimeZoneOffsetFromUTC": @28800.0,
		@"TrustedHostAttached": @YES,
		@"UniqueChipID": @0x0000109820001234ULL,
		@"UniqueDeviceID": DEVICE_UDID,
		@"Uses24HourClock": @YES,
		@"WiFiAddress": @"02:00:00:10:98:20",
		@"WirelessBoardSerialNumber": @"C7G81234567",
		@"BatteryCurrentCapacity": @(cap),
	};
}

static NSDictionary *
build_domain_values(NSString *domain)
{
	if ([domain isEqualToString:@"com.apple.disk_usage"] ||
	    [domain isEqualToString:@"com.apple.disk_usage.factory"]) {
		struct statfs sfs;
		memset(&sfs, 0, sizeof(sfs));
		(void)statfs("/private/var", &sfs);
		uint64_t bsize = sfs.f_bsize ? (uint64_t)sfs.f_bsize : 4096ULL;
		uint64_t total = (uint64_t)sfs.f_blocks * bsize;
		uint64_t avail = (uint64_t)sfs.f_bavail * bsize;
		if (total == 0) {
			total = 64ULL * 1024 * 1024 * 1024;
			avail = 32ULL * 1024 * 1024 * 1024;
		}
		return @{
			@"TotalDiskCapacity": @(total),
			@"TotalDataCapacity": @(total),
			@"TotalDataAvailable": @(avail),
			@"AmountDataAvailable": @(avail),
			@"AmountDataReserved": @(512ULL * 1024 * 1024),
			@"TotalSystemCapacity": @(8ULL * 1024 * 1024 * 1024),
			@"TotalSystemAvailable": @(1ULL * 1024 * 1024 * 1024),
			@"CameraUsage": @0,
			@"PhotoUsage": @0,
			@"MediaCacheUsage": @0,
			@"MobileApplicationUsage": @0,
		};
	}
	if ([domain isEqualToString:@"com.apple.mobile.battery"]) {
		int cap = sysctl_int("kern.hakios.battery_capacity", 80);
		int chg = sysctl_int("kern.hakios.battery_charging", 1);
		return @{
			@"BatteryCurrentCapacity": @(cap),
			@"BatteryIsCharging": @(chg != 0),
			@"ExternalChargeCapable": @YES,
			@"ExternalConnected": @YES,
			@"FullyCharged": @(cap >= 100),
			@"GasGaugeCapability": @YES,
		};
	}
	if ([domain isEqualToString:@"com.apple.mobile.iTunes"]) {
		return @{
			@"DBVersion": @4,
			@"FamilyID": @10001,
			@"MinITunesVersion": @"12.0",
			@"SupportsAccessibility": @YES,
		};
	}
	if ([domain isEqualToString:@"com.apple.mobile.backup"]) {
		return @{ @"WillEncrypt": @NO, @"CloudBackupEnabled": @NO };
	}
	if ([domain isEqualToString:@"com.apple.mobile.restriction"]) {
		return @{ @"ProhibitAppInstall": @NO, @"ProhibitAppRemove": @NO };
	}
	if ([domain isEqualToString:@"com.apple.mobile.user_preferences"]) {
		return @{ @"DiagnosticsSubmissionEnabled": @NO };
	}
	if ([domain isEqualToString:@"com.apple.mobile.chaperone"]) {
		return @{ @"DeviceIsChaperoned": @NO };
	}
	if ([domain isEqualToString:@"com.apple.international"]) {
		return @{ @"Locale": @"zh_CN", @"Language": @"zh-Hans" };
	}
	if ([domain isEqualToString:@"com.apple.mobile.wireless_lockdown"]) {
		return @{ @"EnableWifiConnections": @NO };
	}
	if ([domain isEqualToString:@"com.apple.fmip"]) {
		return @{ @"IsAssociated": @NO };
	}
	return @{};
}

static NSString *
pair_path(NSString *hostID)
{
	NSString *safe = [hostID stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
	return [STORE_DIR stringByAppendingPathComponent:[NSString stringWithFormat:@"pair_%@.plist", safe]];
}

static bool
upgrade_to_tls(struct ld_conn *c, NSString *hostID)
{
	NSDictionary *rec = [NSDictionary dictionaryWithContentsOfFile:pair_path(hostID)];
	NSData *certPem = rec[@"DeviceCertificate"];
	NSData *certDer = pem_to_der(certPem);
	if (certDer == nil || g_priv_key == NULL) {
		fprintf(stderr, "usbmuxd: TLS missing cert or key for host %s\n", hostID.UTF8String);
		return false;
	}
	SecCertificateRef cert = SecCertificateCreateWithData(NULL, (__bridge CFDataRef)certDer);
	if (cert == NULL) {
		fprintf(stderr, "usbmuxd: SecCertificateCreateWithData failed\n");
		return false;
	}
	SecIdentityRef ident = SecIdentityCreate(NULL, cert, g_priv_key);
	CFRelease(cert);
	if (ident == NULL) {
		fprintf(stderr, "usbmuxd: SecIdentityCreate failed\n");
		return false;
	}

	SSLContextRef ssl = SSLCreateContext(NULL, kSSLServerSide, kSSLStreamType);
	SSLSetIOFuncs(ssl, ssl_read_cb, ssl_write_cb);
	SSLSetConnection(ssl, &c->fd);
	SSLSetProtocolVersionMin(ssl, kTLSProtocol1);
	SSLSetProtocolVersionMax(ssl, kTLSProtocol12);
	SSLSetClientSideAuthenticate(ssl, kNeverAuthenticate);
	NSArray *certs = @[(__bridge id)ident];
	OSStatus st = SSLSetCertificate(ssl, (__bridge CFArrayRef)certs);
	CFRelease(ident);
	if (st != noErr) {
		fprintf(stderr, "usbmuxd: SSLSetCertificate failed: %d\n", (int)st);
		CFRelease(ssl);
		return false;
	}
	do {
		st = SSLHandshake(ssl);
	} while (st == errSSLWouldBlock);
	if (st != noErr) {
		fprintf(stderr, "usbmuxd: SSLHandshake failed: %d\n", (int)st);
		CFRelease(ssl);
		return false;
	}
	c->ssl = ssl;
	c->use_ssl = true;
	return true;
}

static void *
lockdown_client_thread(void *arg)
{
	int cfd = *(int *)arg;
	free(arg);
	@autoreleasepool {
		struct ld_conn c = { .fd = cfd, .ssl = NULL, .use_ssl = false };
		NSDictionary *req;
		while ((req = ld_recv_plist(&c)) != nil) {
			NSString *cmd = req[@"Request"];
			if (cmd == nil) {
				break;
			}
			if ([cmd isEqualToString:@"QueryType"]) {
				ld_send_plist(&c, @{ @"Request": @"QueryType", @"Type": @"com.apple.mobile.lockdown" });
			} else if ([cmd isEqualToString:@"GetValue"]) {
				NSString *domain = req[@"Domain"];
				NSString *key = req[@"Key"];
				NSDictionary *vals = (domain != nil && domain.length > 0) ? build_domain_values(domain) : build_default_values();
				NSMutableDictionary *resp = [NSMutableDictionary dictionaryWithObject:@"GetValue" forKey:@"Request"];
				if (domain != nil) {
					resp[@"Domain"] = domain;
				}
				if (key != nil) {
					resp[@"Key"] = key;
					id v = vals[key];
					if (v != nil) {
						resp[@"Value"] = v;
					} else {
						static unsigned miss_log;
						if (miss_log < 15) {
							miss_log++;
							fprintf(stderr, "usbmuxd: GetValue missing domain=%s key=%s\n",
							    domain ? domain.UTF8String : "-", key.UTF8String);
						}
						resp[@"Error"] = @"MissingValue";
					}
				} else {
					resp[@"Value"] = vals;
				}
				ld_send_plist(&c, resp);
			} else if ([cmd isEqualToString:@"SetValue"]) {
				ld_send_plist(&c, @{ @"Request": @"SetValue" });
			} else if ([cmd isEqualToString:@"Pair"]) {
				NSDictionary *pr = req[@"PairRecord"];
				NSString *hostID = pr[@"HostID"] ?: @"default";
				if (pr != nil) {
					[pr writeToFile:pair_path(hostID) atomically:YES];
				}
				uint8_t bag[32];
				arc4random_buf(bag, sizeof(bag));
				fprintf(stderr, "usbmuxd: paired with host %s\n", hostID.UTF8String);
				ld_send_plist(&c, @{
					@"Request": @"Pair",
					@"EscrowBag": [NSData dataWithBytes:bag length:sizeof(bag)],
				});
			} else if ([cmd isEqualToString:@"ValidatePair"]) {
				NSDictionary *pr = req[@"PairRecord"];
				NSString *hostID = pr[@"HostID"] ?: @"default";
				if ([[NSFileManager defaultManager] fileExistsAtPath:pair_path(hostID)]) {
					ld_send_plist(&c, @{ @"Request": @"ValidatePair" });
				} else {
					ld_send_plist(&c, @{ @"Request": @"ValidatePair", @"Error": @"InvalidHostID" });
				}
			} else if ([cmd isEqualToString:@"Unpair"]) {
				NSDictionary *pr = req[@"PairRecord"];
				NSString *hostID = pr[@"HostID"];
				if (hostID != nil) {
					[[NSFileManager defaultManager] removeItemAtPath:pair_path(hostID) error:nil];
				}
				ld_send_plist(&c, @{ @"Request": @"Unpair" });
			} else if ([cmd isEqualToString:@"StartSession"]) {
				NSString *hostID = req[@"HostID"] ?: @"default";
				if (![[NSFileManager defaultManager] fileExistsAtPath:pair_path(hostID)]) {
					fprintf(stderr, "usbmuxd: StartSession InvalidHostID=%s\n", hostID.UTF8String);
					ld_send_plist(&c, @{ @"Request": @"StartSession", @"Error": @"InvalidHostID" });
					continue;
				}
				NSString *sid = [[NSUUID UUID] UUIDString];
				if (!ld_send_plist(&c, @{
					@"Request": @"StartSession",
					@"EnableSessionSSL": @YES,
					@"SessionID": sid,
				})) {
					break;
				}
				if (!upgrade_to_tls(&c, hostID)) {
					break;
				}
			} else if ([cmd isEqualToString:@"StopSession"]) {
				ld_send_plist(&c, @{ @"Request": @"StopSession" });
				break;
			} else if ([cmd isEqualToString:@"StartService"]) {
				NSString *svc = req[@"Service"] ?: @"";
				uint16_t port = 0;
				if ([svc isEqualToString:@"com.apple.afc"]) {
					port = start_afc_listener("/private/var/mobile/Media");
				} else if ([svc isEqualToString:@"com.apple.afc2"] || [svc isEqualToString:@"com.apple.afc2d"]) {
					port = start_afc_listener("/");
				} else if ([svc isEqualToString:@"com.apple.crashreportcopymobile"]) {
					mkdir("/private/var/mobile/Library/Logs/CrashReporter", 0755);
					port = start_afc_listener("/private/var/mobile/Library/Logs/CrashReporter");
				} else if ([svc isEqualToString:@"com.apple.mobile.notification_proxy"] ||
				           [svc isEqualToString:@"com.apple.mobile.insecure_notification_proxy"]) {
					port = start_simple_service(svc_notification_proxy);
				} else if ([svc isEqualToString:@"com.apple.diagnostics_relay"] ||
				           [svc isEqualToString:@"com.apple.mobile.diagnostics_relay"]) {
					port = start_simple_service(svc_diagnostics_relay);
				} else if ([svc isEqualToString:@"com.apple.atc"]) {
					port = start_simple_service(svc_atc);
				} else if ([svc isEqualToString:@"com.apple.mobile.installation_proxy"]) {
					port = start_simple_service(svc_installation_proxy);
				} else if ([svc isEqualToString:@"com.apple.mobile.house_arrest"]) {
					port = start_simple_service(svc_house_arrest);
				} else if ([svc isEqualToString:@"com.apple.misagent"]) {
					port = start_simple_service(svc_misagent);
				} else if ([svc isEqualToString:@"com.apple.mobile.mobile_image_mounter"]) {
					port = start_simple_service(svc_image_mounter);
				} else if ([svc isEqualToString:@"com.apple.springboardservices"]) {
					port = start_simple_service(svc_springboard);
				} else if ([svc isEqualToString:@"com.apple.mobile.heartbeat"]) {
					port = start_simple_service(svc_heartbeat);
				} else if ([svc isEqualToString:@"com.apple.mobile.assertion_agent"]) {
					port = start_simple_service(svc_assertion_agent);
				}
				if (port != 0) {
					ld_send_plist(&c, @{
						@"Request": @"StartService",
						@"Service": svc,
						@"Port": @(port),
						@"EnableServiceSSL": @NO,
					});
				} else {
					fprintf(stderr, "usbmuxd: StartService UNSUPPORTED: %s\n", svc.UTF8String);
					ld_send_plist(&c, @{
						@"Request": @"StartService",
						@"Service": svc,
						@"Error": @"InvalidService",
					});
				}
			} else if ([cmd isEqualToString:@"Goodbye"]) {
				ld_send_plist(&c, @{ @"Request": @"Goodbye" });
				break;
			} else {
				ld_send_plist(&c, @{ @"Request": cmd, @"Error": @"InvalidRequest" });
			}
		}
		if (c.ssl != NULL) {
			SSLClose(c.ssl);
			CFRelease(c.ssl);
		}
	}
	close(cfd);
	return NULL;
}

int
main(void)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	@autoreleasepool {
		init_device_keys();
	}
	usbmux_bridge_start();

	int lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		fprintf(stderr, "usbmuxd: socket failed: %s\n", strerror(errno));
		return 1;
	}
	int one = 1;
	(void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons(LOCKDOWN_PORT);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 16) < 0) {
		fprintf(stderr, "usbmuxd: bind/listen :%d failed: %s\n", LOCKDOWN_PORT, strerror(errno));
		return 1;
	}
	fprintf(stderr, "usbmuxd: listening on 127.0.0.1:%d (lockdown + AFC/AFC2 + usbmux)\n", LOCKDOWN_PORT);

	for (;;) {
		int cfd = accept(lfd, NULL, NULL);
		if (cfd < 0) {
			if (errno == EINTR) {
				continue;
			}
			usleep(50000);
			continue;
		}
		int nd = 1;
		(void)setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &nd, sizeof(nd));
		int *p = malloc(sizeof(int));
		if (p == NULL) {
			close(cfd);
			continue;
		}
		*p = cfd;
		pthread_t th;
		if (pthread_create(&th, NULL, lockdown_client_thread, p) == 0) {
			pthread_detach(th);
		} else {
			close(cfd);
			free(p);
		}
	}
	return 0;
}
