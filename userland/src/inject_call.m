/*
 * libhakios.call.dylib (gl994), inside callservicesd: the receiver and the bottom speaker as
 * the two audio routes of a cellular call.
 *
 * The call's sound leaves through the kernel's CS35L40 amplifiers (hakios.cs35l40.c) rather
 * than through an iOS audio route of its own: kern.hakios.voice_call says a call is running
 * and kern.hakios.voice_speaker says 0 for the receiver or 1 for the bottom speaker
 * (hakios.audio.c). iOS's call routes come from TUAudioSystemController (TelephonyUtilities),
 * which otherwise knows only the media output; this library answers its route list with the
 * receiver and the speaker (made the way MediaExperience describes routes) and handles
 * pickRoute:error: by writing the kernel switch.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
call_diag(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl994-diag] callservicesd: ");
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

static NSString *
constant(const char *name, NSString *otherwise)
{
	void *p = dlsym(RTLD_DEFAULT, name);
	NSString *value = p != NULL ? *(NSString *__unsafe_unretained *)p : nil;

	return value != nil ? value : otherwise;
}

/* -1: the kernel has no such switch (no call output route) */
static int
speaker_now(void)
{
	int value = 0;
	size_t n = sizeof(value);

	return sysctlbyname("kern.hakios.voice_speaker", &value, &n, NULL, 0) == 0 ? (value != 0) : -1;
}

static NSArray *
call_routes(void)
{
	int speaker = speaker_now();
	NSString *uid = constant("AVSystemController_RouteDescriptionKey_RouteUID", @"RouteUID");
	NSString *name = constant("AVSystemController_RouteDescriptionKey_RouteName", @"RouteName");
	NSString *av = constant("AVSystemController_RouteDescriptionKey_AVAudioRouteName", @"AVAudioRouteName");
	NSString *type = constant("AVSystemController_RouteDescriptionKey_RouteType", @"RouteType");
	NSString *picked = constant("AVSystemController_RouteDescriptionKey_RouteCurrentlyPicked", @"RouteCurrentlyPicked");
	NSString *usual = constant("AVSystemController_PickableRouteType_Default", @"Default");

	if (speaker < 0) {
		return nil;
	}
	return @[
		@{ uid: @"Built-In Receiver", name: @"iPhone", av: @"Receiver", type: usual, picked: @(speaker == 0) },
		@{ uid: @"Speaker", name: @"Speaker", av: @"Speaker", type: @"Override", picked: @(speaker == 1) },
	];
}

static void
tell_routes_changed(id controller)
{
	dispatch_async(dispatch_get_main_queue(), ^{
		SEL sel = sel_registerName("_handlePickableRoutesDidChangeNotification:");

		if ([controller respondsToSelector:sel]) {
			((void (*)(id, SEL, id))objc_msgSend)(controller, sel, nil);
		}
	});
}

static void
install(void)
{
	Class cls = objc_getClass("TUAudioSystemController");
	static dispatch_source_t watcher;
	Method pick, active, phone, guess;
	IMP pick_before, active_before, phone_before, guess_before;

	if (cls == Nil) {
		call_diag("no TUAudioSystemController");
		return;
	}
	if (speaker_now() < 0) {
		call_diag("no kern.hakios.voice_speaker");
		return;
	}
	pick = class_getInstanceMethod(cls, sel_registerName("pickRoute:error:"));
	active = class_getInstanceMethod(cls, sel_registerName("pickableRoutesForActiveCall"));
	phone = class_getInstanceMethod(cls, sel_registerName("_pickableRoutesForPhoneCallWithForceNewRequest:"));
	guess = class_getInstanceMethod(cls, sel_registerName("bestGuessPickableRoutesForAnyCall"));
	pick_before = pick != NULL ? method_getImplementation(pick) : NULL;
	active_before = active != NULL ? method_getImplementation(active) : NULL;
	phone_before = phone != NULL ? method_getImplementation(phone) : NULL;
	guess_before = guess != NULL ? method_getImplementation(guess) : NULL;

	if (pick != NULL) {
		method_setImplementation(pick, imp_implementationWithBlock(^BOOL (id self, id route, NSError **error) {
			NSString *av = constant("AVSystemController_RouteDescriptionKey_AVAudioRouteName", @"AVAudioRouteName");
			NSString *which = [route isKindOfClass:NSDictionary.class] ? [(NSDictionary *)route objectForKey:av] : nil;
			int value = [which isEqual:@"Speaker"] ? 1 : [which isEqual:@"Receiver"] ? 0 : -1;

			if (value < 0 && [route respondsToSelector:sel_registerName("isSpeaker")]) {
				value = ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isSpeaker")) ? 1 :
				    ((BOOL (*)(id, SEL))objc_msgSend)(route, sel_registerName("isReceiver")) ? 0 : -1;
			}
			if (value < 0 || speaker_now() < 0) {
				return pick_before != NULL ? ((BOOL (*)(id, SEL, id, NSError **))pick_before)(self,
				    sel_registerName("pickRoute:error:"), route, error) : NO;
			}
			int e = sysctlbyname("kern.hakios.voice_speaker", NULL, NULL, &value, sizeof(value));
			call_diag("route picked: %s -> kernel %s (errno=%d)", value ? "speaker" : "receiver",
			    e == 0 ? "took it" : "refused it", e == 0 ? 0 : errno);
			tell_routes_changed(self);
			return e == 0;
		}));
	}
	if (active != NULL) {
		method_setImplementation(active, imp_implementationWithBlock(^NSArray *(id self) {
			return call_routes() ?: (active_before != NULL ?
			    ((NSArray *(*)(id, SEL))active_before)(self, sel_registerName("pickableRoutesForActiveCall")) : nil);
		}));
	}
	if (phone != NULL) {
		method_setImplementation(phone, imp_implementationWithBlock(^NSArray *(id self, BOOL force) {
			return call_routes() ?: (phone_before != NULL ?
			    ((NSArray *(*)(id, SEL, BOOL))phone_before)(self,
			    sel_registerName("_pickableRoutesForPhoneCallWithForceNewRequest:"), force) : nil);
		}));
	}
	if (guess != NULL) {
		method_setImplementation(guess, imp_implementationWithBlock(^NSArray *(id self) {
			return call_routes() ?: (guess_before != NULL ?
			    ((NSArray *(*)(id, SEL))guess_before)(self, sel_registerName("bestGuessPickableRoutesForAnyCall")) : nil);
		}));
	}

	/* the kernel puts every call back at the receiver by itself: tell iOS when the switch changed without it */
	watcher = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(watcher, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 4);
	dispatch_source_set_event_handler(watcher, ^{
		static int was = -2;
		int now = speaker_now();

		if (now != was) {
			SEL shared = sel_registerName("sharedAudioSystemController");

			if (was != -2 && [(id)cls respondsToSelector:shared]) {
				tell_routes_changed(((id (*)(id, SEL))objc_msgSend)((id)cls, shared));
			}
			was = now;
		}
	});
	dispatch_resume(watcher);
	call_diag("receiver/speaker routes installed (voice_speaker)");
}

__attribute__((constructor)) static void
hakios_call_start(void)
{
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "callservicesd") != 0) {
		return;
	}
	/* after callservicesd's own start: its classes are there, and the main queue runs */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		install();
	});
}
