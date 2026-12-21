/*
 * libhakios.im.dylib: the SMS over IMS bridge inside imagent, so that the stock Messages app
 * (iOS 16.5, 20F66) sends and receives ordinary SMS through the kernel's IMS stack.
 *
 * Only imagent loads it (etc/inject.conf). The private selectors and the plain SMS object
 * shape are those of 20F66 (the interfaces verified for iOS 16.5).
 *
 *  - Sending: imagent's SMSServiceSession sends through CTMessageCenter's
 *    -sendSMS:withMoreToFollow:trackingID:. This bridge takes plain text sends, encodes the
 *    text with sms_pdu.c (GSM 7-bit/ext or UCS-2, multipart UDH), and submits each part through
 *    kern.hakios.cp.ims.sms_tx. Each part waits for the network's RP-ACK (ack:<ref>) or an error
 *    (err:<code>:<ref>) from kern.hakios.cp.ims.sms_rx, then the original result callback tells
 *    Messages whether it was sent.
 *
 *  - Receiving: the timer drains kern.hakios.cp.ims.sms_rx. An incoming SMS-DELIVER TPDU is
 *    decoded with sms_pdu.c, multipart parts are joined when complete, and the message is handed
 *    to imagent's -[SMSServiceSession _processReceivedSMSMessage:storageContext:withCompletionBlock:]
 *    as a plain SMS object, which stores it and updates the conversation.
 *
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "sms_pdu.h"

/* Selectors verified against 20F66; resolved only in imagent, after its SMS service has loaded. */
@interface NSObject (HakiSMSPrivate)
+ (id)sharedAccountController;
- (id)anySessionForServiceName:(NSString *)name;
- (void)_processReceivedSMSMessage:(id)message storageContext:(id)context
               withCompletionBlock:(void (^)(BOOL, NSError *))completion;
- (void)_processSMSOrSMSMessageSentWithContext:(id)context success:(BOOL)success
    messageID:(uint32_t)messageID err1:(NSInteger)err1 err2:(NSInteger)err2 isSMS:(BOOL)isSMS;
+ (id)contextWithSlot:(NSInteger)slot;
- (void)setIsSimPresent:(BOOL)present;
- (void)setIsSimGood:(BOOL)good;
- (void)setUserDefaultVoice:(NSNumber *)preferred;
- (void)setUserDataPreferred:(NSNumber *)preferred;
- (void)setSubscriptions:(NSArray *)subscriptions;
- (NSArray *)subscriptions;
- (id)initWithSubscriptionInfo:(id)info;
- (uint32_t)messageId;
- (NSArray *)recipients;
- (NSArray *)items;
- (NSString *)digits;
- (NSString *)canonicalFormat;
- (NSString *)contentType;
- (NSData *)data;
@end

/* ---- the kernel's SMS interface (kern.hakios.cp.ims) ---------------------------------------------------- */

static BOOL
ims_ready(void)
{
	char status[512];
	size_t len = sizeof(status);

	if (sysctlbyname("kern.hakios.cp.ims.status", status, &len, NULL, 0) != 0 || len == 0) {
		return NO;
	}
	status[len < sizeof(status) ? len : sizeof(status) - 1] = 0;
	return strstr(status, "ready=1") != NULL;
}

/* One pending event (tpdu:<hex>, ack:<ref>, err:<code>:<ref>); YES when one was read and consumed. */
static BOOL
ims_rx_event(char *ev, size_t cap)
{
	size_t len = cap;

	if (sysctlbyname("kern.hakios.cp.ims.sms_rx", ev, &len, NULL, 0) != 0 || len == 0) {
		return NO;
	}
	ev[len < cap ? len : cap - 1] = 0;
	return ev[0] != 0;
}

static int
ims_hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

/* ---- the plain SMS objects SMSServiceSession consumes ---------------------------------------------------- */

@interface HakiPlainSMSPart : NSObject
@property(nonatomic, copy) NSString *plainTextContentBody;
@end

@implementation HakiPlainSMSPart
- (NSString *)contentType { return @"text/plain"; }
- (NSString *)contentId { return nil; }
- (NSString *)contentLocation { return nil; }
- (id)content { return self; }
- (NSUInteger)type { return 0; }
- (id)plain { return self; }
@end

@interface HakiPlainSMS : NSObject
@property(nonatomic, copy) NSString *sender;
@property(nonatomic, copy) NSString *countryCode;
@property(nonatomic, copy) NSString *GUID;
@property(nonatomic, copy) NSDate *date;
@property(nonatomic, copy) NSArray *items;
@end

@implementation HakiPlainSMS
- (NSInteger)type { return 1; }
- (NSArray *)recipients { return @[]; }
- (NSNumber *)version { return @1; }
- (NSString *)serviceCenter { return nil; }
- (NSString *)subject { return nil; }
- (NSString *)originatedDeviceEmail { return nil; }
- (NSString *)originatedDeviceNumber { return nil; }
- (NSString *)originatedDeviceSIM { return nil; }
- (NSInteger)replaceMessage { return 0; }
- (BOOL)trackMessage { return NO; }
- (BOOL)has_sendEnabled { return NO; }
- (BOOL)sendEnabled { return NO; }
- (BOOL)has_iMessageCapability { return NO; }
- (NSInteger)iMessageCapability { return 0; }
- (BOOL)has_spamCategory { return NO; }
- (NSInteger)spamCategory { return 0; }
- (BOOL)has_trackMessage { return NO; }
- (BOOL)has_replaceMessage { return NO; }
@end

@interface HakiSMSParts : NSObject
@property(nonatomic) NSTimeInterval expires;
@property(nonatomic, copy) NSString *stamp;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, NSString *> *parts;
@end

@implementation HakiSMSParts
@end

@interface HakiSMSPending : NSObject
@property(nonatomic, strong) HakiPlainSMS *sms;
@property(nonatomic, copy) NSString *sender;
@end

@implementation HakiSMSPending
@end

/* ---- sending: CTMessageCenter -sendSMS:withMoreToFollow:trackingID: ------------------------------------ */

typedef struct {
	int domain, error;
} HakiSMSError;

@interface HakiSMSOutgoing : NSObject {
@public
	struct sms_encoded encoded;
}
@property(nonatomic) uint32_t messageID;
@property(nonatomic) NSUInteger part;
@property(nonatomic) BOOL inflight;
@property(nonatomic) NSTimeInterval inflightAt;
@property(nonatomic, copy) NSString *number;
@property(nonatomic, strong) id session;
@end

@implementation HakiSMSOutgoing
@end

static HakiSMSError (*original_send_sms)(id, SEL, id, BOOL, uint32_t *);
static id (*original_subscription_info)(id, SEL, NSError **);
static BOOL (*original_local_sms)(id, SEL);
static NSMutableArray<HakiSMSOutgoing *> *outgoing;
static NSMutableArray<HakiSMSPending *> *deliver_queue;
static BOOL deliver_busy;
static NSMutableDictionary<NSString *, HakiSMSParts *> *multipart_groups;

static void
ims_send_result(id session, uint32_t messageID, int error)
{
	if (session != nil &&
	    [session respondsToSelector:@selector(_processSMSOrSMSMessageSentWithContext:success:messageID:err1:err2:isSMS:)]) {
		[session _processSMSOrSMSMessageSentWithContext:nil success:(error == 0) messageID:messageID
		    err1:(error != 0 ? 1 : 0) err2:(NSInteger)error isSMS:YES];
	}
}

static void
ims_send_poll(id session)
{
	HakiSMSOutgoing *item;
	char hex[2 * SMS_MAX_PDU + 1];
	static const char digits[] = "0123456789abcdef";
	const struct sms_part *part;
	int err;

	if (outgoing.count == 0) {
		return;
	}
	item = outgoing.firstObject;
	if (session != nil) {
		item.session = session;
	}
	if (item.inflight) {
		if ([NSDate timeIntervalSinceReferenceDate] - item.inflightAt > 45.0) {
			[outgoing removeObjectAtIndex:0];
			ims_send_result(item.session, item.messageID, ETIMEDOUT);
		}
		return;
	}
	if (item.part >= item->encoded.count) {
		[outgoing removeObjectAtIndex:0];
		ims_send_result(item.session, item.messageID, 0);
		return;
	}
	if (!ims_ready()) {
		return;
	}
	part = &item->encoded.parts[item.part];
	for (size_t i = 0; i < part->len; i++) {
		hex[2 * i] = digits[part->data[i] >> 4];
		hex[2 * i + 1] = digits[part->data[i] & 15];
	}
	hex[2 * part->len] = 0;
	if (sysctlbyname("kern.hakios.cp.ims.sms_tx", NULL, NULL, hex, strlen(hex)) != 0) {
		err = errno;
		if (err == EAGAIN) {
			return;
		}
		[outgoing removeObjectAtIndex:0];
		ims_send_result(item.session, item.messageID, err != 0 ? err : EIO);
		return;
	}
	item.inflight = YES;
	item.inflightAt = [NSDate timeIntervalSinceReferenceDate];
}

static void
ims_tx_event(BOOL ok, int code)
{
	HakiSMSOutgoing *item;

	if (outgoing.count == 0) {
		return;
	}
	item = outgoing.firstObject;
	if (!item.inflight) {
		return;
	}
	item.inflight = NO;
	if (ok) {
		item.part++;
	} else {
		[outgoing removeObjectAtIndex:0];
		ims_send_result(item.session, item.messageID, code > 0 ? code : EIO);
	}
}

static HakiSMSError
ims_send_sms(id center, SEL selector, id message, BOOL more, uint32_t *tracking)
{
	uint32_t messageID = [message messageId];
	NSArray *recipients, *parts;
	id recipient, part;
	NSString *contentType, *number, *canonical, *body;
	NSData *data;
	HakiSMSOutgoing *item;

	if (messageID == UINT32_MAX) {
		return original_send_sms(center, selector, message, more, tracking);
	}
	recipients = [message recipients];
	parts = [message items];
	recipient = recipients.firstObject;
	part = parts.firstObject;
	contentType = [part respondsToSelector:@selector(contentType)] ? [part contentType] : nil;
	if (recipients.count != 1 || parts.count != 1 || ![recipient respondsToSelector:@selector(digits)] ||
	    contentType == nil || [contentType caseInsensitiveCompare:@"text/plain"] != NSOrderedSame) {
		return original_send_sms(center, selector, message, more, tracking);
	}
	number = [recipient digits];
	canonical = [recipient respondsToSelector:@selector(canonicalFormat)] ? [recipient canonicalFormat] : nil;
	if ([canonical hasPrefix:@"+"]) {
		number = canonical;
	}
	number = [[number componentsSeparatedByCharactersInSet:
	    [NSCharacterSet characterSetWithCharactersInString:@" -().\u00a0"]] componentsJoinedByString:@""];
	data = [part respondsToSelector:@selector(data)] ? [part data] : nil;
	body = data.length != 0 ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
	if (number.length == 0 || body.length == 0) {
		return (HakiSMSError){ 1, EINVAL };
	}
	item = [[HakiSMSOutgoing alloc] init];
	memset(&item->encoded, 0, sizeof(item->encoded));
	if (!sms_encode_utf8(number.UTF8String, body.UTF8String, 0, (uint8_t)arc4random_uniform(256), &item->encoded) ||
	    item->encoded.count == 0) {
		return (HakiSMSError){ 1, EINVAL };
	}
	item.number = number;
	item.messageID = messageID;
	item.part = 0;
	item.inflight = NO;
	if (tracking != NULL) {
		*tracking = messageID;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		id account = [NSClassFromString(@"IMDAccountController") sharedAccountController];
		item.session = [account anySessionForServiceName:@"SMS"];
		if (outgoing == nil) {
			outgoing = [[NSMutableArray alloc] init];
		}
		if (outgoing.count >= 16) {
			ims_send_result(item.session, messageID, EBUSY);
			return;
		}
		[outgoing addObject:item];
		if (outgoing.count == 1) {
			ims_send_poll(item.session);
		}
	});
	return (HakiSMSError){ 0, 0 };
}

/* The subscription and SMS-support fallbacks run only when CommCenter gave imagent none. */
static id
ims_subscription_info(id utility, SEL selector, NSError **error)
{
	id info = original_subscription_info != NULL ? original_subscription_info(utility, selector, error) : nil;
	id context, telephonyInfo, fallback;

	if ([[info subscriptions] count] != 0 || !ims_ready()) {
		return info;
	}
	context = [NSClassFromString(@"CTXPCServiceSubscriptionContext") contextWithSlot:1];
	telephonyInfo = [[NSClassFromString(@"CTXPCServiceSubscriptionInfo") alloc] init];
	if (context == nil || telephonyInfo == nil) {
		return info;
	}
	[context setIsSimPresent:YES];
	[context setIsSimGood:YES];
	[context setUserDefaultVoice:@YES];
	[context setUserDataPreferred:@YES];
	[telephonyInfo setSubscriptions:@[context]];
	fallback = [[NSClassFromString(@"IMCTXPCServiceSubscriptionInfo") alloc] initWithSubscriptionInfo:telephonyInfo];
	if (fallback == nil) {
		return info;
	}
	if (error != NULL) {
		*error = nil;
	}
	return fallback;
}

static BOOL
ims_local_sms(id session, SEL selector)
{
	if (ims_ready()) {
		return YES;
	}
	return original_local_sms != NULL ? original_local_sms(session, selector) : NO;
}

static void
ims_install_sender(id session)
{
	Class center, util, sms;
	Method send, subscription, local;

	if (original_send_sms != NULL ||
	    ![session respondsToSelector:@selector(_processSMSOrSMSMessageSentWithContext:success:messageID:err1:err2:isSMS:)]) {
		return;
	}
	center = NSClassFromString(@"CTMessageCenter");
	if (center == nil) {
		return;
	}
	send = class_getInstanceMethod(center, sel_registerName("sendSMS:withMoreToFollow:trackingID:"));
	if (send == NULL) {
		return;
	}
	original_send_sms = (HakiSMSError (*)(id, SEL, id, BOOL, uint32_t *))method_getImplementation(send);
	method_setImplementation(send, (IMP)ims_send_sms);
	util = NSClassFromString(@"IMCTSubscriptionUtilities");
	if (util != nil) {
		subscription = class_getInstanceMethod(util, sel_registerName("ctSubscriptionInfoWithError:"));
		if (subscription != NULL) {
			original_subscription_info = (id (*)(id, SEL, NSError **))method_getImplementation(subscription);
			method_setImplementation(subscription, (IMP)ims_subscription_info);
		}
	}
	sms = NSClassFromString(@"SMSServiceSession");
	if (sms != nil) {
		local = class_getInstanceMethod(sms, sel_registerName("_localDeviceSupportsSMS"));
		if (local != NULL) {
			original_local_sms = (BOOL (*)(id, SEL))method_getImplementation(local);
			method_setImplementation(local, (IMP)ims_local_sms);
		}
	}
}

/* ---- receiving: SMS-DELIVER TPDUs to SMSServiceSession's plain SMS path ---------------------------------- */

static NSDate *
ims_parse_stamp(const char *stamp)
{
	int year, month, day, hour, minute, second, tzh = 0, tzm = 0, offset;
	char sign = '+';
	NSDateComponents *fields;
	NSCalendar *calendar;

	if (stamp == NULL ||
	    sscanf(stamp, "%d-%d-%d %d:%d:%d%c%d:%d", &year, &month, &day, &hour, &minute, &second,
	    &sign, &tzh, &tzm) != 9) {
		return [NSDate date];
	}
	offset = (tzh * 3600 + tzm * 60) * (sign == '-' ? -1 : 1);
	fields = [[NSDateComponents alloc] init];
	fields.year = year;
	fields.month = month;
	fields.day = day;
	fields.hour = hour;
	fields.minute = minute;
	fields.second = second;
	fields.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:offset];
	calendar = [[NSCalendar alloc] initWithCalendarIdentifier:NSCalendarIdentifierGregorian];
	return [calendar dateFromComponents:fields] ?: [NSDate date];
}

static void
ims_handle_tpdu(const char *hex, id session)
{
	size_t hn = strlen(hex), n = hn / 2, i;
	uint8_t tpdu[SMS_MAX_PDU];
	char sender[40], text[2048], stamp[48];
	bool concat = false;
	uint16_t cref = 0;
	uint8_t part = 0, total = 0;
	NSString *body, *stampStr, *cc;
	HakiPlainSMSPart *smsPart;
	HakiPlainSMS *sms;
	HakiSMSPending *pend;

	(void)session;
	if ((hn & 1u) != 0 || n == 0 || n > SMS_MAX_PDU) {
		return;
	}
	for (i = 0; i < n; i++) {
		int hi = ims_hexval(hex[2 * i]), lo = ims_hexval(hex[2 * i + 1]);
		if (hi < 0 || lo < 0) {
			return;
		}
		tpdu[i] = (uint8_t)((hi << 4) | lo);
	}
	if (!sms_decode_deliver(tpdu, n, sender, sizeof(sender), text, sizeof(text), &concat, &cref, &part, &total,
	    stamp, sizeof(stamp))) {
		return;
	}
	for (const unsigned char *c = (const unsigned char *)text; *c != 0; c++) {
		if ((*c < 0x20 && *c != '\t' && *c != '\n' && *c != '\r') || *c == 0x7f) {
			return;
		}
	}
	body = [NSString stringWithUTF8String:text];
	if (body == nil) {
		return;
	}
	stampStr = [NSString stringWithUTF8String:stamp];
	if (concat && total > 1) {
		NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
		NSString *key;
		HakiSMSParts *group;
		NSMutableString *all;

		if (total > 8 || part < 1 || part > total) {
			return;
		}
		if (multipart_groups == nil) {
			multipart_groups = [[NSMutableDictionary alloc] init];
		}
		for (NSString *k in multipart_groups.allKeys) {
			if (multipart_groups[k].expires <= now) {
				[multipart_groups removeObjectForKey:k];
			}
		}
		key = [NSString stringWithFormat:@"%u:%s:%u", (unsigned)cref, sender, (unsigned)total];
		group = multipart_groups[key];
		if (group == nil) {
			if (multipart_groups.count >= 16) {
				return;
			}
			group = [[HakiSMSParts alloc] init];
			group.expires = now + 15 * 60;
			group.stamp = stampStr;
			group.parts = [[NSMutableDictionary alloc] init];
			multipart_groups[key] = group;
		}
		if (group.parts[@(part)] != nil) {
			return;
		}
		group.parts[@(part)] = body;
		if (group.parts.count < total) {
			return;
		}
		all = [[NSMutableString alloc] init];
		for (unsigned k = 1; k <= total; k++) {
			[all appendString:group.parts[@(k)]];
		}
		body = all;
		stampStr = group.stamp;
		[multipart_groups removeObjectForKey:key];
	}
	smsPart = [[HakiPlainSMSPart alloc] init];
	sms = [[HakiPlainSMS alloc] init];
	pend = [[HakiSMSPending alloc] init];
	smsPart.plainTextContentBody = body;
	sms.sender = [NSString stringWithUTF8String:sender];
	cc = [NSLocale currentLocale].countryCode.lowercaseString;
	sms.countryCode = cc.length != 0 ? cc : @"cn";
	sms.GUID = [[NSUUID UUID] UUIDString];
	sms.date = ims_parse_stamp(stampStr.UTF8String);
	sms.items = @[smsPart];
	pend.sms = sms;
	pend.sender = sms.sender;
	if (deliver_queue == nil) {
		deliver_queue = [[NSMutableArray alloc] init];
	}
	if (deliver_queue.count >= 16) {
		return;
	}
	[deliver_queue addObject:pend];
}

static void
ims_deliver_one(id session)
{
	HakiSMSPending *pend;

	if (deliver_busy || deliver_queue.count == 0 || session == nil ||
	    ![session respondsToSelector:@selector(_processReceivedSMSMessage:storageContext:withCompletionBlock:)]) {
		return;
	}
	pend = deliver_queue.firstObject;
	[deliver_queue removeObjectAtIndex:0];
	deliver_busy = YES;
	[session _processReceivedSMSMessage:pend.sms storageContext:nil withCompletionBlock:^(BOOL accepted, NSError *failure) {
		dispatch_async(dispatch_get_main_queue(), ^{
			deliver_busy = NO;
			ims_deliver_one(session);
		});
	}];
}

static void
ims_poll_main(void)
{
	id account = [NSClassFromString(@"IMDAccountController") sharedAccountController];
	id session = [account anySessionForServiceName:@"SMS"];
	int k;

	if (session == nil ||
	    ![session respondsToSelector:@selector(_processReceivedSMSMessage:storageContext:withCompletionBlock:)]) {
		return;
	}
	ims_install_sender(session);
	for (k = 0; k < 8; k++) {
		char ev[700];

		if (!ims_rx_event(ev, sizeof(ev))) {
			break;
		}
		if (strncmp(ev, "tpdu:", 5) == 0) {
			ims_handle_tpdu(ev + 5, session);
		} else if (strncmp(ev, "ack:", 4) == 0) {
			ims_tx_event(YES, 0);
		} else if (strncmp(ev, "err:", 4) == 0) {
			int code = 0, ref = 0;

			if (sscanf(ev + 4, "%d:%d", &code, &ref) == 2) {
				ims_tx_event(NO, code);
			}
		}
	}
	ims_send_poll(session);
	ims_deliver_one(session);
}

__attribute__((constructor)) static void
haki_sms_bridge_start(void)
{
	if (strcmp(getprogname(), "imagent") != 0) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		static dispatch_source_t timer;

		timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
		    500 * NSEC_PER_MSEC, 100 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(timer, ^{
			@autoreleasepool {
				ims_poll_main();
			}
		});
		dispatch_resume(timer);
	});
}
