/*
 * telephonyd: the stand-in for CommCenter's two client services, so that CoreTelephony's clients find a
 * telephony server that says "no SIM, no service" instead of no server at all.
 *
 * Apple's CommCenter stays out (userland/mkjobs.py's DENY: it needs an Apple baseband on PCIe and dies on
 * AppleBasebandPCI / AppleIPAppender). Without anything behind its services every CoreTelephony client fails
 * its lookups, 190-200 of them a session, and some do worse than fail: SpringBoard's SBTelephonyManager treats
 * a failed CTServerConnection call as a broken connection ("CTServerConnection returned error: (2, 5).
 * Destroying connection"), builds a new one and asks again, about once a second for as long as the display is
 * on, and the idle timer is reset each time -- the screen never turns itself off. This program serves the two
 * services that CoreTelephony.framework (Darwin userland 16.5, 20F66) connects to:
 *
 *   com.apple.commcenter.xpc                  _CTServerConnection*: plain XPC. A request is a dictionary with
 *                                             "kRequest" = the request's name (kRegistrationGetProperty,
 *                                             kPacketCreateDormancySuspendAssertion, kWhois, kPing, ... about
 *                                             270 names) and its own keys; the answer is a dictionary, sent
 *                                             as the reply when one is expected. CoreTelephony reads an
 *                                             answer as an error only if it is not a dictionary (that is
 *                                             the (2, 5) above: kCTErrorDomainMach, KERN_FAILURE) or it
 *                                             carries "kPosixError" / "kMachError"; otherwise it takes the
 *                                             keys it wants from it, and a key that is not there is "no
 *                                             value" (no country code, no operator, not in emergency
 *                                             callback mode). So every request is answered, with an empty
 *                                             dictionary unless serve_ctserver() knows better. An
 *                                             assertion (dormancy suspend, keep-alive, ...) is a
 *                                             connection of its own that lives as long as it is held.
 *
 *   com.apple.commcenter.coretelephony.xpc    CoreTelephonyClient (CoreTelephonyClientMux): NSXPC, the protocol
 *                                             CTXPCServiceInterface (31 protocols, 384 methods in 16.5). The
 *                                             interface is made the way the client makes it (-[CoreTelephonyClientMux
 *                                             _connect_sync]: the protocol, plus the property-list classes for
 *                                             the carrier bundle and preference values), and each method is
 *                                             answered from its own signature, read from the protocol at
 *                                             run time (the extended method types): every method but one
 *                                             has a reply block, and the reply block is always called.
 *                                             The answers that set the "no SIM" state are given in full --
 *                                             getSubscriptionInfo: and getActiveContexts: with no
 *                                             subscriptions, getDescriptorsForDomain:completion: with no
 *                                             descriptors, getDualSimCapability: "not supported", ping: and
 *                                             registerForNotifications:completion: as done. With no
 *                                             subscription a client has no context to ask about, and the
 *                                             rest (each one about a SIM, a carrier, a network, a call) is
 *                                             answered as a device without cellular hardware would be:
 *                                             no value (nil, NO, 0) and an NSError, NSPOSIXErrorDomain
 *                                             ENODEV. Nothing is ever sent to the clients unasked.
 *
 * The other services in CommCenter's plist (cupolicy, carrierspace, atcs, the CellularPlan daemon, ...) are
 * asked for a handful of times a session and are left alone.
 *
 * The modem: this is meant to become the place where the phone's own modem state reaches CoreTelephony. The
 * kernel's modem drivers publish it as sysctl kern.hakios.cellular_* (drivers/modem/hakios.mpss.c on redwood;
 * the Exynos 9810's Shannon driver, drivers/modem/hakios.shannon.c, does not yet: docs/cellular.md), and
 * modem_read() below reads them. Today
 * nothing there says that a SIM is in, so have_subscription() is false and every answer is "no SIM"; that
 * function and the two subscription answers are where a real subscription goes once the kernel has one.
 *
 *   telephonyd            serve (launchd: com.hakios.telephonyd.plist)
 */
#import <Foundation/Foundation.h>
#import <CallKit/CallKit.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "hakios_carrier.h"

/* ---- libxpc: the SDK carries no headers for it, the library is in libSystem (as in gnssd.m) ---------------- */

typedef void *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t);
typedef bool (^xpc_dictionary_applier_t)(const char *, xpc_object_t);
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary, _xpc_type_error;
extern const struct _xpc_type_s _xpc_type_bool, _xpc_type_int64;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_ERROR (&_xpc_type_error)
#define XPC_TYPE_BOOL (&_xpc_type_bool)
#define XPC_TYPE_INT64 (&_xpc_type_int64)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
void xpc_connection_set_event_handler(xpc_connection_t, xpc_handler_t);
void xpc_connection_resume(xpc_connection_t);
void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
pid_t xpc_connection_get_pid(xpc_connection_t);
xpc_type_t xpc_get_type(xpc_object_t);
void xpc_release(xpc_object_t);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
const char *xpc_dictionary_get_string(xpc_object_t, const char *);
xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t);
void xpc_dictionary_set_bool(xpc_object_t, const char *, bool);
void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
bool xpc_dictionary_get_bool(xpc_object_t, const char *);
int64_t xpc_dictionary_get_int64(xpc_object_t, const char *);
bool xpc_dictionary_apply(xpc_object_t, xpc_dictionary_applier_t);

/* libobjc's, as the runtime has it: a protocol method's types with the class names and the blocks' own signatures */
const char *_protocol_getMethodTypeEncoding(Protocol *, SEL, BOOL, BOOL);
/* libproc's */
int proc_name(int pid, void *buffer, uint32_t size);

/* ---- the modem, as the kernel publishes it ---------------------------------------------------------------- */

struct modem {
	bool published;                 /* the kernel has kern.hakios.cellular_* at all */
	int sim;                        /* gl889: kern.hakios.cellular_sim: a SIM is ready in the modem */
	int up, registered, bars, dbm, radio;
	char plmn[8];                   /* gl889: kern.hakios.cellular_plmn (MCC+MNC digits), "" when not registered */
	char operator_[48];             /* the serving network's name, "" when none */
	bool data_active;               /* gl899: kern.hakios.cp.info data=1 (an Internet context is up) */
	int airplane;                   /* gl964: kern.hakios.cp.airplane */
};

static int
sysctl_int(const char *name, bool *found)
{
	int value = 0;
	size_t size = sizeof(value);

	if (sysctlbyname(name, &value, &size, NULL, 0) != 0) {
		return 0;
	}
	*found = true;
	return value;
}

static int kernel_int(const char *name, int otherwise);
static bool cellular_data_enabled = false;
static const char *const cellular_data_pref_dir = "/private/var/mobile/Library/Preferences";
static const char *const cellular_data_pref_path = "/private/var/mobile/Library/Preferences/com.hakios.cellular_data";
static const char *const cellular_data_pref_tmp = "/private/var/mobile/Library/Preferences/com.hakios.cellular_data.tmp";

static void
modem_read(struct modem *m)
{
	size_t size = sizeof(m->operator_) - 1;

	memset(m, 0, sizeof(*m));
	m->up = sysctl_int("kern.hakios.cellular_up", &m->published);
	m->registered = sysctl_int("kern.hakios.cellular_registered", &m->published);
	m->bars = sysctl_int("kern.hakios.cellular_bars", &m->published);
	m->dbm = sysctl_int("kern.hakios.cellular_dbm", &m->published);
	m->radio = sysctl_int("kern.hakios.cellular_radio", &m->published);
	m->sim = sysctl_int("kern.hakios.cellular_sim", &m->published);
	m->airplane = kernel_int("kern.hakios.cp.airplane", 0) != 0;
	size = sizeof(m->plmn) - 1;
	if (sysctlbyname("kern.hakios.cellular_plmn", m->plmn, &size, NULL, 0) != 0) {
		m->plmn[0] = '\0';
	}
	m->plmn[sizeof(m->plmn) - 1] = '\0';
	hakios_current_operator(m->operator_, sizeof(m->operator_));
	{
		char info[256] = "";
		const char *p;

		size = sizeof(info) - 1;
		if (sysctlbyname("kern.hakios.cp.info", info, &size, NULL, 0) == 0) {
			info[size < sizeof(info) ? size : sizeof(info) - 1] = '\0';
			p = strstr(info, "data=");
			while (p != NULL && !(p == info || p[-1] == ' ')) {
				p = strstr(p + 1, "data=");
			}
			if (p != NULL) {
				m->data_active = strtol(p + 5, NULL, 10) == 1;
			}
		}
	}
	if (!cellular_data_enabled || m->airplane) {
		m->data_active = false;
	}
}

/*
 * Whether there is a subscription (a SIM) to tell the clients about. gl890: the S5000AP driver publishes
 * kern.hakios.cellular_sim only after the CP gets to its SIM (~42 s), while geod/SpringBoard first ask
 * getSubscriptionInfo:/getActiveContexts: at ~35-40 s and cache the empty answer; so with the driver present one
 * subscription is described from boot (the phone has its SIM in slot 1). Without the cellular sysctls (no
 * S5000AP driver), every client still sees a device with no SIM.
 */
static bool
have_subscription(const struct modem *m)
{
	return m->published;
}

/* ---- com.apple.commcenter.xpc: _CTServerConnection ---------------------------------------------------- */

/*
 * gl899: Settings' Cellular Data switch reads and writes the old _CTServerConnection requests
 * kPacketGetProperty / kPacketSetPropertyWithReply with kEnableCellularData (gl898's log: Preferences
 * asked kPacketGetProperty kEnableCellularData at 02:20:43 and kPacketSetPropertyWithReply
 * kEnableCellularData at 02:20:47). With empty replies the switch always read off and a tap never
 * stuck. The bearer is always there, so it reads on by default and its writes are kept for the run;
 * replies use the type of the value in the request. Every other request still gets an empty reply
 * ("no value", see the top of this file).
 */
static const char *const data_enabled_keys[] = {
	"kEnableCellularData", "kEnableCellularDataEx", "kCellularDataEnabled",
};
static const char *const airplane_keys[] = {
	"kAirplaneMode", "kAirplaneModeEnabled", "kEnableAirplaneMode",
};

static int
kernel_int(const char *name, int otherwise)
{
	int value = otherwise;
	size_t size = sizeof(value);

	if (sysctlbyname(name, &value, &size, NULL, 0) != 0 || size != sizeof(value)) {
		return otherwise;
	}
	return value;
}

static int
kernel_set_int(const char *name, int value)
{
	return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0 ? 0 : errno;
}

static void
telephony_state_diag(const char *format, ...)
{
	char msg[256], line[320];
	va_list ap;
	int n, fd;

	va_start(ap, format);
	vsnprintf(msg, sizeof(msg), format, ap);
	va_end(ap);
	n = snprintf(line, sizeof(line), "[gl964-diag] telephonyd: %s", msg);
	if (n > 0) {
		if (n >= (int)sizeof(line)) {
			n = (int)sizeof(line) - 1;
		}
		fd = open("/dev/console", O_WRONLY);
		if (fd >= 0) {
			(void)write(fd, line, (size_t)n);
			close(fd);
		}
	}
}

static void
save_cellular_data_enabled(bool on)
{
	int fd;
	const char buf[2] = { on ? '1' : '0', '\n' };

	[[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:cellular_data_pref_dir]
	    withIntermediateDirectories:YES attributes:nil error:nil];
	fd = open(cellular_data_pref_tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return;
	}
	if (write(fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf)) {
		(void)fsync(fd);
		close(fd);
		(void)rename(cellular_data_pref_tmp, cellular_data_pref_path);
	} else {
		close(fd);
		(void)unlink(cellular_data_pref_tmp);
	}
}

static void
load_cellular_data_enabled(void)
{
	char buf[8] = { 0 };
	int fd = open(cellular_data_pref_path, O_RDONLY);
	bool on = false;

	if (fd >= 0) {
		ssize_t n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0 && buf[0] == '1') {
			on = true;
		}
	}
	cellular_data_enabled = on;
	(void)kernel_set_int("kern.hakios.cp.data_enable", on ? 1 : 0);
}

static void
apply_cellular_data_enabled(bool on)
{
	int error;

	if (cellular_data_enabled == on) {
		return;
	}
	cellular_data_enabled = on;
	save_cellular_data_enabled(on);
	error = kernel_set_int("kern.hakios.cp.data_enable", on ? 1 : 0);
	telephony_state_diag("cellular data %d -> kernel %s (errno %d)\n", on ? 1 : 0, error == 0 ? "ok" : "failed", error);
}

static int
kernel_airplane(void)
{
	return kernel_int("kern.hakios.cp.airplane", 0) != 0;
}

static void
reply_bool_or_int(xpc_object_t message, xpc_object_t reply, const char *key, bool on)
{
	xpc_object_t value = xpc_dictionary_get_value(message, key);

	if (value == NULL) {
		return;
	}
	if (xpc_get_type(value) == XPC_TYPE_BOOL) {
		xpc_dictionary_set_bool(reply, key, on);
	} else {
		xpc_dictionary_set_int64(reply, key, on ? 1 : 0);
	}
}

static void
serve_ctserver(const char *request, xpc_object_t message, xpc_object_t reply)
{
	xpc_object_t value;
	size_t i;

	if (strcmp(request, "kPacketSetPropertyWithReply") == 0) {
		for (i = 0; i < sizeof(data_enabled_keys) / sizeof(data_enabled_keys[0]); i++) {
			const char *key = data_enabled_keys[i];

			value = xpc_dictionary_get_value(message, key);
			if (value == NULL) {
				continue;
			}
			apply_cellular_data_enabled(xpc_get_type(value) == XPC_TYPE_BOOL ?
			    xpc_dictionary_get_bool(message, key) : xpc_dictionary_get_int64(message, key) != 0);
			xpc_dictionary_set_value(reply, key, value);
		}
		for (i = 0; i < sizeof(airplane_keys) / sizeof(airplane_keys[0]); i++) {
			const char *key = airplane_keys[i];
			bool on;
			int error;

			value = xpc_dictionary_get_value(message, key);
			if (value == NULL) {
				continue;
			}
			on = xpc_get_type(value) == XPC_TYPE_BOOL ? xpc_dictionary_get_bool(message, key) :
			    xpc_dictionary_get_int64(message, key) != 0;
			error = kernel_set_int("kern.hakios.cp.airplane", on ? 1 : 0);
			telephony_state_diag("airplane %d -> kernel %s (errno %d)\n", on ? 1 : 0,
			    error == 0 ? "ok" : "failed", error);
			xpc_dictionary_set_value(reply, key, value);
		}
		return;
	}
	if (strcmp(request, "kPacketGetProperty") != 0) {
		return;
	}
	for (i = 0; i < sizeof(data_enabled_keys) / sizeof(data_enabled_keys[0]); i++) {
		const char *key = data_enabled_keys[i];

		if (xpc_dictionary_get_value(message, key) != NULL) {
			reply_bool_or_int(message, reply, key, cellular_data_enabled);
		}
	}
	for (i = 0; i < sizeof(airplane_keys) / sizeof(airplane_keys[0]); i++) {
		const char *key = airplane_keys[i];

		if (xpc_dictionary_get_value(message, key) != NULL) {
			reply_bool_or_int(message, reply, key, kernel_airplane() != 0);
		}
	}
	reply_bool_or_int(message, reply, "kCellularDataCapable", true);
	reply_bool_or_int(message, reply, "kAirplaneMode", kernel_airplane() != 0);
	reply_bool_or_int(message, reply, "kCellularDataHideIndicator", false);
	reply_bool_or_int(message, reply, "kCellularDataHideRatIndicator", false);
}

static void
listen_ctserver(dispatch_queue_t queue)
{
	static const char service[] = "com.apple.commcenter.xpc";
	xpc_connection_t listener = xpc_connection_create_mach_service(service, queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);

	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			const char *request;
			xpc_object_t reply;

			if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
				return;                 /* XPC_ERROR_CONNECTION_INVALID: the client (or its assertion) went away */
			}
			request = xpc_dictionary_get_string(message, "kRequest");
			reply = xpc_dictionary_create_reply(message);
			if (reply == NULL) {
				return;                 /* a message that wants no answer (kWhois, kRegisterNotification, ...) */
			}
			serve_ctserver(request ? request : "", message, reply);
			xpc_connection_send_message(peer, reply);
			xpc_release(reply);
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
}

/* ---- com.apple.commcenter.coretelephony.xpc: CoreTelephonyClient ------------------------------------- */

#define MAX_REPLY_ARGS 6

/* One method of CTXPCServiceInterface, from the protocol's extended types. */
@interface TelephonyMethod : NSObject {
@public
	SEL selector;
	const char *types;              /* the plain types, for the invocation */
	int reply;                      /* the reply block's index in the invocation (2 = the first argument); -1: none */
	int replyCount;                 /* the reply block's arguments */
	char replyType[MAX_REPLY_ARGS]; /* each one's type: '@' an object, 'B' a BOOL, one of "cCsSiIlLqQ" a number */
	NSString *replyClass[MAX_REPLY_ARGS];  /* an object's class, where the protocol names it */
}
@end
@implementation TelephonyMethod
@end

static NSMutableDictionary<NSString *, TelephonyMethod *> *methods;   /* selector name -> method */

/*
 * The reply block's arguments, from an extended method type such as
 *   v32@0:8@"CTXPCServiceSubscriptionContext"16@?<v@?@"NSString"@"NSError">24
 * The block's own signature is inside "@?<...>": "v@?" (it returns nothing, and is itself the first
 * argument), then its arguments: @"Class", @, or one character for a number or a BOOL.
 */
static bool
parse_reply(TelephonyMethod *m, const char *extended)
{
	const char *p = strstr(extended, "@?<"), *end;

	if (p == NULL || strstr(p + 3, "@?<") != NULL) {
		return false;                   /* no reply block, or more than one: none in 16.5 */
	}
	p += 3;
	if (strncmp(p, "v@?", 3) != 0) {
		return false;
	}
	p += 3;
	end = strchr(p, '>');
	if (end == NULL) {
		return false;
	}
	m->replyCount = 0;
	while (p < end) {
		if (m->replyCount == MAX_REPLY_ARGS) {
			return false;
		}
		if (*p == '@') {
			m->replyType[m->replyCount] = '@';
			p++;
			if (*p == '"') {
				const char *close = strchr(p + 1, '"');

				if (close == NULL || close > end) {
					return false;
				}
				m->replyClass[m->replyCount] = [[NSString alloc] initWithBytes:p + 1 length:close - p - 1
				                                                     encoding:NSUTF8StringEncoding];
				p = close + 1;
			}
		} else if (strchr("BcCsSiIlLqQ", *p) != NULL) {
			m->replyType[m->replyCount] = *p++;
		} else {
			return false;                   /* a float, a structure, a pointer: none in 16.5 */
		}
		m->replyCount++;
	}
	return true;
}

static void
learn_protocol(Protocol *protocol)
{
	unsigned count = 0;
	Protocol *__unsafe_unretained *incorporated = protocol_copyProtocolList(protocol, &count);

	for (unsigned i = 0; i < count; i++) {
		if (strcmp(protocol_getName(incorporated[i]), "NSObject") != 0) {
			learn_protocol(incorporated[i]);
		}
	}
	free(incorporated);
	for (int required = 1; required >= 0; required--) {
		struct objc_method_description *list = protocol_copyMethodDescriptionList(protocol, required, YES, &count);

		for (unsigned i = 0; i < count; i++) {
			TelephonyMethod *m = [TelephonyMethod new];
			const char *extended = _protocol_getMethodTypeEncoding(protocol, list[i].name, required, YES);
			NSMethodSignature *signature = [NSMethodSignature signatureWithObjCTypes:list[i].types];

			m->selector = list[i].name;
			m->types = list[i].types;
			m->reply = -1;
			for (NSUInteger a = 2; a < signature.numberOfArguments; a++) {
				if (strcmp([signature getArgumentTypeAtIndex:a], "@?") == 0) {
					m->reply = (int)a;
				}
			}
			if (m->reply >= 0 && (extended == NULL || !parse_reply(m, extended))) {
				m->reply = -1;
			}
			methods[@(sel_getName(list[i].name))] = m;
		}
		free(list);
	}
}

/* What a method is answered with: the reply's first object that is not the error, its first number or BOOL, and whether it is an error. */
struct answer {
	void *object;                   /* an object held with +1 (CFBridgingRetain), or NULL; the caller releases it */
	long number;
	bool failed;
};

static struct answer
object_answer(id object)
{
	return (struct answer){ (void *)CFBridgingRetain(object), 0, false };
}

static int dual_sim_not_supported;

/* gl889: one subscription on this single-SIM device, for the private CoreTelephony classes (iOS 16.5) */
#define CT_SUBSCRIPTION_UUID "00000000-0000-4000-8000-000000000001"

static bool
reply_wants_class(TelephonyMethod *m, const char *class_name)
{
	if (m == nil) {
		return false;
	}
	for (int i = 0; i < m->replyCount; i++) {
		if (m->replyType[i] == '@' && m->replyClass[i] != nil &&
		    strcmp(m->replyClass[i].UTF8String, class_name) == 0) {
			return true;
		}
	}
	return false;
}

static BOOL
name_has(NSString *name, const char *part)
{
	return strstr(name.UTF8String, part) != NULL;
}

static BOOL
ct_has(id object, const char *selector)
{
	return object != nil && [object respondsToSelector:sel_registerName(selector)];
}

static void
ct_set_object(id object, const char *selector, id value)
{
	if (ct_has(object, selector)) {
		((void (*)(id, SEL, id))objc_msgSend)(object, sel_registerName(selector), value);
	}
}

static void
ct_set_long(id object, const char *selector, long long value)
{
	if (ct_has(object, selector)) {
		((void (*)(id, SEL, long long))objc_msgSend)(object, sel_registerName(selector), value);
	}
}

static void
ct_set_bool(id object, const char *selector, BOOL value)
{
	if (ct_has(object, selector)) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(object, sel_registerName(selector), value);
	}
}

static NSString *
operator_name(const struct modem *m)
{
	if (m->operator_[0] != '\0') {
		return [NSString stringWithUTF8String:m->operator_];
	}
	return @"";
}

static void
operator_mcc_mnc(const struct modem *m, NSString **mcc, NSString **mnc)
{
	const char *p = m->plmn;
	size_t n = strlen(p);

	*mcc = @"";
	*mnc = @"";
	if ((n == 5 || n == 6) && p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' &&
	    p[2] >= '0' && p[2] <= '9' && p[3] >= '0' && p[3] <= '9' && p[4] >= '0' && p[4] <= '9') {
		*mcc = [[NSString alloc] initWithBytes:p length:3 encoding:NSUTF8StringEncoding];
		*mnc = [[NSString alloc] initWithBytes:p + 3 length:n - 3 encoding:NSUTF8StringEncoding];
	}
}

static id
make_subscription_context(const struct modem *m, NSUUID *uuid)
{
	Class cls = objc_getClass("CTXPCServiceSubscriptionContext");
	id ctx;
	NSString *label;

	if (cls == Nil) {
		return nil;
	}
	ctx = [cls alloc];
	SEL init_uuid = sel_registerName("initWithUUID:andSlot:");
	SEL init_slot = sel_registerName("initWithSlot:");

	if ([ctx respondsToSelector:init_uuid]) {
		ctx = ((id (*)(id, SEL, id, long long))objc_msgSend)(ctx, init_uuid, uuid, 1);
	} else if ([ctx respondsToSelector:init_slot]) {
		ctx = ((id (*)(id, SEL, long long))objc_msgSend)(ctx, init_slot, 1);
	} else {
		ctx = [ctx init];
	}
	if (ctx == nil) {
		return nil;
	}
	ct_set_object(ctx, "setUuid:", uuid);
	ct_set_long(ctx, "setSlotId:", 1);
	ct_set_long(ctx, "setSlot:", 1);
	@try {
		[ctx setValue:uuid forKey:@"uuid"];
		[ctx setValue:@1 forKey:@"slotID"];
	} @catch (__unused NSException *e) {
	}
	label = operator_name(m);
	ct_set_object(ctx, "setLabelID:", @"1");
	ct_set_object(ctx, "setLabel:", label);
	ct_set_object(ctx, "setPhoneNumber:", @"");
	ct_set_object(ctx, "setUserDataPreferred:", @YES);
	ct_set_object(ctx, "setUserDefaultVoice:", @YES);
	ct_set_bool(ctx, "setIsSimPresent:", YES);
	ct_set_bool(ctx, "setIsSimGood:", YES);
	ct_set_bool(ctx, "setIsSimHidden:", NO);
	ct_set_bool(ctx, "setIsSimDataOnly:", NO);
	return ctx;
}

static id
make_context_info(const struct modem *m, NSUUID *uuid)
{
	Class cls = objc_getClass("CTXPCContextInfo");
	id info;
	NSString *label;

	if (cls == Nil) {
		return nil;
	}
	info = [cls alloc];
	SEL init_sel;
	init_sel = sel_registerName("initWithUUID:andAccountID:andSlot:");
	if ([info respondsToSelector:init_sel]) {
		info = ((id (*)(id, SEL, id, id, long long))objc_msgSend)(info, init_sel, uuid, @"1", 1);
	} else {
		info = [info init];
	}
	if (info == nil) {
		return nil;
	}
	label = operator_name(m);
	ct_set_object(info, "setLabelID:", @"1");
	ct_set_object(info, "setLabel:", label);
	ct_set_object(info, "setPhoneNumber:", @"");
	@try {
		[info setValue:uuid forKey:@"uuid"];
		[info setValue:@"1" forKey:@"accountID"];
		[info setValue:@1 forKey:@"slotID"];
	} @catch (__unused NSException *e) {
	}
	return info;
}

static id
make_descriptor(long long domain, NSNumber *instance)
{
	Class cls = objc_getClass("CTServiceDescriptor");
	id desc;

	if (cls == Nil) {
		return nil;
	}
	desc = [cls alloc];
	SEL init_sel = sel_registerName("initWithDomain:instance:");
	if ([desc respondsToSelector:init_sel]) {
		desc = ((id (*)(id, SEL, long long, id))objc_msgSend)(desc, init_sel, domain, instance);
	} else {
		desc = [desc init];
		ct_set_long(desc, "setDomain:", domain);
		ct_set_object(desc, "setInstance:", instance);
	}
	return desc;
}

static id
make_descriptor_container(long long domain)
{
	Class cls = objc_getClass("CTServiceDescriptorContainer");
	id desc = make_descriptor(domain, @1);
	id container;

	if (cls == Nil) {
		return nil;
	}
	container = [cls alloc];
	SEL init_sel = sel_registerName("initWithDescriptors:");
	if ([container respondsToSelector:init_sel]) {
		return ((id (*)(id, SEL, id))objc_msgSend)(container, init_sel, desc != nil ? @[desc] : @[]);
	}
	container = [container init];
	ct_set_object(container, "setDescriptors:", desc != nil ? @[desc] : @[]);
	return container;
}

static id
make_subscription_info(const struct modem *m, NSUUID *uuid)
{
	Class cls = objc_getClass("CTXPCServiceSubscriptionInfo");
	id ctx = make_subscription_context(m, uuid);
	id info;

	if (cls == Nil || ctx == nil) {
		return nil;
	}
	info = [cls new];
	ct_set_object(info, "setSubscriptions:", @[ctx]);
	ct_set_object(info, "setSubscriptionsInUse:", @[ctx]);
	ct_set_object(info, "setSubscriptionsValid:", @[ctx]);
	return info;
}

static id
make_contexts(const struct modem *m, NSUUID *uuid)
{
	Class cls = objc_getClass("CTXPCContexts");
	id info = make_context_info(m, uuid);
	id all;

	if (cls == Nil) {
		return nil;
	}
	all = [cls new];
	ct_set_object(all, "setSubscriptions:", info != nil ? @[info] : @[]);
	ct_set_object(all, "setDataPreferred:", uuid);
	ct_set_object(all, "setVoicePreferred:", uuid);
	return all;
}

static id
make_signal_strength(const struct modem *m)
{
	Class cls = objc_getClass("CTSignalStrengthInfo");
	id signal;
	long bars = m->bars;

	if (cls == Nil) {
		return nil;
	}
	if (bars < 0) {
		bars = 0;
	}
	if (bars > 5) {
		bars = 5;
	}
	signal = [cls new];
	ct_set_object(signal, "setBars:", @(bars));
	ct_set_object(signal, "setDisplayBars:", @(bars > 4 ? 4 : bars));
	ct_set_object(signal, "setMaxDisplayBars:", @4);
	return signal;
}

/* gl899: CoreTelephony's data status objects (the classes' properties differ a little by release, so set each by key) */
static void
ct_kvc(id object, NSString *key, id value)
{
	@try {
		[object setValue:value forKey:key];
	} @catch (__unused NSException *e) {
	}
}

static id
make_data_status(const struct modem *m)
{
	Class cls = objc_getClass("CTDataStatus");
	id status;
	bool sim = m->sim != 0 || m->registered != 0;
	bool data = m->data_active;

	if (cls == Nil) {
		return nil;
	}
	status = [cls new];
	ct_kvc(status, @"attached", @(m->registered != 0 || data));
	ct_kvc(status, @"dataSim", @(sim));
	/* CoreTelephony's data-status numbering: 7 = LTE, 4 = UMTS/3G, 3 = GSM/2G (the bearer enum is 4 for LTE). */
	long long tech = m->registered ? (m->radio == 8 ? 7 : m->radio == 5 ? 4 : m->radio == 4 ? 3 : m->radio == 12 ? 9 : 0) : 0;
	ct_kvc(status, @"indicator", @(tech));
	ct_kvc(status, @"radioTechnology", @(tech));
	ct_kvc(status, @"dataBearerTechnology", @(m->registered != 0 ? (tech == 7 ? 4 : tech) : 0));
	ct_kvc(status, @"cellularDataPossible", @YES);
	ct_kvc(status, @"roamAllowed", @NO);
	ct_kvc(status, @"inHomeCountry", @YES);
	ct_kvc(status, @"activeContexts", @(data ? 1 : 0));
	ct_kvc(status, @"totalActiveContexts", @(data ? 1 : 0));
	return status;
}

static id
make_data_connection_status(const struct modem *m)
{
	Class cls = objc_getClass("CTDataConnectionStatus");
	id status;

	if (cls == Nil) {
		return nil;
	}
	status = [cls new];
	ct_kvc(status, @"pdp", @0);
	ct_kvc(status, @"interfaceName", @"pdp_ip0");
	ct_kvc(status, @"state", @(m->data_active ? 2 : 0));
	ct_kvc(status, @"ipFamily", @1);
	ct_kvc(status, @"suspended", @NO);
	ct_kvc(status, @"publicNetAllowed", @YES);
	return status;
}

static NSString *
registration_status_string(const struct modem *m)
{
	if (m->registered) {
		return @"kCTRegistrationStatusRegisteredHome";
	}
	return @"kCTRegistrationStatusNotRegistered";
}

static id
make_registration_display_status(const struct modem *m)
{
	Class cls = objc_getClass("CTRegistrationDisplayStatus");
	id status;

	if (cls == Nil) {
		return nil;
	}
	status = [cls new];
	ct_set_object(status, "setRegistrationDisplayStatus:", registration_status_string(m));
	ct_set_bool(status, "setIsInHomeCountry:", YES);
	ct_set_bool(status, "setChangedDueToSimRemoval:", NO);
	ct_set_bool(status, "setIsRegistrationForcedHome:", NO);
	return status;
}

static id
make_sim_label(const struct modem *m)
{
	Class cls = objc_getClass("CTSimLabel");
	id label;

	if (cls == Nil) {
		return nil;
	}
	label = [cls alloc];
	SEL init_sel = sel_registerName("initWithId:andText:andDidSetup:");
	if ([label respondsToSelector:init_sel]) {
		label = ((id (*)(id, SEL, id, id, BOOL))objc_msgSend)(label, init_sel, @"1", operator_name(m), YES);
	} else {
		label = [label init];
		ct_set_object(label, "setUnique_id:", @"1");
		ct_set_object(label, "setText:", operator_name(m));
		ct_set_bool(label, "setDidSetup:", YES);
	}
	return label;
}

static id
make_mobile_equipment_info(const struct modem *m)
{
	Class cls = objc_getClass("CTMobileEquipmentInfo");
	id info;

	if (cls == Nil) {
		return nil;
	}
	info = [cls new];
	ct_set_long(info, "setSlotId:", 1);
	ct_set_object(info, "setIMEI:", @"");
	ct_set_object(info, "setMEID:", @"");
	ct_set_object(info, "setICCID:", @"");
	ct_set_object(info, "setIMSI:", @"");
	ct_set_object(info, "setCSN:", @"");
	ct_set_object(info, "setEUIMID:", @"");
	ct_set_object(info, "setMIN:", @"");
	ct_set_object(info, "setNAI:", @"");
	ct_set_object(info, "setBaseId:", @"");
	ct_set_object(info, "setBaseProfile:", @"");
	ct_set_object(info, "setBaseVersion:", @"");
	ct_set_object(info, "setDisplayCSN:", @"");
	ct_set_object(info, "setEffectiveICCID:", @"");
	ct_set_object(info, "setCurrentMobileId:", @"");
	ct_set_object(info, "setCurrentSubscriberId:", @"");
	ct_set_object(info, "setCdmaIMSI:", @"");
	ct_set_object(info, "setCarrierName:", operator_name(m));
	ct_set_object(info, "setERIVersion:", @0);
	ct_set_object(info, "setPRLVersion:", @0);
	return info;
}

static id
make_mobile_equipment_info_list(const struct modem *m)
{
	Class cls = objc_getClass("CTMobileEquipmentInfoList");
	id info = make_mobile_equipment_info(m);
	id list;

	if (cls == Nil) {
		return nil;
	}
	list = [cls new];
	ct_set_object(list, "setMeInfoList:", info != nil ? @[info] : @[]);
	return list;
}

static long long
first_integer_argument(NSInvocation *invocation)
{
	NSMethodSignature *sig;
	const char *type;
	union {
		long long q;
		int i;
		unsigned int ui;
		long l;
		unsigned long ul;
	} value;

	if (invocation == nil || invocation.methodSignature.numberOfArguments <= 2) {
		return 0;
	}
	sig = invocation.methodSignature;
	type = [sig getArgumentTypeAtIndex:2];
	while (*type == 'r' || *type == 'n' || *type == 'N' || *type == 'o' || *type == 'O' || *type == 'R' ||
	       *type == 'V') {
		type++;
	}
	if (*type == '@') {
		__unsafe_unretained id object = nil;

		[invocation getArgument:&object atIndex:2];
		if (object == nil) {
			return 0;
		}
		if ([object respondsToSelector:@selector(longLongValue)]) {
			return [object longLongValue];
		}
		return 0;
	}
	memset(&value, 0, sizeof(value));
	[invocation getArgument:&value atIndex:2];
	switch (*type) {
	case 'i':
		return value.i;
	case 'I':
		return (long long)value.ui;
	case 'l':
		return value.l;
	case 'L':
		return (long long)value.ul;
	case 'q':
	case 'Q':
	default:
		return value.q;
	}
}

/*
 * The answers for the one subscription when the kernel says a SIM is ready (gl889): the context classes
 * CoreTelephony 16.5 decodes over NSXPC are filled in from the driver's cellular_* sysctls. The classes
 * changed across releases, so every setter is checked at run time. With no SIM, the old "no SIM"
 * answers below stand.
 */
static struct answer
answer_for(NSString *name, const struct modem *modem, TelephonyMethod *method, NSInvocation *invocation)
{
	static id no_subscription_info, no_contexts, no_descriptors;
	static dispatch_once_t once;
	struct answer answer = { NULL, 0, true };

	if (!have_subscription(modem)) {
		dispatch_once(&once, ^{
			id info = [objc_getClass("CTXPCServiceSubscriptionInfo") new];
			id all = [objc_getClass("CTXPCContexts") new];

			((void (*)(id, SEL, id))objc_msgSend)(info, @selector(setSubscriptions:), @[]);
			((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsInUse:"), @[]);
			((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsValid:"), @[]);
			((void (*)(id, SEL, id))objc_msgSend)(all, @selector(setSubscriptions:), @[]);
			no_subscription_info = info;
			no_contexts = all;
			no_descriptors = ((id (*)(id, SEL, id))objc_msgSend)([objc_getClass("CTServiceDescriptorContainer") alloc],
			    sel_registerName("initWithDescriptors:"), @[]);
		});
		if ([name isEqualToString:@"ping:"] || [name isEqualToString:@"registerForNotifications:completion:"]) {
			answer.failed = false;
		} else if ([name isEqualToString:@"getSubscriptionInfo:"]) {
			answer = object_answer(no_subscription_info);
		} else if ([name isEqualToString:@"getActiveContexts:"]) {
			answer = object_answer(no_contexts);
		} else if ([name isEqualToString:@"getDescriptorsForDomain:completion:"]) {
			answer = object_answer(no_descriptors);
		} else if ([name isEqualToString:@"getDualSimCapability:"]) {
			answer = (struct answer){ NULL, dual_sim_not_supported, false };
		}
		return answer;
	}

	if ([name isEqualToString:@"ping:"] || [name isEqualToString:@"registerForNotifications:completion:"]) {
		return (struct answer){ NULL, 0, false };
	}
	if ([name isEqualToString:@"getDualSimCapability:"]) {
		return (struct answer){ NULL, dual_sim_not_supported, false };
	}

	NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:@"00000000-0000-4000-8000-000000000001"];
	long long domain = first_integer_argument(invocation);

	if (domain == 0) {
		domain = 1;
	}
	if (reply_wants_class(method, "CTXPCServiceSubscriptionInfo") || [name isEqualToString:@"getSubscriptionInfo:"]) {
		id info = make_subscription_info(modem, uuid);

		if (info != nil) {
			return object_answer(info);
		}
	} else if (reply_wants_class(method, "CTXPCContexts") || [name isEqualToString:@"getActiveContexts:"]) {
		id contexts = make_contexts(modem, uuid);

		if (contexts != nil) {
			return object_answer(contexts);
		}
	} else if (reply_wants_class(method, "CTServiceDescriptorContainer") ||
	           [name isEqualToString:@"getDescriptorsForDomain:completion:"]) {
		id container = make_descriptor_container(domain);

		if (container != nil) {
			return object_answer(container);
		}
	} else if (reply_wants_class(method, "CTXPCServiceSubscriptionContext") ||
	           name_has(name, "SubscriptionContext")) {
		id ctx = make_subscription_context(modem, uuid);

		if (ctx != nil) {
			return object_answer(ctx);
		}
	} else if (reply_wants_class(method, "CTServiceDescriptor") ||
	           (name_has(name, "ServiceDescriptor") && !name_has(name, "Container"))) {
		id desc = make_descriptor(domain, @(1));

		if (desc != nil) {
			return object_answer(desc);
		}
	} else if (reply_wants_class(method, "CTMobileEquipmentInfoList") || [name isEqualToString:@"copyMobileEquipmentInfo:"]) {
		id list = make_mobile_equipment_info_list(modem);

		if (list != nil) {
			return object_answer(list);
		}
	} else if (reply_wants_class(method, "CTMobileEquipmentInfo") || name_has(name, "getMobileEquipmentInfo")) {
		id info = make_mobile_equipment_info(modem);

		if (info != nil) {
			return object_answer(info);
		}
	} else if (reply_wants_class(method, "CTDataStatus") || [name isEqualToString:@"getDataStatus:completion:"]) {
		id status = make_data_status(modem);

		if (status != nil) {
			return object_answer(status);
		}
	} else if (reply_wants_class(method, "CTDataConnectionStatus") ||
	           [name isEqualToString:@"getConnectionState:connectionType:completion:"]) {
		id status = make_data_connection_status(modem);

		if (status != nil) {
			return object_answer(status);
		}
	} else if (reply_wants_class(method, "CTSignalStrengthInfo") || name_has(name, "getSignalStrengthInfo")) {
		id signal = make_signal_strength(modem);

		if (signal != nil) {
			return object_answer(signal);
		}
	} else if (reply_wants_class(method, "CTRegistrationDisplayStatus") ||
	           name_has(name, "RegistrationDisplayStatus")) {
		id status = make_registration_display_status(modem);

		if (status != nil) {
			return object_answer(status);
		}
	} else if (reply_wants_class(method, "CTSimLabel") || name_has(name, "SimLabel")) {
		id label = make_sim_label(modem);

		if (label != nil) {
			return object_answer(label);
		}
	} else if (reply_wants_class(method, "NSString")) {
		NSString *mcc, *mnc;
		NSString *text = nil;

		operator_mcc_mnc(modem, &mcc, &mnc);
		if (name_has(name, "OperatorName") || name_has(name, "LocalizedOperatorName") ||
		    name_has(name, "AbbreviatedOperatorName") || name_has(name, "copyLabel") ||
		    name_has(name, "ShortLabel") || name_has(name, "UserFacingName")) {
			text = operator_name(modem);
		} else if (name_has(name, "MobileCountryCode")) {
			text = mcc;
		} else if (name_has(name, "MobileNetworkCode") || name_has(name, "MobileSubscriberNetworkCode")) {
			text = mnc;
		} else if (name_has(name, "ServingPlmn")) {
			text = modem->plmn[0] != '\0' ? [NSString stringWithUTF8String:modem->plmn] :
			    [NSString stringWithFormat:@"%@%@", mcc, mnc];
		} else if (name_has(name, "RegistrationStatus")) {
			text = registration_status_string(modem);
		} else if (name_has(name, "RadioAccessTechnology") || name_has(name, "WirelessTechnology") ||
		           name_has(name, "CurrentRat")) {
			text = modem->registered ? [NSString stringWithUTF8String:hakios_radio_rat(modem->radio)] : @"";
		} else if (name_has(name, "SIMStatus")) {
			text = @"kCTSIMSupportSIMStatusReady";
		} else if (name_has(name, "MobileSubscriberCountryCode")) {
			text = mcc;
		}
		if (text != nil) {
			return object_answer(text);
		}
	} else if (reply_wants_class(method, "NSNumber")) {
		if (name_has(name, "AnySimReady") || name_has(name, "SimReady") || name_has(name, "SIMReady")) {
			return (struct answer){ NULL, 1, false };
		}
		if (name_has(name, "IsInHomeCountry")) {
			return (struct answer){ NULL, 1, false };
		}
		if (name_has(name, "RejectCauseCode")) {
			return (struct answer){ NULL, 0, false };
		}
	} else if (name_has(name, "PNRSupported") || name_has(name, "NetworkReselectionNeeded") ||
	           name_has(name, "UnconditionalCallForwardingActive") || name_has(name, "StewieSupport")) {
		return (struct answer){ NULL, 0, false };
	}
	return answer;
}

/* A block's own function: called with the block first, then its arguments (as inject_sb.c's BLOCK_CALL). */
struct block_layout {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
};

/*
 * CTXPCServiceInterface's exported object. It implements none of the methods itself: NSXPC decodes a message
 * against the protocol, finds no method and forwards the invocation, and forwardInvocation: answers it.
 */
@interface TelephonyService : NSObject <NSXPCListenerDelegate>
@end

@implementation TelephonyService

- (BOOL)respondsToSelector:(SEL)selector
{
	return methods[@(sel_getName(selector))] != nil || [super respondsToSelector:selector];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	TelephonyMethod *m = methods[@(sel_getName(selector))];

	return m != nil ? [NSMethodSignature signatureWithObjCTypes:m->types] : [super methodSignatureForSelector:selector];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSString *name = @(sel_getName(invocation.selector));
	TelephonyMethod *m = methods[name];
	__unsafe_unretained id block = nil;
	struct modem modem;
	struct answer answer;
	id answer_object = nil;
	NSError *error = nil;
	long arguments[MAX_REPLY_ARGS] = { 0 };
	bool object_given = false, number_given = false;
	if (m == nil || m->reply < 0) {
		return;                         /* SIMUnlockProcedureDidComplete: told, not asked */
	}
	[invocation getArgument:&block atIndex:m->reply];
	if (block == nil) {
		return;
	}
	modem_read(&modem);
	answer = answer_for(name, &modem, m, invocation);
	answer_object = answer.object != NULL ? CFBridgingRelease(answer.object) : nil;
	if (answer.failed) {
		error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENODEV
		                        userInfo:@{ NSLocalizedDescriptionKey: @"No cellular service on this device (telephonyd)" }];
	}
	for (int i = 0; i < m->replyCount; i++) {
		if (m->replyType[i] == '@') {
			if ([m->replyClass[i] isEqualToString:@"NSError"]) {
				arguments[i] = (long)(__bridge void *)error;
			} else if (!object_given) {
				object_given = true;
				arguments[i] = (long)(__bridge void *)answer_object;
			}
		} else if (!number_given) {
			number_given = true;
			arguments[i] = answer.number;   /* a BOOL is 0 or 1 already, and goes in a register like any other */
		}
	}
	/* every argument of every reply in 16.5 is an object, a number or a BOOL: each goes in a register of its own (x1..x6) */
	((void (*)(void *, long, long, long, long, long, long))((struct block_layout *)(__bridge void *)block)->invoke)(
	    (__bridge void *)block, arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5]);
}

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	static NSXPCInterface *exported, *remote;
	static dispatch_once_t once;

	(void)listener;
	dispatch_once(&once, ^{
		/* as -[CoreTelephonyClientMux _connect_sync] makes it: the protocol, and the property-list values */
		NSSet *values = [NSSet setWithObjects:NSArray.class, NSDictionary.class, NSString.class, NSNumber.class,
		                 NSData.class, nil];
		static const struct { const char *selector; NSUInteger index; BOOL reply; } classes[] = {
			{ "copyCarrierBundleValue:key:bundleType:completion:", 0, YES },
			{ "copyCarrierBundleValue:keyHierarchy:bundleType:completion:", 1, NO },
			{ "copyCarrierBundleValue:keyHierarchy:bundleType:completion:", 0, YES },
			{ "copyCarrierBundleValueWithDefault:key:bundleType:completion:", 0, YES },
			{ "copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:", 1, NO },
			{ "copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:", 0, YES },
			{ "copyCarrierBundleValueWithCountryBundleLookup:keyHierarchy:matchingInfo:completion:", 1, NO },
			{ "getWiFiCallingSettingPreferences:key:completion:", 0, YES },
			{ "setWiFiCallingSettingPreferences:key:value:completion:", 2, NO },
			{ "evaluateMobileSubscriberIdentity:identity:completion:", 1, NO },
			{ "setPrefForKey:heirarchy:value:storage:completion:", 2, NO },
			{ "getPrefForKey:heirarchy:storage:completion:", 0, YES },
			{ "getRadioPersonality:completion:", 0, YES },
		};

		exported = [NSXPCInterface interfaceWithProtocol:objc_getProtocol("CTXPCServiceInterface")];
		for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
			SEL selector = sel_registerName(classes[i].selector);

			if (methods[@(classes[i].selector)] != nil) {
				[exported setClasses:values forSelector:selector argumentIndex:classes[i].index ofReply:classes[i].reply];
			}
		}
		remote = [NSXPCInterface interfaceWithProtocol:objc_getProtocol("CoreTelephonyClientDelegateProxyInterface")];
	});
	connection.exportedInterface = exported;
	connection.exportedObject = self;
	connection.remoteObjectInterface = remote;    /* (never called: nothing is sent unasked) */
	[connection resume];
	return YES;
}

@end

static void
listen_coretelephony(TelephonyService *service)
{
	static NSXPCListener *listener;

	/* the SDK marks it unavailable on iOS, where Apple's daemons use it all the same (as in passcoded.m) */
	listener = ((NSXPCListener * (*)(id, SEL, NSString *))objc_msgSend)([NSXPCListener alloc],
	    @selector(initWithMachServiceName:), @"com.apple.commcenter.coretelephony.xpc");
	listener.delegate = service;
	[listener resume];
}

/* ---- gl960: CallKit telephony provider (the route of hackios-op8pro / instantnoodle-xnu) -------------------
 *
 * callservicesd does not ask CoreTelephony about calls: it takes the CallKit provider whose bundle identifier is
 * com.apple.coretelephony as the system telephony provider.  The provider program carries that identifier in its
 * embedded __info_plist and the CallKit provider entitlements (src/telephonyd.info.plist,
 * src/telephonyd.entitlements).  The stock Phone application's dial pad then drives the normal CallKit start/end/
 * mute/DTMF actions, and the stock InCallService shows the system call screen, without changing MobilePhone.app.
 * The call itself is the kernel's IMS call (kern.hakios.cp.ims.call).
 */

@interface HKCallUpdateCapabilities : CXCallUpdate
@end
@interface CXCallUpdate (HKCallCapabilities)
- (void)setSupportsAddCall:(BOOL)supported;
@end
@interface HKTelephonyCallDelegate : NSObject <CXProviderDelegate>
@end

static CXProvider *telephony_call_provider;
static NSUUID *telephony_call_uuid;
static BOOL telephony_call_submitted, telephony_call_connected, telephony_call_live, telephony_call_incoming, telephony_call_provider_ready;
static NSString *telephony_call_last_state;
static dispatch_source_t telephony_call_timer;

static void
telephony_call_diag(NSString *message)
{
	char line[900];
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl960-diag] telephonyd: %s\n", message.UTF8String);
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		if (n > 0) {
			(void)write(fd, line, (size_t)n);
		}
		close(fd);
	}
}

static int
telephony_call_command(NSString *command)
{
	if (sysctlbyname("kern.hakios.cp.ims.call", NULL, NULL, (void *)command.UTF8String, command.length) != 0) {
		return errno;
	}
	return 0;
}

static NSString *
telephony_call_status(void)
{
	char buf[1024];
	size_t len = sizeof(buf);

	if (sysctlbyname("kern.hakios.cp.ims.call", buf, &len, NULL, 0) != 0 || len == 0) {
		return nil;
	}
	buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
	return [NSString stringWithUTF8String:buf];
}

static NSString *
telephony_call_field(NSString *line, NSString *key)
{
	NSString *prefix = [key stringByAppendingString:@"="];

	for (NSString *part in [line componentsSeparatedByString:@" "]) {
		if ([part hasPrefix:prefix]) {
			return [part substringFromIndex:prefix.length];
		}
	}
	return @"";
}

static void
telephony_call_reset_state(void)
{
	telephony_call_uuid = nil;
	telephony_call_submitted = NO;
	telephony_call_connected = NO;
	telephony_call_live = NO;
	telephony_call_incoming = NO;
	telephony_call_last_state = nil;
}

static void
telephony_call_poll(void)
{
	NSString *line = telephony_call_status();
	if (line == nil) {
		return;
	}
	NSString *state = telephony_call_field(line, @"state");

	if (!telephony_call_submitted || telephony_call_uuid == nil) {
		if ([state isEqualToString:@"incoming"] && telephony_call_provider != nil && telephony_call_provider_ready) {
			NSString *num = telephony_call_field(line, @"number");
			if (num.length == 0) {
				num = @"Unknown";
			}
			NSUUID *callID = NSUUID.UUID;
			telephony_call_uuid = callID;
			telephony_call_submitted = YES;
			telephony_call_incoming = YES;
			telephony_call_connected = NO;
			telephony_call_live = YES;
			telephony_call_last_state = @"incoming";

			CXCallUpdate *update = [[CXCallUpdate alloc] init];
			update.remoteHandle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:num];
			update.localizedCallerName = num;
			update.hasVideo = NO;
			update.supportsHolding = NO;
			update.supportsGrouping = NO;
			update.supportsUngrouping = NO;
			update.supportsDTMF = YES;
			if ([update respondsToSelector:@selector(setSupportsAddCall:)]) {
				[update setSupportsAddCall:NO];
			}
			/* diag_start_xudaz */
			telephony_call_diag([NSString stringWithFormat:@"incoming reportNewIncomingCall digits=%lu",
			    (unsigned long)num.length]);
			/* diag_end_xudaz */
			[telephony_call_provider reportNewIncomingCallWithUUID:callID update:update completion:^(NSError *error) {
				dispatch_async(dispatch_get_main_queue(), ^{
					/* diag_start_xudaz */
					telephony_call_diag([NSString stringWithFormat:@"incoming report completion err=%@",
					    error != nil ? error.description : @"ok"]);
					/* diag_end_xudaz */
					if (error != nil && [telephony_call_uuid isEqual:callID]) {
						(void)telephony_call_command(@"reject");
						telephony_call_reset_state();
					}
				});
			}];
		}
		return;
	}
	NSString *last = telephony_call_field(line, @"last");
	NSString *muted = telephony_call_field(line, @"muted");

	if (![state isEqualToString:telephony_call_last_state ?: @""]) {
		char message[160];
		snprintf(message, sizeof(message), "call state %s -> %s last=%s muted=%s",
		    telephony_call_last_state != nil ? telephony_call_last_state.UTF8String : "-",
		    state.UTF8String, last.UTF8String, muted.UTF8String);
		telephony_call_diag([NSString stringWithUTF8String:message]);
		telephony_call_last_state = [state copy];
	}
	BOOL active = [state isEqualToString:@"active"];
	BOOL live = active || [state isEqualToString:@"dialing"] || [state isEqualToString:@"early"] ||
	    [state isEqualToString:@"incoming"] || [state isEqualToString:@"ending"];
	if (live) {
		telephony_call_live = YES;
	}
	if (active && !telephony_call_connected) {
		telephony_call_connected = YES;
		if (!telephony_call_incoming) {
			[telephony_call_provider reportOutgoingCallWithUUID:telephony_call_uuid connectedAtDate:NSDate.date];
		}
		telephony_call_diag(@"call connected");
	}
	BOOL finished = [state isEqualToString:@"ended"] || [state isEqualToString:@"failed"] ||
	    ([state isEqualToString:@"idle"] && telephony_call_live);
	if (!finished) {
		return;
	}
	BOOL ended = ![state isEqualToString:@"failed"];
	CXCallEndedReason reason = !ended ? CXCallEndedReasonFailed :
	    (telephony_call_incoming && !telephony_call_connected) ? CXCallEndedReasonUnanswered :
	    CXCallEndedReasonRemoteEnded;
	[telephony_call_provider reportCallWithUUID:telephony_call_uuid endedAtDate:NSDate.date reason:reason];
	telephony_call_diag(ended ? @"call finished: ended" : @"call finished: failed");
	telephony_call_reset_state();
}

@implementation HKTelephonyCallDelegate

- (void)providerDidBegin:(CXProvider *)provider
{
	telephony_call_provider_ready = YES;
	telephony_call_diag(@"provider ready");
}

- (void)providerDidReset:(CXProvider *)provider
{
	telephony_call_provider_ready = NO;
	telephony_call_diag(@"provider reset");
	if (telephony_call_submitted && telephony_call_uuid != nil) {
		(void)telephony_call_command((telephony_call_incoming && !telephony_call_connected) ? @"reject" : @"hangup");
	}
	telephony_call_reset_state();
}

- (void)provider:(CXProvider *)provider performStartCallAction:(CXStartCallAction *)action
{
	NSMutableString *digits = [NSMutableString string];
	NSString *value = action.handle.value ?: @"";

	for (NSUInteger i = 0; i < value.length; i++) {
		unichar c = [value characterAtIndex:i];
		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#') {
			[digits appendFormat:@"%C", c];
		}
	}
	if (digits.length == 0 || telephony_call_uuid != nil) {
		telephony_call_diag(@"start action rejected");
		[action fail];
		return;
	}
	int error = telephony_call_command([@"dial " stringByAppendingString:digits]);
	char message[160];
	snprintf(message, sizeof(message), "start action digits=%lu dial errno=%d",
	    (unsigned long)digits.length, error);
	telephony_call_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[action fail];
		return;
	}
	telephony_call_uuid = [action.callUUID copy];
	telephony_call_submitted = YES;
	telephony_call_incoming = NO;
	telephony_call_connected = NO;
	telephony_call_live = NO;
	telephony_call_last_state = nil;
	[action fulfill];
	[provider reportOutgoingCallWithUUID:telephony_call_uuid startedConnectingAtDate:NSDate.date];
	CXCallUpdate *update = [[CXCallUpdate alloc] init];
	update.remoteHandle = action.handle;
	update.supportsHolding = NO;
	update.supportsGrouping = NO;
	update.supportsUngrouping = NO;
	update.supportsDTMF = YES;
	if ([update respondsToSelector:@selector(setSupportsAddCall:)]) {
		[update setSupportsAddCall:NO];
	}
	[provider reportCallWithUUID:telephony_call_uuid updated:update];
	telephony_call_diag(@"start action fulfilled");
}

- (void)provider:(CXProvider *)provider performEndCallAction:(CXEndCallAction *)action
{
	if (telephony_call_uuid == nil || ![action.callUUID isEqual:telephony_call_uuid]) {
		telephony_call_diag(@"end action rejected");
		[action fail];
		return;
	}
	NSString *cmd = (telephony_call_incoming && !telephony_call_connected) ? @"reject" : @"hangup";
	int error = telephony_call_command(cmd);
	char message[128];
	snprintf(message, sizeof(message), "end action %s errno=%d", cmd.UTF8String, error);
	telephony_call_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[action fail];
		return;
	}
	[action fulfill];
	telephony_call_reset_state();
}

- (void)provider:(CXProvider *)provider performSetMutedCallAction:(CXSetMutedCallAction *)action
{
	if (telephony_call_uuid == nil || ![action.callUUID isEqual:telephony_call_uuid]) {
		telephony_call_diag(@"mute action rejected");
		[action fail];
		return;
	}
	int error = telephony_call_command(action.isMuted ? @"mute 1" : @"mute 0");
	char message[128];
	snprintf(message, sizeof(message), "mute action %d errno=%d", action.isMuted ? 1 : 0, error);
	telephony_call_diag([NSString stringWithUTF8String:message]);
	if (error != 0) {
		[action fail];
	} else {
		[action fulfill];
	}
}

- (void)provider:(CXProvider *)provider performPlayDTMFCallAction:(CXPlayDTMFCallAction *)action
{
	if (telephony_call_uuid == nil || ![action.callUUID isEqual:telephony_call_uuid]) {
		telephony_call_diag(@"dtmf action rejected");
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
		error = telephony_call_command([NSString stringWithUTF8String:cmd]);
		if (error != 0) {
			ok = NO;
			break;
		}
		forwarded++;
	}
	char message[128];
	snprintf(message, sizeof(message), "dtmf action forwarded=%lu errno=%d",
	    (unsigned long)forwarded, error);
	telephony_call_diag([NSString stringWithUTF8String:message]);
	if (ok) {
		[action fulfill];
	} else {
		[action fail];
	}
}

- (void)provider:(CXProvider *)provider performAnswerCallAction:(CXAnswerCallAction *)action
{
	if (telephony_call_uuid == nil || ![action.callUUID isEqual:telephony_call_uuid] ||
	    !telephony_call_incoming || telephony_call_connected) {
		/* diag_start_xudaz */
		telephony_call_diag(@"answer action rejected: state mismatch");
		/* diag_end_xudaz */
		[action fail];
		return;
	}
	int error = telephony_call_command(@"answer");
	/* diag_start_xudaz */
	char message[128];
	snprintf(message, sizeof(message), "answer action errno=%d", error);
	telephony_call_diag([NSString stringWithUTF8String:message]);
	/* diag_end_xudaz */
	if (error != 0) {
		[action fail];
		return;
	}
	telephony_call_connected = YES;
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performSetHeldCallAction:(CXSetHeldCallAction *)action
{
	telephony_call_diag(@"hold action unsupported");
	[action fail];
}

- (void)provider:(CXProvider *)provider timedOutPerformingAction:(CXAction *)action
{
	char message[160];
	snprintf(message, sizeof(message), "action timed out class=%s", NSStringFromClass([action class]).UTF8String);
	telephony_call_diag([NSString stringWithUTF8String:message]);
}

@end

static void
telephony_call_start(void)
{
	static HKTelephonyCallDelegate *delegate;
	CXProviderConfiguration *configuration = [[CXProviderConfiguration alloc] init];

	configuration.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	configuration.maximumCallGroups = 1;
	configuration.maximumCallsPerCallGroup = 1;
	configuration.includesCallsInRecents = YES;
	configuration.supportsVideo = NO;
	delegate = [[HKTelephonyCallDelegate alloc] init];
	telephony_call_provider = [[CXProvider alloc] initWithConfiguration:configuration];
	[telephony_call_provider setDelegate:delegate queue:dispatch_get_main_queue()];
	NSString *identifier = NSBundle.mainBundle.bundleIdentifier;
	telephony_call_diag([NSString stringWithFormat:@"CallKit provider made id=%@", identifier ?: @"none"]);
	telephony_call_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(telephony_call_timer, dispatch_time(DISPATCH_TIME_NOW, 0),
	    (uint64_t)250 * NSEC_PER_MSEC, (uint64_t)30 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(telephony_call_timer, ^{
		telephony_call_poll();
	});
	dispatch_resume(telephony_call_timer);
}

int
main(void)
{
	@autoreleasepool {
		static TelephonyService *service;
		Protocol *protocol = objc_getProtocol("CTXPCServiceInterface");

		methods = [NSMutableDictionary dictionary];
		if (protocol == NULL || objc_getClass("CTXPCServiceSubscriptionInfo") == Nil) {
			return 1;
		}
		learn_protocol(protocol);
		/* kCTServerConnectionDualSimCapability* by number (CoreTelephony's, not in the SDK's stubs) */
		const char *(*capability_name)(int) = dlsym(RTLD_DEFAULT, "CTServerConnectionDualSimCapabilityAsString");
		for (int i = 0; capability_name != NULL && i < 8; i++) {
			const char *s = capability_name(i);

			if (s != NULL && strcmp(s, "kCTServerConnectionDualSimCapabilityNotSupported") == 0) {
				dual_sim_not_supported = i;
			}
		}

		load_cellular_data_enabled();
		service = [TelephonyService new];
		listen_ctserver(dispatch_queue_create("com.hakios.telephonyd.ctserver", DISPATCH_QUEUE_SERIAL));
		listen_coretelephony(service);
		telephony_call_start();
	}
	dispatch_main();
}
