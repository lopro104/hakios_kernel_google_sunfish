/*
 * libhakios-board.dylib, inside the programs that run the modem (etc/inject.conf): the iPhone 12's board for them alone.
 *
 * Apple's radio software chooses its driver stack by the board's name: libTelephonyUtil asks MobileGestalt for
 * HWModelStr once and keeps what TelephonyUtilParseHardwareModel() makes of it. The identity here is an iPhone 11's
 * (N104AP), whose modem is an Intel one; the bridge to this phone's Qualcomm modem (drivers/iokit/QcomBaseband.cpp,
 * boot-arg baseband=1) is the iPhone 12's (D53gAP). Until 2026-12-17 the device tree said D53gAP to everybody, and the
 * audio server looked for its tunings in /Library/Audio/Tunings/D53g, which an iPhone 11's system has not got: every
 * equaliser bypassed, and the route of Camera's microphone failed (std::bad_variant_access in VirtualAudio).
 *
 * Every program that links libTelephonyUtil gets it (root26-darwin.sh): they all choose the radio's interface by it.
 * locationd, left out at first, took the Intel one: it registered with ARI (ice::Client::start) and waited for
 * ever, so its main thread and every client's synchronous question waited behind it (no Location Services row in
 * Settings, Camera's "Open Settings" doing nothing).
 *
 * So what the library has kept is made again here, by its own function, from the other name; and CommCenter's own
 * question for HWModelStr (the folder of its BCAM settings) gets it too. Nothing is done without
 * a modem (no /baseband in the device tree).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LIBRARY "/usr/lib/libTelephonyUtilDynamic.dylib"
#ifndef BOARD
#define BOARD   "D53gAP"
#endif

extern CFTypeRef MGCopyAnswer(CFStringRef question, CFDictionaryRef options);
static int given;

static CFTypeRef
hakios_copy_answer(CFStringRef question, CFDictionaryRef options)
{
	if (given && question != NULL && CFEqual(question, CFSTR("HWModelStr"))) {
		return CFRetain(CFSTR(BOARD));
	}
	return MGCopyAnswer(question, options);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *ours, *theirs; } interpose[] = {
	{ (const void *)hakios_copy_answer, (const void *)MGCopyAnswer },
};

__attribute__((constructor)) static void
start(void)
{
	io_registry_entry_t modem = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/baseband");
	uint32_t *(*get)(void), *kept, was[3], now[3] = { 0, 0, 0 };
	int (*parse)(const char *, uint32_t *);
	char line[200];
	void *library;
	int n;

	if (modem == MACH_PORT_NULL) {
		return;
	}
	IOObjectRelease(modem);
	library = dlopen(LIBRARY, RTLD_LAZY);
	get = library != NULL ? (uint32_t *(*)(void))dlsym(library, "TelephonyCapabilitiesGetHardwareModel") : NULL;
	parse = library != NULL ? (int (*)(const char *, uint32_t *))dlsym(library, "TelephonyUtilParseHardwareModel") : NULL;
	if (get == NULL || parse == NULL || (kept = get()) == NULL || !(parse(BOARD, now) & 1)) {
		n = snprintf(line, sizeof(line), "hakios: %s: the modem's board " BOARD " NOT given (library %d, functions %d %d)\n",
		    getprogname(), library != NULL, get != NULL, parse != NULL);
	} else {
		memcpy(was, kept, sizeof(was));
		memcpy(kept, now, sizeof(now));
		given = 1;
		n = snprintf(line, sizeof(line), "hakios: %s: the modem's board " BOARD ": %u.%u.%u, was %u.%u.%u\n", getprogname(),
		    now[0], now[1], now[2], was[0], was[1], was[2]);
	}
	write(2, line, (size_t)n);
}
