/*
 * libhakios.phone.dylib (gl957): route the stock Phone keypad's call button through Apple's
 * CallKit / callservicesd so InCallService shows the native iOS call UI.  The provider is created
 * lazily on the first call (no prewarm; CallKit resets a provider that is merely sitting idle) and
 * is recreated if callservicesd resets it.  The provider inside
 * MobilePhone translates CallKit transactions to the kernel VoLTE call sysctl
 * (kern.hakios.cp.ims.call): start -> dial, end -> hangup, mute -> mute <0|1>, DTMF -> dtmf <c>.
 * The same dylib is also injected into InCallService, where it keeps the native full-screen call
 * page presented and acknowledges it (the hooks are from the working UMI 20F66 port).
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <CallKit/CallKit.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface NSObject (HKPhoneDynamic)
- (id)dialerView;
- (id)callButton;
- (id)lcdView;
- (NSString *)text;
@end

@interface NSObject (HKCallProvider)
- (NSString *)bundleIdentifier;
@end

@interface CXCallUpdate (HKCapabilities)
- (void)setSupportsAddCall:(BOOL)supported;
@end

@interface FBSOpenApplicationOptions : NSObject
+ (instancetype)optionsWithDictionary:(NSDictionary *)options;
@end

@interface FBSOpenApplicationService : NSObject
+ (instancetype)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString *)bundleIdentifier withOptions:(FBSOpenApplicationOptions *)options
    completion:(void (^)(id process, NSError *error))completion;
@end

extern NSString * const FBSOpenApplicationOptionKeyPayloadURL;

@interface TUProxyCall : NSObject
- (NSString *)callUUID;
- (id)provider;
- (BOOL)isOutgoing;
@end

@interface TUCallCenter : NSObject
+ (TUCallCenter *)sharedInstance;
- (TUProxyCall *)frontmostAudioOrVideoCall;
@end

@class SBSUIInCallWindowScene;
@interface ICSApplicationDelegate : UIResponder
- (id)configurationForCall:(TUProxyCall *)call;
- (void)performPresentationWithConfiguration:(id)configuration forSceneType:(NSInteger)type;
- (SBSUIInCallWindowScene *)currentInCallScene;
@end

@interface SBSUIInCallWindowScene : UIWindowScene
- (NSInteger)presentationMode;
- (void)requestTransitionToPresentationMode:(NSInteger)mode isUserInitiated:(BOOL)userInitiated;
@end

@interface SBSInCallPresentationConfiguration : NSObject
- (void)setPreferredPresentationMode:(NSInteger)mode;
- (void)setUserInitiated:(BOOL)userInitiated;
@end

static NSString * const incall_ack_prefix = @"com.hakios.phone.incall.";
static const NSInteger fullscreen_call_mode = 2;

static void
phone_diag(NSString *message)
{
	const char *proc = getprogname();
	char line[1024];
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl959-diag] %s: %s\n", proc != NULL ? proc : "?", message.UTF8String);
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		if (n > 0) {
			(void)write(fd, line, (size_t)n);
		}
		close(fd);
	}
}

static NSString *
call_status_line(void)
{
	char buf[1024];
	size_t len = sizeof(buf);

	if (sysctlbyname("kern.hakios.cp.ims.call", buf, &len, NULL, 0) != 0 || len == 0) {
		return nil;
	}
	buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
	return [NSString stringWithUTF8String:buf];
}

static int
call_command(NSString *cmd)
{
	if (sysctlbyname("kern.hakios.cp.ims.call", NULL, NULL, (void *)cmd.UTF8String, cmd.length) != 0) {
		return errno;
	}
	return 0;
}

static BOOL
ims_ready(void)
{
	char buf[512];
	size_t len = sizeof(buf);

	if (sysctlbyname("kern.hakios.cp.ims.status", buf, &len, NULL, 0) != 0 || len == 0) {
		return NO;
	}
	buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
	return strstr(buf, "ready=1") != NULL;
}

static NSString *
field_of(NSString *line, NSString *key)
{
	NSString *prefix = [key stringByAppendingString:@"="];

	for (NSString *part in [line componentsSeparatedByString:@" "]) {
		if ([part hasPrefix:prefix]) {
			return [part substringFromIndex:prefix.length];
		}
	}
	return @"";
}

static NSString *
dialable_number(NSString *text)
{
	if (![text isKindOfClass:NSString.class]) {
		return nil;
	}
	NSCharacterSet *formatting = [NSCharacterSet characterSetWithCharactersInString:
	    @" ()-\u00a0\u2007\u202f\u200e\u200f\u202a\u202b\u202c\u202d\u202e\u2066\u2067\u2068\u2069"];
	NSString *number = [[text componentsSeparatedByCharactersInSet:formatting] componentsJoinedByString:@""];

	if (number.length == 0 || number.length > 32) {
		return nil;
	}
	for (NSUInteger i = 0; i < number.length; i++) {
		unichar c = [number characterAtIndex:i];

		if (!((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#')) {
			return nil;
		}
	}
	return number;
}

/*
 * gl958: the system image's MobilePhone.app/Info.plist has only "audio" in UIBackgroundModes,
 * and overlaying a modified Info.plist with bindfs over the app bundle made lsd/installd fail to
 * register MobilePhone when the LaunchServices database was rebuilt (the Phone app disappeared
 * from the home screen).  Leave the bundle on disk pristine and add "voip" in-process instead:
 * CallKit checks the app's own NSBundle before a public CXCallController transaction.
 */
static NSBundle *phone_main_bundle;
static id (*original_object_for_info_key)(id, SEL, NSString *);
static NSDictionary *(*original_info_dictionary)(id, SEL);

static NSArray *
modes_with_voip(id modes)
{
	if (![modes isKindOfClass:NSArray.class]) {
		return @[ @"voip" ];
	}
	if ([modes containsObject:@"voip"]) {
		return modes;
	}
	NSMutableArray *copy = [modes mutableCopy];
	[copy addObject:@"voip"];
	return copy;
}

static id
phone_object_for_info_key(NSBundle *self, SEL command, NSString *key)
{
	id value = original_object_for_info_key(self, command, key);
	if (self == phone_main_bundle && [key isEqualToString:@"UIBackgroundModes"]) {
		return modes_with_voip(value);
	}
	return value;
}

static NSDictionary *
phone_info_dictionary(NSBundle *self, SEL command)
{
	NSDictionary *dictionary = original_info_dictionary(self, command);
	if (self == phone_main_bundle && dictionary != nil) {
		id modes = dictionary[@"UIBackgroundModes"];
		NSMutableDictionary *copy = [dictionary mutableCopy];
		copy[@"UIBackgroundModes"] = modes_with_voip(modes);
		return copy;
	}
	return dictionary;
}

static void
install_phone_info_plist_voip(void)
{
	phone_main_bundle = [NSBundle mainBundle];
	Method method = class_getInstanceMethod(NSBundle.class, @selector(objectForInfoDictionaryKey:));
	Method dictionary = class_getInstanceMethod(NSBundle.class, @selector(infoDictionary));
	if (method == NULL || dictionary == NULL) {
		phone_diag(@"NSBundle info plist selectors unavailable");
		return;
	}
	original_object_for_info_key = (void *)method_getImplementation(method);
	original_info_dictionary = (void *)method_getImplementation(dictionary);
	method_setImplementation(method, (IMP)phone_object_for_info_key);
	method_setImplementation(dictionary, (IMP)phone_info_dictionary);
}

/* ---- CallKit provider in MobilePhone: native UI, kernel VoLTE underneath ---- */

@interface HKSystemCall : NSObject <CXProviderDelegate>
- (void)startNumber:(NSString *)number;
- (void)incomingNumber:(NSString *)number;
- (BOOL)hasActiveCall;
- (void)makeProvider;
@end

@implementation HKSystemCall {
	CXProvider *_provider;
	CXCallController *_controller;
	NSUUID *_callID;
	NSString *_number;
	dispatch_source_t _timer;
	CXEndCallAction *_endAction;
	BOOL _submitted, _connected, _incoming, _incomingReported, _ready, _transactionRequested, _waitingReady, _waitingProvider, _everLive;
	NSUInteger _startRetries, _presentAttempts, _providerRebuilds, _transactionSeq;
	UIBackgroundTaskIdentifier _backgroundTask;
	int _presentationToken;
	NSString *_lastState;
}

- (instancetype)init
{
	self = [super init];
	if (!self) {
		return nil;
	}
	_controller = [[CXCallController alloc] init];
	_backgroundTask = UIBackgroundTaskInvalid;
	_presentationToken = -1;
	[self makeProvider];
	return self;
}

- (void)makeProvider
{
	CXProviderConfiguration *config = [[CXProviderConfiguration alloc] init];
	config.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	config.maximumCallGroups = 1;
	config.maximumCallsPerCallGroup = 1;
	_provider = [[CXProvider alloc] initWithConfiguration:config];
	[_provider setDelegate:self queue:dispatch_get_main_queue()];
}

- (void)clearCall
{
	if (_presentationToken != -1) {
		notify_cancel(_presentationToken);
		_presentationToken = -1;
	}
	if (_timer) {
		dispatch_source_cancel(_timer);
		_timer = nil;
	}
	if (_backgroundTask != UIBackgroundTaskInvalid) {
		[UIApplication.sharedApplication endBackgroundTask:_backgroundTask];
		_backgroundTask = UIBackgroundTaskInvalid;
	}
	_callID = nil;
	_number = nil;
	_endAction = nil;
	_submitted = _connected = _incoming = _incomingReported = _transactionRequested = _waitingReady = _waitingProvider = _everLive = NO;
	_startRetries = 0;
	_presentAttempts = 0;
	_providerRebuilds = 0;
	_transactionSeq++;
	_lastState = nil;
}

- (BOOL)hasActiveCall
{
	return _callID != nil;
}

- (void)reportIncomingNow
{
	if (!_incoming || _incomingReported || _callID == nil) {
		return;
	}
	_incomingReported = YES;
	CXCallUpdate *update = [[CXCallUpdate alloc] init];
	update.remoteHandle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:_number];
	update.localizedCallerName = _number;
	update.hasVideo = NO;
	update.supportsHolding = NO;
	update.supportsGrouping = NO;
	update.supportsUngrouping = NO;
	update.supportsDTMF = YES;
	if ([update respondsToSelector:@selector(setSupportsAddCall:)]) {
		[update setSupportsAddCall:NO];
	}

	NSUUID *callID = _callID;
	__weak HKSystemCall *weakSelf = self;
	/* diag_start_xudaz */
	phone_diag([NSString stringWithFormat:@"incoming reportNewIncomingCall num=%@ ready=%d", _number, _ready]);
	/* diag_end_xudaz */
	[_provider reportNewIncomingCallWithUUID:callID update:update completion:^(NSError *error) {
		HKSystemCall *strongSelf = weakSelf;
		/* diag_start_xudaz */
		phone_diag([NSString stringWithFormat:@"incoming report completion err=%@", error != nil ? error.description : @"ok"]);
		/* diag_end_xudaz */
		if (strongSelf == nil || ![strongSelf->_callID isEqual:callID]) {
			return;
		}
		if (error != nil) {
			(void)call_command(@"reject");
			[strongSelf clearCall];
			return;
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if ([strongSelf->_callID isEqual:callID] && strongSelf->_endAction == nil) {
				[strongSelf presentCall:callID];
			}
		});
	}];
}

- (void)incomingNumber:(NSString *)number
{
	if (_callID != nil) {
		return;
	}
	if (number == nil || number.length == 0) {
		number = @"unknown";
	}
	if (_provider == nil) {
		[self makeProvider];
	}
	_callID = NSUUID.UUID;
	_number = [number copy];
	_incoming = YES;
	_incomingReported = NO;
	_submitted = YES;
	_connected = NO;
	_everLive = YES;
	[self observePresentationForCall:_callID];

	NSUUID *callID = _callID;
	__weak HKSystemCall *weakSelf = self;
	_backgroundTask = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Incoming call" expirationHandler:^{
		HKSystemCall *strongSelf = weakSelf;
		if (strongSelf != nil && strongSelf->_backgroundTask != UIBackgroundTaskInvalid) {
			[UIApplication.sharedApplication endBackgroundTask:strongSelf->_backgroundTask];
			strongSelf->_backgroundTask = UIBackgroundTaskInvalid;
		}
	}];
	if (_ready) {
		[self reportIncomingNow];
	} else {
		/* diag_start_xudaz */
		phone_diag(@"incoming waiting for providerDidBegin");
		/* diag_end_xudaz */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1000 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			HKSystemCall *strongSelf = weakSelf;
			if (strongSelf != nil && [strongSelf->_callID isEqual:callID] && !strongSelf->_incomingReported) {
				[strongSelf reportIncomingNow];
			}
		});
	}

	_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 4, NSEC_PER_MSEC * 30);
	dispatch_source_set_event_handler(_timer, ^{
		[weakSelf poll];
	});
	dispatch_resume(_timer);
	[self poll];
}

- (void)startNumber:(NSString *)number
{
	if (_callID != nil) {
		if (_submitted || _transactionRequested) {
			phone_diag(@"start ignored: a system call already exists");
			return;
		}
		phone_diag(@"replacing unfinished system call");
		[self clearCall];
	}
	if (!_ready && _providerRebuilds >= 3) {
		_providerRebuilds = 0;
		[self makeProvider];
		phone_diag(@"call provider remade for new call");
	}
	_callID = NSUUID.UUID;
	_number = [number copy];
	[self observePresentationForCall:_callID];
	phone_diag([NSString stringWithFormat:@"start requested providerReady=%d", _ready]);
	[self requestStart];
	NSUUID *callID = _callID;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if ([self->_callID isEqual:callID] && !self->_submitted) {
			char message[128];
			snprintf(message, sizeof(message), "start not submitted after 8s ready=%d tx=%d",
			    self->_ready, self->_transactionRequested);
			phone_diag([NSString stringWithUTF8String:message]);
			[self clearCall];
		}
	});
}

- (void)requestStart
{
	if (!_callID || _transactionRequested || _submitted) {
		return;
	}
	NSUUID *callID = _callID;
	if (!_ready) {
		if (!_waitingProvider) {
			_waitingProvider = YES;
			phone_diag(@"waiting for call provider");
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if ([self->_callID isEqual:callID] && !self->_submitted && !self->_transactionRequested && !self->_ready) {
				[self requestStart];
			}
		});
		return;
	}
	_waitingProvider = NO;
	if (!ims_ready()) {
		if (!_waitingReady) {
			_waitingReady = YES;
			phone_diag(@"waiting for IMS ready before start transaction");
		}
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if ([self->_callID isEqual:callID] && !self->_submitted && !self->_transactionRequested) {
				[self requestStart];
			}
		});
		return;
	}
	_waitingReady = NO;
	_transactionRequested = YES;
	_transactionSeq++;
	NSUInteger seq = _transactionSeq;
	CXHandle *handle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:_number];
	CXStartCallAction *action = [[CXStartCallAction alloc] initWithCallUUID:callID handle:handle];
	CXTransaction *transaction = [[CXTransaction alloc] initWithAction:action];
	[_controller requestTransaction:transaction completion:^(NSError *error) {
		dispatch_async(dispatch_get_main_queue(), ^{
			if (![self->_callID isEqual:callID] || self->_submitted || seq != self->_transactionSeq) {
				return;
			}
			if (error == nil) {
				phone_diag(@"start transaction accepted");
				return;
			}
			char message[192];
			snprintf(message, sizeof(message), "start transaction rejected domain=%s code=%ld",
			    error.domain.UTF8String ?: "-", (long)error.code);
			phone_diag([NSString stringWithUTF8String:message]);
			if ([error.domain isEqualToString:CXErrorDomainRequestTransaction] &&
			    error.code == CXErrorCodeRequestTransactionErrorMaximumCallGroupsReached &&
			    self->_startRetries < 3) {
				self->_startRetries++;
				self->_transactionRequested = NO;
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
					if ([self->_callID isEqual:callID] && !self->_submitted) {
						[self requestStart];
					}
				});
				return;
			}
			[self clearCall];
		});
	}];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if ([self->_callID isEqual:callID] && !self->_submitted && seq == self->_transactionSeq) {
			phone_diag(@"system call transaction timed out");
			[self clearCall];
		}
	});
}

- (void)observePresentationForCall:(NSUUID *)callID
{
	NSString *acknowledgement = [incall_ack_prefix stringByAppendingString:callID.UUIDString];
	__weak HKSystemCall *weakSelf = self;
	if (notify_register_dispatch(acknowledgement.UTF8String, &_presentationToken, dispatch_get_main_queue(),
	    ^(int token) {
		HKSystemCall *strongSelf = weakSelf;
		if (strongSelf == nil || strongSelf->_presentationToken != token ||
		    ![strongSelf->_callID isEqual:callID]) {
			return;
		}
		phone_diag(@"native call view appeared");
	}) != NOTIFY_STATUS_OK) {
		_presentationToken = -1;
	}
}

- (void)presentCall:(NSUUID *)callID
{
	if (![_callID isEqual:callID] || _endAction != nil || _presentAttempts >= 5) {
		return;
	}
	if (access("/redwood/bin/callservicesd", X_OK) != 0) {
		return;
	}
	_presentAttempts++;
	FBSOpenApplicationService *service = [FBSOpenApplicationService serviceWithDefaultShellEndpoint];
	NSURL *url = [NSURL URLWithString:@"facetime://?showInCallUI=1"];
	FBSOpenApplicationOptions *options = [FBSOpenApplicationOptions optionsWithDictionary:@{
		FBSOpenApplicationOptionKeyPayloadURL: url,
	}];
	if (service == nil) {
		phone_diag(@"InCallService launch unavailable: no FBSOpenApplicationService");
		return;
	}
	[service openApplication:@"com.apple.InCallService" withOptions:options completion:^(__unused id process, NSError *error) {
		char message[192];
		snprintf(message, sizeof(message), "InCallService launch error=%s code=%ld",
		    error != nil ? (error.domain.UTF8String ?: "-") : "none", (long)(error != nil ? error.code : 0));
		phone_diag([NSString stringWithUTF8String:message]);
	}];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if ([self->_callID isEqual:callID] && self->_endAction == nil) {
			[self presentCall:callID];
		}
	});
}

- (void)providerDidBegin:(__unused CXProvider *)provider
{
	_ready = YES;
	_waitingProvider = NO;
	phone_diag(@"system call provider ready");
	if (_callID != nil && _incoming && !_incomingReported) {
		[self reportIncomingNow];
		return;
	}
	if (_callID != nil && !_submitted && !_transactionRequested) {
		[self requestStart];
	}
}

- (void)providerDidReset:(__unused CXProvider *)provider
{
	BOOL pending = (_callID != nil);
	char message[160];
	snprintf(message, sizeof(message), "system call provider reset submitted=%d pending=%d rebuilds=%lu",
	    _submitted, pending, (unsigned long)_providerRebuilds);
	phone_diag([NSString stringWithUTF8String:message]);
	_ready = NO;
	_waitingProvider = NO;
	if (_submitted) {
		(void)call_command(@"hangup");
		[self clearCall];
		return;
	}
	if (_providerRebuilds < 3) {
		_providerRebuilds++;
		_transactionRequested = NO;
		_waitingReady = NO;
		_transactionSeq++;
		[self makeProvider];
		phone_diag(@"call provider recreated after reset");
		if (pending) {
			NSUUID *callID = _callID;
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				if ([self->_callID isEqual:callID] && !self->_submitted && !self->_transactionRequested) {
					[self requestStart];
				}
			});
		}
		return;
	}
	phone_diag(@"call provider reset repeatedly");
	[self clearCall];
}

- (void)provider:(CXProvider *)provider performStartCallAction:(CXStartCallAction *)action
{
	if (![_callID isEqual:action.callUUID] || _submitted || ![_number isEqualToString:action.handle.value]) {
		phone_diag(@"start action rejected: state mismatch");
		[action fail];
		return;
	}
	int error = call_command([@"dial " stringByAppendingString:_number]);
	char message[128];
	snprintf(message, sizeof(message), "dial errno=%d", error);
	phone_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[action fail];
		[self clearCall];
		return;
	}
	_submitted = YES;
	__weak HKSystemCall *weakSelf = self;
	_backgroundTask = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Cellular call" expirationHandler:^{
		HKSystemCall *strongSelf = weakSelf;
		if (strongSelf == nil) {
			return;
		}
		if (strongSelf->_submitted) {
			(void)call_command(@"hangup");
		}
		if (strongSelf->_backgroundTask != UIBackgroundTaskInvalid) {
			[UIApplication.sharedApplication endBackgroundTask:strongSelf->_backgroundTask];
			strongSelf->_backgroundTask = UIBackgroundTaskInvalid;
		}
	}];
	[action fulfill];
	[provider reportOutgoingCallWithUUID:_callID startedConnectingAtDate:NSDate.date];
	CXCallUpdate *update = [[CXCallUpdate alloc] init];
	update.remoteHandle = action.handle;
	update.supportsHolding = NO;
	update.supportsGrouping = NO;
	update.supportsUngrouping = NO;
	update.supportsDTMF = YES;
	if ([update respondsToSelector:@selector(setSupportsAddCall:)]) {
		[update setSupportsAddCall:NO];
	}
	[provider reportCallWithUUID:_callID updated:update];
	phone_diag(@"system call started connecting dtmf=1");
	_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 4, NSEC_PER_MSEC * 30);
	dispatch_source_set_event_handler(_timer, ^{
		[weakSelf poll];
	});
	dispatch_resume(_timer);
	NSUUID *callID = _callID;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		if ([self->_callID isEqual:callID] && self->_endAction == nil) {
			[self presentCall:callID];
		}
	});
	[self poll];
}

- (void)poll
{
	if (!_submitted || _callID == nil) {
		return;
	}
	NSString *line = call_status_line();
	if (line == nil) {
		return;
	}
	NSString *state = field_of(line, @"state");
	NSString *last = field_of(line, @"last");
	NSString *muted = field_of(line, @"muted");

	if (![state isEqualToString:_lastState]) {
		char message[160];
		snprintf(message, sizeof(message), "call state %s -> %s last=%s muted=%s",
		    _lastState != nil ? _lastState.UTF8String : "-", state.UTF8String, last.UTF8String, muted.UTF8String);
		phone_diag([NSString stringWithUTF8String:message]);
		_lastState = [state copy];
	}
	BOOL active = [state isEqualToString:@"active"];
	BOOL live = active || [state isEqualToString:@"dialing"] || [state isEqualToString:@"early"] ||
	    [state isEqualToString:@"incoming"] || [state isEqualToString:@"ending"];
	if (live) {
		_everLive = YES;
	}
	if (active && !_connected) {
		_connected = YES;
		if (!_incoming) {
			[_provider reportOutgoingCallWithUUID:_callID connectedAtDate:NSDate.date];
		}
		phone_diag(@"system call connected");
		NSUUID *callID = _callID;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			if ([self->_callID isEqual:callID] && self->_endAction == nil) {
				[self presentCall:callID];
			}
		});
	}
	BOOL finished = [state isEqualToString:@"ended"] || [state isEqualToString:@"failed"] ||
	    ([state isEqualToString:@"idle"] && _everLive);
	if (!finished) {
		return;
	}
	BOOL ended = ![state isEqualToString:@"failed"];
	if (_endAction != nil) {
		if (ended) {
			[_endAction fulfill];
		} else {
			[_endAction fail];
		}
	}
	if (_endAction == nil || !ended) {
		[_provider reportCallWithUUID:_callID endedAtDate:NSDate.date
		    reason:ended ? CXCallEndedReasonRemoteEnded : CXCallEndedReasonFailed];
	}
	phone_diag(ended ? @"system call finished: ended" : @"system call finished: failed");
	[self clearCall];
}

- (void)provider:(__unused CXProvider *)provider performAnswerCallAction:(CXAnswerCallAction *)action
{
	if (![_callID isEqual:action.callUUID] || !_incoming || _connected || _endAction != nil) {
		[action fail];
		return;
	}
	int error = call_command(@"answer");
	if (error != 0) {
		[action fail];
		return;
	}
	_connected = YES;
	[action fulfill];
	[self poll];
}

- (void)provider:(__unused CXProvider *)provider performEndCallAction:(CXEndCallAction *)action
{
	if (![_callID isEqual:action.callUUID] || !_submitted || _endAction != nil) {
		phone_diag(@"end action rejected: state mismatch");
		[action fail];
		return;
	}
	_endAction = action;
	int error = call_command((_incoming && !_connected) ? @"reject" : @"hangup");
	char message[96];
	snprintf(message, sizeof(message), "end action %s errno=%d", (_incoming && !_connected) ? "reject" : "hangup", error);
	phone_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[_endAction fail];
		_endAction = nil;
		return;
	}
	[self poll];
}

- (void)provider:(__unused CXProvider *)provider performSetMutedCallAction:(CXSetMutedCallAction *)action
{
	if (!_submitted || ![_callID isEqual:action.callUUID] || _endAction != nil) {
		phone_diag(@"mute action rejected: state mismatch");
		[action fail];
		return;
	}
	int error = call_command(action.isMuted ? @"mute 1" : @"mute 0");
	char message[96];
	snprintf(message, sizeof(message), "mute action %d errno=%d", action.isMuted ? 1 : 0, error);
	phone_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[action fail];
	} else {
		[action fulfill];
	}
}

- (void)provider:(__unused CXProvider *)provider performPlayDTMFCallAction:(CXPlayDTMFCallAction *)action
{
	if (!_submitted || ![_callID isEqual:action.callUUID] || _endAction != nil) {
		phone_diag(@"dtmf action rejected: state mismatch");
		[action fail];
		return;
	}
	BOOL ok = YES;
	int error = 0;
	NSUInteger forwarded = 0;

	for (NSUInteger i = 0; i < action.digits.length; i++) {
		unichar c = [action.digits characterAtIndex:i];

		if (!((c >= '0' && c <= '9') || c == '*' || c == '#')) {
			continue;
		}
		char cmd[16];
		snprintf(cmd, sizeof(cmd), "dtmf %c", (char)c);
		error = call_command([NSString stringWithUTF8String:cmd]);
		if (error != 0) {
			ok = NO;
			break;
		}
		forwarded++;
	}
	char message[128];
	snprintf(message, sizeof(message), "dtmf action forwarded=%lu errno=%d",
	    (unsigned long)forwarded, error);
	phone_diag([NSString stringWithUTF8String:message]);
	if (ok) {
		[action fulfill];
	} else {
		[action fail];
	}
}

- (void)provider:(__unused CXProvider *)provider timedOutPerformingAction:(CXAction *)action
{
	char message[160];
	snprintf(message, sizeof(message), "action timed out class=%s", NSStringFromClass([action class]).UTF8String);
	phone_diag([NSString stringWithUTF8String:message]);
	if (action == _endAction) {
		_endAction = nil;
	}
}
@end

static HKSystemCall *system_call(void)
{
	if (access("/redwood/bin/callservicesd", X_OK) != 0) {
		return nil;
	}
	static HKSystemCall *bridge;
	if (bridge == nil) {
		bridge = [[HKSystemCall alloc] init];
	}
	return bridge;
}

/* ---- InCallService hooks: keep the native full-screen call page for this provider ---- */

static void (*original_audio_call_view_appeared)(id, SEL, BOOL);
static void (*original_request_call_presentation)(ICSApplicationDelegate *, SEL, TUProxyCall *, id, BOOL);
static BOOL (*original_present_dismissed)(ICSApplicationDelegate *, SEL, TUProxyCall *);
static BOOL (*original_auto_punch_out)(TUCallCenter *, SEL);
static BOOL (*original_activate_provider)(TUCallCenter *, SEL, TUProxyCall *);

static BOOL
owns_phone_call(TUProxyCall *call)
{
	id provider = [call provider];
	return [[provider bundleIdentifier] isEqualToString:@"com.apple.mobilephone"];
}

static BOOL
auto_punch_out(TUCallCenter *center, SEL command)
{
	BOOL open = original_auto_punch_out(center, command);
	if (open && owns_phone_call([center frontmostAudioOrVideoCall])) {
		phone_diag(@"retained the system call page instead of opening Phone");
		return NO;
	}
	return open;
}

static BOOL
activate_provider(TUCallCenter *center, SEL command, TUProxyCall *call)
{
	BOOL open = original_activate_provider(center, command, call);
	if (open && owns_phone_call(call)) {
		phone_diag(@"Phone provider is already active");
		return NO;
	}
	return open;
}

static BOOL
present_dismissed(ICSApplicationDelegate *delegate, SEL command, TUProxyCall *call)
{
	if (owns_phone_call(call)) {
		return NO;
	}
	return original_present_dismissed(delegate, command, call);
}

static BOOL
present_full_screen_call(ICSApplicationDelegate *delegate, TUProxyCall *call)
{
	SBSInCallPresentationConfiguration *configuration = [delegate configurationForCall:call];
	if (![configuration respondsToSelector:@selector(setUserInitiated:)]) {
		return NO;
	}
	[configuration setPreferredPresentationMode:fullscreen_call_mode];
	[configuration setUserInitiated:YES];
	[delegate performPresentationWithConfiguration:configuration forSceneType:0];
	phone_diag(@"requested a full-screen call scene");
	return YES;
}

static void
request_call_presentation(ICSApplicationDelegate *delegate, SEL command, TUProxyCall *call,
    id dialRequest, BOOL tappedPill)
{
	if (tappedPill && owns_phone_call(call)) {
		SBSUIInCallWindowScene *scene = [delegate currentInCallScene];
		if ([scene respondsToSelector:@selector(requestTransitionToPresentationMode:isUserInitiated:)]) {
			if ([scene presentationMode] != fullscreen_call_mode ||
			    scene.activationState != UISceneActivationStateForegroundActive) {
				[scene requestTransitionToPresentationMode:fullscreen_call_mode isUserInitiated:YES];
				phone_diag(@"requested transition to the full-screen call page");
				NSString *callUUID = [call callUUID];
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
					TUCallCenter *center = [NSClassFromString(@"TUCallCenter") sharedInstance];
					TUProxyCall *current = [center frontmostAudioOrVideoCall];
					SBSUIInCallWindowScene *currentScene = [delegate currentInCallScene];
					if ([[current callUUID] isEqualToString:callUUID] &&
					    ([currentScene presentationMode] != fullscreen_call_mode ||
					     currentScene.activationState != UISceneActivationStateForegroundActive)) {
						present_full_screen_call(delegate, current);
					}
				});
			}
			return;
		}
		if (present_full_screen_call(delegate, call)) {
			return;
		}
	}
	original_request_call_presentation(delegate, command, call, dialRequest, tappedPill);
}

static BOOL
acknowledge_full_screen_call(UIViewController *controller, NSUUID *uuid)
{
	Class inCallScene = NSClassFromString(@"SBSUIInCallWindowScene");
	UIWindow *window = controller.viewIfLoaded.window;
	SBSUIInCallWindowScene *scene = (id)window.windowScene;

	if (window != nil && !window.hidden && [scene isKindOfClass:inCallScene] &&
	    [scene presentationMode] == fullscreen_call_mode &&
	    scene.activationState == UISceneActivationStateForegroundActive) {
		static NSString *acknowledged;
		if (acknowledged == nil || ![acknowledged isEqualToString:uuid.UUIDString]) {
			acknowledged = [uuid.UUIDString copy];
			NSString *name = [incall_ack_prefix stringByAppendingString:uuid.UUIDString];
			notify_post(name.UTF8String);
			phone_diag(@"full-screen audio call is active");
		}
		return YES;
	}
	return NO;
}

static void
verify_audio_call_view(UIViewController *controller)
{
	TUCallCenter *center = [NSClassFromString(@"TUCallCenter") sharedInstance];
	TUProxyCall *call = [center frontmostAudioOrVideoCall];
	if (!owns_phone_call(call)) {
		return;
	}
	id identifier = [call callUUID];
	NSUUID *uuid = [identifier isKindOfClass:NSString.class] ? [[NSUUID alloc] initWithUUIDString:identifier] : nil;
	if (!uuid || acknowledge_full_screen_call(controller, uuid)) {
		return;
	}
	__block BOOL shown = NO;
	for (int step = 1; step <= 4; step++) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, step * NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
			TUProxyCall *foreground = [center frontmostAudioOrVideoCall];
			if (!shown && [[foreground callUUID] isEqual:identifier]) {
				shown = acknowledge_full_screen_call(controller, uuid);
			}
		});
	}
}

static __weak UIViewController *audio_call_view;

static void
audio_call_view_appeared(UIViewController *controller, SEL command, BOOL animated)
{
	original_audio_call_view_appeared(controller, command, animated);
	audio_call_view = controller;
	verify_audio_call_view(controller);
}

__attribute__((constructor)) static void
install_incall_hooks(void)
{
	const char *name = getprogname();

	if (name == NULL || strcmp(name, "InCallService") != 0) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		if (access("/redwood/bin/callservicesd", X_OK) != 0) {
			phone_diag(@"callservicesd missing: native call UI hooks skipped");
			return;
		}
		Class cls;
		SEL selector;
		Method method;
		BOOL punch = NO, activate = NO, dismiss = NO, present = NO, view = NO;

		cls = NSClassFromString(@"TUCallCenter");
		selector = sel_registerName("autoPunchOutBehaviorRequiredForCurrentCalls");
		method = cls ? class_getInstanceMethod(cls, selector) : NULL;
		if (method && method_getNumberOfArguments(method) == 2) {
			original_auto_punch_out = (void *)method_getImplementation(method);
			class_replaceMethod(cls, selector, (IMP)auto_punch_out, method_getTypeEncoding(method));
			punch = YES;
		}
		selector = sel_registerName("shouldActivateProviderInBackgroundForCall:");
		method = cls ? class_getInstanceMethod(cls, selector) : NULL;
		if (method && method_getNumberOfArguments(method) == 3) {
			original_activate_provider = (void *)method_getImplementation(method);
			class_replaceMethod(cls, selector, (IMP)activate_provider, method_getTypeEncoding(method));
			activate = YES;
		}

		cls = NSClassFromString(@"PHAudioCallViewController");
		selector = @selector(viewDidAppear:);
		method = cls ? class_getInstanceMethod(cls, selector) : NULL;
		if (method && method_getNumberOfArguments(method) == 3) {
			original_audio_call_view_appeared = (void *)method_getImplementation(method);
			class_replaceMethod(cls, selector, (IMP)audio_call_view_appeared, method_getTypeEncoding(method));
			[NSNotificationCenter.defaultCenter addObserverForName:UISceneDidActivateNotification
			    object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *notification) {
				UIViewController *controller = audio_call_view;
				if (controller && controller.viewIfLoaded.window.windowScene == notification.object) {
					verify_audio_call_view(controller);
				}
			}];
			view = YES;
		}

		cls = NSClassFromString(@"ICSApplicationDelegate");
		selector = sel_registerName("shouldPresentDismissedForCall:");
		method = cls ? class_getInstanceMethod(cls, selector) : NULL;
		if (method && method_getNumberOfArguments(method) == 3) {
			original_present_dismissed = (void *)method_getImplementation(method);
			class_replaceMethod(cls, selector, (IMP)present_dismissed, method_getTypeEncoding(method));
			dismiss = YES;
		}
		selector = sel_registerName("requestSpringBoardPresentationForCall:dialRequest:tappedPill:");
		method = cls ? class_getInstanceMethod(cls, selector) : NULL;
		if (method && method_getNumberOfArguments(method) == 5) {
			original_request_call_presentation = (void *)method_getImplementation(method);
			class_replaceMethod(cls, selector, (IMP)request_call_presentation, method_getTypeEncoding(method));
			present = YES;
		}
		phone_diag([NSString stringWithFormat:@"native call UI hooks installed punch=%d activate=%d dismiss=%d present=%d view=%d",
		    punch, activate, dismiss, present, view]);
	});
}

/* ---- MobilePhone: keypad call button to CallKit ---- */

static void (*original_dial)(UIViewController *, SEL, UIControl *);
static void (*original_update)(UIViewController *, SEL, id);

static void
keypad_dial(UIViewController *controller, SEL cmd, UIControl *sender)
{
	id dialer = [controller dialerView];
	id callButton = [dialer callButton];

	if (!sender || sender != callButton) {
		phone_diag(@"dial bypass: sender");
		original_dial(controller, cmd, sender);
		return;
	}
	if (!controller.viewIfLoaded.window) {
		phone_diag(@"dial bypass: no window");
		original_dial(controller, cmd, sender);
		return;
	}
	id lcd = [dialer lcdView];
	NSString *number = [lcd respondsToSelector:@selector(text)] ? dialable_number([lcd text]) : nil;

	if (number == nil) {
		phone_diag(@"dial bypass: no number");
		original_dial(controller, cmd, sender);
		return;
	}
	HKSystemCall *bridge = system_call();
	if (bridge == nil) {
		phone_diag(@"dial bypass: callservicesd unavailable");
		original_dial(controller, cmd, sender);
		return;
	}
	phone_diag(@"native call button tapped");
	[bridge startNumber:number];
}

static void
keypad_update(UIViewController *controller, SEL cmd, id event)
{
	original_update(controller, cmd, event);
	id dialer = [controller dialerView];
	id lcd = [dialer lcdView];

	if ([lcd respondsToSelector:@selector(text)] && dialable_number([lcd text]) != nil) {
		UIControl *button = [dialer callButton];

		button.enabled = YES;
	}
}

static BOOL
phone_has_visual_voicemail(__unused id phone, __unused SEL command)
{
	return NO;
}

__attribute__((constructor)) static void
install_phone_keypad(void)
{
	if (strcmp(getprogname(), "MobilePhone") != 0) {
		return;
	}
	install_phone_info_plist_voip();
	if (access("/redwood/bin/callservicesd", X_OK) == 0) {
		/* Install before UIApplicationMain builds the tab bar, as UMI does. */
		Class phone = objc_lookUpClass("MobilePhoneApplication");
		SEL showsVoicemail = sel_registerName("showsPhoneVoicemail");
		Method method = phone ? class_getInstanceMethod(phone, showsVoicemail) : NULL;
		if (method && method_getNumberOfArguments(method) == 2) {
			class_replaceMethod(phone, showsVoicemail, (IMP)phone_has_visual_voicemail,
			    method_getTypeEncoding(method));
			phone_diag(@"visual voicemail unavailable");
		}
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		NSArray *modes = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"UIBackgroundModes"];
		BOOL voip = [modes isKindOfClass:NSArray.class] && [modes containsObject:@"voip"];
		phone_diag([NSString stringWithFormat:@"callservicesd=%d voip_mode=%d",
		    access("/redwood/bin/callservicesd", X_OK) == 0, voip]);
		Class dialer = NSClassFromString(@"DialerController");
		SEL call = sel_registerName("_callButtonPressed:");
		SEL update = sel_registerName("_updateCallButtonEnabledState:");
		Method callMethod = dialer ? class_getInstanceMethod(dialer, call) : NULL;
		Method updateMethod = dialer ? class_getInstanceMethod(dialer, update) : NULL;

		if (!callMethod || !updateMethod || method_getNumberOfArguments(callMethod) != 3 ||
		    method_getNumberOfArguments(updateMethod) != 3) {
			phone_diag(@"native call button selectors unavailable");
			return;
		}
		original_dial = (void *)method_getImplementation(callMethod);
		original_update = (void *)method_getImplementation(updateMethod);
		class_replaceMethod(dialer, call, (IMP)keypad_dial, method_getTypeEncoding(callMethod));
		class_replaceMethod(dialer, update, (IMP)keypad_update, method_getTypeEncoding(updateMethod));
		phone_diag(@"native call button installed (CallKit)");
	});

	/* Poll & listen for incoming VoLTE calls so CallKit rings whether MobilePhone was just woken or already running. */
	static dispatch_source_t incoming_timer;
	static int incoming_token = -1;
	void (^check_incoming)(void) = ^{
		NSString *line = call_status_line();
		if (line == nil) {
			return;
		}
		NSString *state = field_of(line, @"state");
		if (![state isEqualToString:@"incoming"]) {
			return;
		}
		HKSystemCall *bridge = system_call();
		if (bridge == nil || [bridge hasActiveCall]) {
			return;
		}
		NSString *num = field_of(line, @"number");
		/* diag_start_xudaz */
		phone_diag([NSString stringWithFormat:@"incoming detected in MobilePhone num=%@", num]);
		/* diag_end_xudaz */
		[bridge incomingNumber:num];
	};
	notify_register_dispatch("com.hakios.phone.incoming", &incoming_token, dispatch_get_main_queue(), ^(__unused int t) {
		check_incoming();
	});
	incoming_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(incoming_timer, dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC),
	    NSEC_PER_SEC / 2, NSEC_PER_MSEC * 50);
	dispatch_source_set_event_handler(incoming_timer, check_incoming);
	dispatch_resume(incoming_timer);
}
