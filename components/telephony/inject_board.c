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
 * The product's identity is asked for apart from the board's name: MGGetProductType and MGIsDeviceOfType look the
 * phone up by the 20 bytes of IODeviceTree:/product's product-id (MobileGestalt's ProductHash), which say iPhone 11.
 * WirelessRadioManagerd chose the Intel modem's coexistence driver by it and waited for ever for an answer from ARI
 * (com.apple.commcenter.ari.rt.xpc), which CommCenter, running as the iPhone 12's, never gives -- as on an iPhone 12,
 * where nobody asks. So these two answer as the iPhone 12 as well, where this library is (D53gAP's product-id from its
 * device tree, 24B119; its entry in MobileGestalt's table, 27.3: product type 0x45aec720).
 *
 * So what the library has kept is made again here, by its own function, from the other name; and CommCenter's own
 * question for HWModelStr (the folder of its BCAM settings) gets it too. Nothing is done without
 * a modem (no /baseband in the device tree).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdbool.h>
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
extern bool MGIsDeviceOfType(const void *product_id);
extern uint64_t MGGetProductType(void);
static int given;

/* D53gAP's /product product-id (DeviceTree.d53gap, 24B119) and its product type in libMobileGestalt's table (27.3) */
static const uint8_t board_product_id[20] = {
	0x12, 0x97, 0x87, 0x0a, 0xe4, 0x30, 0x05, 0x07, 0x65, 0xcd, 0xaf, 0xf7, 0x6c, 0x19, 0x98, 0x21, 0x1f, 0x07, 0x22, 0x1a,
};
#define BOARD_PRODUCT_TYPE      0x45aec720ULL

/* (not in gpsd: it chooses its GNSS chip's settings by the product, and with the iPhone 12's it crashed at start, every
 * boot, 12-17 -- its board name it keeps, as before) */
static int product_given;

static bool
hakios_is_device_of_type(const void *product_id)
{
	if (product_given) {
		return product_id != NULL && memcmp(product_id, board_product_id, sizeof(board_product_id)) == 0;
	}
	return MGIsDeviceOfType(product_id);
}

static uint64_t
hakios_get_product_type(void)
{
	return product_given ? BOARD_PRODUCT_TYPE : MGGetProductType();
}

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
	{ (const void *)hakios_is_device_of_type, (const void *)MGIsDeviceOfType },
	{ (const void *)hakios_get_product_type, (const void *)MGGetProductType },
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
		product_given = strcmp(getprogname(), "gpsd") != 0;
		n = snprintf(line, sizeof(line), "hakios: %s: the modem's board " BOARD ": %u.%u.%u, was %u.%u.%u\n", getprogname(),
		    now[0], now[1], now[2], was[0], was[1], was[2]);
	}
	write(2, line, (size_t)n);
}
