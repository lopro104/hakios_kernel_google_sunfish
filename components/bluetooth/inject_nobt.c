/*
 * CoreBluetooth's synchronous requests answered "nothing" at once, while this phone has no Bluetooth (etc/inject.conf
 * names the programs: chronod).
 *
 * bluetoothd finds no Bluetooth here and leaves the moment it starts ("No bluetooth on this device"); launchd starts
 * it again when it is asked for, and it leaves again. A synchronous request to it (-[CBXpcConnection sendSyncMsg:
 * args:]) is never answered. chronod, the widgets' daemon, asks one while it reads its widgets
 * (-[CBCentralManager isApplicationConnectedToAnyPeripherals:], once the data volume has kept widget state from
 * an earlier boot) and waits for good; SpringBoard asks chronod for its widget extensions while it builds the
 * lock screen (-[CSCoverSheetViewController viewDidLoad] -> CHSWidgetDescriptorProvider) and waits behind it: the
 * Apple logo forever (Pixel 4a, 2026-11-25, every boot of a kept HFS data volume).
 *
 * The replacement returns nil, what the callers get when the connection is gone: "connected to any peripherals?"
 * reads as no. Settings' main page waits the same way (BTSDevicesController init -> -[CBManager sharedPairingAgent]
 * -> sendSyncMsg:args:) until the watchdog kills it, 0x8badf00d (2026-11-25): Preferences is in the list too.
 *
 * Only while there is no Bluetooth: when the kernel has a controller (the service "bluetooth", bt=2) bluetoothd
 * answers, and the request goes to it as before. Asked at each request, not once: the controller comes a minute
 * or more after boot (bt_delay), after chronod starts.
 */
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static id (*original)(id, SEL, long, id);

/* the kernel's Bluetooth service is there: bluetoothd has a controller and answers */
static int
controller_there(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("bluetooth"));

	if (service == 0) {
		return 0;
	}
	IOObjectRelease(service);
	return 1;
}

static id
send_sync(id self, SEL sel, long message, id args)
{
	static int told;

	if (original != NULL && controller_there()) {
		return original(self, sel, message, args);
	}
	if (told < 4) {
		told++;
		say("%s: CoreBluetooth's synchronous request %ld answered with nothing: no Bluetooth here\n", getprogname(),
		    message);
	}
	return nil;
}

__attribute__((constructor))
static void
nobt_init(void)
{
	Class connection;
	Method method;
	const char *types;

	(void)dlopen("/System/Library/Frameworks/CoreBluetooth.framework/CoreBluetooth", RTLD_NOW);
	connection = objc_getClass("CBXpcConnection");
	method = connection != Nil ? class_getInstanceMethod(connection, sel_registerName("sendSyncMsg:args:")) : NULL;
	types = method != NULL ? method_getTypeEncoding(method) : NULL;
	if (types == NULL || types[0] != '@') {
		say("%s: %s: CoreBluetooth left as it is\n", getprogname(), connection == Nil ? "no CBXpcConnection" :
		    method == NULL ? "CBXpcConnection has no sendSyncMsg:args:" : "sendSyncMsg:args: does not return an object");
		return;
	}
	original = (id (*)(id, SEL, long, id))method_setImplementation(method, (IMP)send_sync);
	say("%s: CoreBluetooth's synchronous requests (%s) answered with nothing at once: bluetoothd never answers here\n",
	    getprogname(), types);
}
