/*
 * BlueTool's boot contract answered for a controller the kernel has started already (board/bt_uart.c, bt=2).
 *
 * bluetoothd powers its controller by asking com.apple.BlueTool to run the "boot" script (then "init"): Apple's
 * BlueTool drives Apple's and Broadcom's chips, finds none here and never answers -- "BlueTool timed out running boot
 * script!" every 30 s and the stack never starts: Settings shows Bluetooth on and finds nothing (Pixel 4a, iOS 27.2,
 * 2026-11-25). The kernel has given the controller its firmware before Darwin sees it, so this answers "boot" and
 * "init" with success once the kernel's side is there -- the service "bluetooth" and the kernel control
 * com.apple.uart.sk.bluetooth -- waiting for them (the controller comes a minute or so after boot: bt_delay), and
 * refuses every other request. No script of Apple's is run. After the 16.5 port's umi_bluetool (the Mi 10S port's).
 *
 * Two ways in (root26-darwin.sh): a system image built with this image's jobs runs /hakios/bin/hakios-bluetool as
 * com.apple.BlueTool's job; on one built before, Apple's BlueTool is started and libhakios-bluetool.dylib (this file
 * with -DHAKIOS_BLUETOOL_LIBRARY, etc/inject.conf) takes its place from a constructor: BlueTool's own main never runs.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <unistd.h>

/* (libxpc's interfaces, which the public SDK leaves out) */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
extern const char _xpc_type_dictionary, _xpc_type_connection;
extern const void *xpc_get_type(xpc_object_t);
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
extern void xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
extern uid_t xpc_connection_get_euid(xpc_connection_t);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_release(xpc_object_t);

/* (the kernel control ABI, also left out: struct ctl_info, CTLIOCGINFO) */
struct control_info {
	uint32_t id;
	char name[96];
};
#define CONTROL_GET_INFO 0xc0644e03UL
#define SYSPROTO_CONTROL 2

/* 0 once the kernel's side is there; ENODEV without the service, ENOENT without the kernel control */
static int
controller_ready(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("bluetooth"));
	struct control_info info = { 0 };
	int fd, result;

	if (!service) {
		return ENODEV;
	}
	IOObjectRelease(service);
	fd = socket(PF_SYSTEM, SOCK_STREAM, SYSPROTO_CONTROL);
	if (fd < 0) {
		return errno;
	}
	strlcpy(info.name, "com.apple.uart.sk.bluetooth", sizeof(info.name));
	result = ioctl(fd, CONTROL_GET_INFO, &info) < 0 ? ENOENT : 0;
	close(fd);
	return result;
}

static void
request(xpc_connection_t peer, xpc_object_t message)
{
	xpc_object_t reply, arguments;
	const char *command, *script = NULL;
	int result = ENOTSUP;

	if (xpc_get_type(message) != &_xpc_type_dictionary || (reply = xpc_dictionary_create_reply(message)) == NULL) {
		return;
	}
	command = xpc_dictionary_get_string(message, "kMsgId");
	arguments = xpc_dictionary_get_value(message, "kMsgArgs");
	if (arguments != NULL && xpc_get_type(arguments) == &_xpc_type_dictionary) {
		script = xpc_dictionary_get_string(arguments, "script");
	}
	if (command != NULL && script != NULL && strcmp(command, "RunBuiltinScript") == 0 &&
	    (strcmp(script, "boot") == 0 || strcmp(script, "init") == 0)) {
		/* up to 25 s (bluetoothd gives BlueTool 30 and asks again): "not ready" makes it give up, so no answer at all
		 * then -- the service "bluetooth" is there from boot (board/bt_uart.c) and the controller a minute later */
		for (int tries = 0; tries < 100 && (result = controller_ready()) != 0; tries++) {
			usleep(250000);
		}
		if (result != 0) {
			fprintf(stderr, "hakios-bluetool: %.48s: the controller is not there yet (%s): bluetoothd asks again\n",
			    script, strerror(result));
			xpc_release(reply);
			return;
		}
	}
	fprintf(stderr, "hakios-bluetool: %.48s %.48s: %s\n", command ? command : "(no command)", script ? script : "",
	    result == 0 ? "done (the kernel started the controller)" : strerror(result));
	xpc_dictionary_set_int64(reply, "result", result);
	xpc_connection_send_message(peer, reply);
	xpc_release(reply);
}

static int
bluetool(void)
{
	xpc_connection_t listener;

	setbuf(stderr, NULL);
	listener = xpc_connection_create_mach_service("com.apple.BlueTool", dispatch_get_main_queue(), 1 /* listener */);
	if (listener == NULL) {
		fprintf(stderr, "hakios-bluetool: com.apple.BlueTool cannot be listened on\n");
		return 1;
	}
	xpc_connection_set_event_handler(listener, ^(xpc_object_t object) {
		xpc_connection_t peer = object;
		uid_t uid;

		if (xpc_get_type(object) != &_xpc_type_connection) {
			return;
		}
		uid = xpc_connection_get_euid(peer);
		if (uid != 0 && uid != 501) {
			return;         /* (bluetoothd runs as mobile; nobody else asks this) */
		}
		xpc_connection_set_event_handler(peer, ^(xpc_object_t m) {
			request(peer, m);
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	fprintf(stderr, "hakios-bluetool: answering BlueTool's boot and init for the kernel's controller\n");
	dispatch_main();
}

#ifdef HAKIOS_BLUETOOL_LIBRARY
__attribute__((constructor))
static void
take_over(void)
{
	exit(bluetool());
}
#else
int
main(void)
{
	return bluetool();
}
#endif
