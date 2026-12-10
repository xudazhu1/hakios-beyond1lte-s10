/*
 * bluetool_stub: the com.apple.BlueTool service, without Apple's BlueTool.
 *
 * bluetoothd 16.5 asks this service (over XPC) to run a boot script and then an init script, and starts its
 * stack only when both have succeeded. Apple's BlueTool cannot be relied on here: from the system volume it is
 * refused after a reboot ("posix_spawn(/usr/sbin/BlueTool), error 0x5"), and the copy carried in the ramdisk
 * (metal 425) starts but hangs on its own "hci info" (metal 430). The chip itself is already brought up,
 * patched and raised to 4 Mbaud by the kernel (bt=7), so the scripts have nothing to do.
 *
 * The reply is the one Apple's BlueTool builds (its XPC handler, disassembled from the 16.5 binary): "result"
 * (int64, 0 = success), "output" (string, the script's output), "firmware" (string) and "manufacturer" (int64).
 * Metal 431/432 sent only "result" and hung bluetoothd -- and with it SpringBoard's boot -- so all four are here.
 *
 * The SDK here has no xpc headers, so the few functions used are declared here; they are libxpc's exports.
 */
#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct _xpc_connection_s *xpc_connection_t;
typedef struct _xpc_object_s *xpc_object_t;
typedef const struct _xpc_type_s *xpc_type_t;

extern const struct _xpc_type_s _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)

extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t targetq, uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, void (^handler)(xpc_object_t event));
extern void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t targetq);
extern void xpc_connection_resume(xpc_connection_t connection);
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *value);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern void xpc_release(xpc_object_t object);
extern char *xpc_copy_description(xpc_object_t object);

static void
say(const char *text)
{
	(void)write(2, text, strlen(text));
}

int
main(void)
{
	xpc_connection_t listener;
	dispatch_queue_t queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);

	say("bluetool_stub: com.apple.BlueTool, answering every request with success\n");
	listener = xpc_connection_create_mach_service("com.apple.BlueTool", queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	if (listener == NULL) {
		say("bluetool_stub: xpc_connection_create_mach_service failed\n");
		return 1;
	}
	xpc_connection_set_target_queue(listener, queue);
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_target_queue(peer, queue);
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			xpc_object_t reply;
			char *description;

			if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
				return;
			}
			description = xpc_copy_description(message);
			if (description != NULL) {
				char line[1024];

				snprintf(line, sizeof(line), "bluetool_stub: request %s\n", description);
				say(line);
				free(description);
			}
			reply = xpc_dictionary_create_reply(message);
			if (reply != NULL) {
				xpc_dictionary_set_int64(reply, "result", 0);
				xpc_dictionary_set_string(reply, "output", "");
				xpc_dictionary_set_string(reply, "firmware", "");
				xpc_dictionary_set_int64(reply, "manufacturer", 15);   /* Broadcom */
				xpc_connection_send_message(peer, reply);
				xpc_release(reply);
			}
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	dispatch_main();
	return 0;
}
