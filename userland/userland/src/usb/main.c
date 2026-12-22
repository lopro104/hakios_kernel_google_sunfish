/*
 * hakios-usb: says who this phone is to a computer on the cable, and keeps it there: the kernel's /dev/hakios-usb
 * (drivers/board/sm7150_usb.c, boot-arg usb_device=2) is a USB device for as long as this has it open. Everything the
 * computer then says is the kernel's matter (usbmux_core.h there).
 *
 * hakios-usb [VVVV:PPPP]   the USB IDs to give (hex); otherwise the boot-arg usb_id=, otherwise pid.codes' test ID. A
 *                          computer's usbmuxd looks at Apple's alone (05ac:12a8, an iPhone): for one's own phone only.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern CFTypeRef MGCopyAnswer(CFStringRef key, CFDictionaryRef options);

/* (the same in drivers/board/sm7150_usb.c) */
struct hakios_usb_identity {
	uint16_t vendor, product, release;
	uint16_t zero;
	char     maker[64], name[64], serial[64];
};
#define HAKIOS_USB_ATTACH _IOW('U', 1, struct hakios_usb_identity)

static int device;

static bool
answer(CFStringRef key, char *out, size_t size)
{
	CFTypeRef v = MGCopyAnswer(key, NULL);
	bool ok = v != NULL && CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString(v, out, (CFIndex)size, kCFStringEncodingUTF8);

	if (v != NULL) {
		CFRelease(v);
	}
	return ok;
}

static void
attach(const char *ids)
{
	struct hakios_usb_identity who = { .vendor = 0x1209, .product = 0x0001, .release = 0x0100, .maker = "HakiOS", .name = "HakiOS phone" };
	char args[2048] = "", udid[64] = "";
	size_t size = sizeof(args) - 1;
	unsigned vendor, product;
	char *d;

	if (ids == NULL && sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (d = strstr(args, "usb_id=")) != NULL) {
		ids = d + 7;
	}
	if (ids != NULL && sscanf(ids, "%4x:%4x", &vendor, &product) == 2) {
		who.vendor = (uint16_t)vendor;
		who.product = (uint16_t)product;
	}
	if (who.vendor == 0x05ac) {     /* (usbmuxd looks at no other maker's) */
		strlcpy(who.maker, "Apple Inc.", sizeof(who.maker));
		strlcpy(who.name, "iPhone", sizeof(who.name));
	}
	/* the serial number is the UDID, without its dash: what lockdownd says as well, and what the computer files us under */
	if (!answer(CFSTR("UniqueDeviceID"), udid, sizeof(udid))) {
		fprintf(stderr, "hakios-usb: no UDID\n");
		exit(1);
	}
	size = 0;
	for (d = udid; *d != 0 && size < sizeof(who.serial) - 1; d++) {
		if (*d != '-') {
			who.serial[size++] = *d;
		}
	}
	if (ioctl(device, HAKIOS_USB_ATTACH, &who) != 0) {
		perror("hakios-usb: attach");
		exit(1);
	}
}

int
main(int argc, char **argv)
{
	device = open("/dev/hakios-usb", O_RDWR);
	if (device < 0) {
		return errno == ENOENT ? 0 : 1; /* (no usb_device=2: nothing to do) */
	}
	attach(argc > 1 ? argv[1] : NULL);
	for (;;) {
		pause();
	}
}
