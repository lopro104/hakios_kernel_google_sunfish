/*
 * libhakios-motion: CoreMotion told the truth about the motion hardware -- there is no sensor processor here.
 *
 * CoreMotion runs in each of its clients (an application, SpringBoard and the posters for the wallpaper's tilt,
 * locationd), and CLDeviceMotion::enableSensorFusionWithMode (24C65 0x1a8d4a000) builds a device-motion mode on the
 * iPhone's sensor processor's fusion where CLPlatformInfo's motion capabilities say there is one: bit 5
 * (CLSensorFusionService6AxisSPU, the vendor service {0xff0c, 5} through IOHIDServiceClientFastPath) or bit 6, and on
 * the application processor's own fusion (CLSensorFusionService6AxisAP: the accelerometer {0xff00, 3} and gyroscope
 * {0xff00, 9} services backboardd has here) only where neither is set. The capabilities are a constant for each
 * hardware model (queryMotionCaps' dispatch_once block, 0x1a8d59d38), and the iPhone 11's have both bits: here the
 * SPU services do not exist, the fusion fails to open ("[FastPath] Failed to open because of null service ref"), and
 * CMDeviceMotion never comes -- no Level, no compass, no tilting wallpaper.
 *
 * CoreMotion's own asserts name the two: bit 5 is motionCaps().deviceMotion6Service, bit 6 deviceMotionService. Of
 * the getter's 98 callers, those that test either bit within 40 instructions of the call (12-18) are those asserts,
 * in the SPU-only CLCompass7 and 6-axis service, and showDeviceMovementDisplay; none is for hardware we have. A test
 * further on (as the fusion's own, 77 instructions after its call) is not ruled out by that.
 *
 * Bit 7 is the processor's device motion with the compass in it ({0xff0c, 8} where bit 6's is {0xff0c, 4}). It has two
 * readers: CLCompass7 itself, and the choice of compass (0x1a8d3b3e8: bit 7 or bit 6), which makes CLCompass7 and not
 * CLCompass6, the one on the raw accelerometer, gyroscope and magnetometer. CLCompass7 asserts bit 6: with only 5 and 6
 * cleared, whoever wanted a heading was aborted ("CLCompass7 requires deviceMotionService": Compass.app, 12-22).
 *
 * So the three bits are cleared in the value the getter (0x1a8d3b5bc) keeps after its first call, once, at load. Bit 5
 * alone is not enough: bit 6's path needs a service we do not have either (measured 12-18: with bit 5 alone, 0
 * device-motion updates; with both, 85 in 6 s and gravity right). locationd's own copy of the choice is changed in
 * its text (inject_locationd_gnss.c, fusion6/fusion9); this is the same fact for everyone else's CoreMotion.
 *
 * The getter is called first, so the value is CoreMotion's own; then its code and its value are checked against what
 * 24C65 has, and on any other build nothing is touched (one line says so).
 */
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SPU_CAPS        ((1ULL << 5) | (1ULL << 6) | (1ULL << 7))

#if defined(HAKIOS_24C65)
#define CAPS_GETTER     0x1a8d3b5bcULL  /* CLPlatformInfo's motion capabilities: (x0 the mask, w1 a flag) */
#if defined(HAKIOS_24C101)              /* iOS 27.3.1: the same code, the value moved */
#define CAPS_VALUE      0x1ee12da58ULL
static const uint32_t getter_code[] = { 0xd0229f88, 0xf9452908, 0xb100051f, 0x540000c1 };
#else
#define CAPS_VALUE      0x1ee12da98ULL  /* where the getter keeps the mask (CoreMotion __DATA_DIRTY) */
static const uint32_t getter_code[] = { 0xd0229f88, 0xf9454908, 0xb100051f, 0x540000c1 };
#endif
#endif

static void
say(const char *what)
{
	char line[256];
	int n = snprintf(line, sizeof(line), "hakios-motion[%d]: %s\n", getpid(), what);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);   /* (an app's or daemon's stderr is /dev/null) */

	if (n > 0 && fd >= 0) {
		(void)write(fd, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
	}
	if (fd >= 0) {
		close(fd);
	}
}

__attribute__((constructor))
static void
motion_start(void)
{
#if defined(HAKIOS_24C65)
	intptr_t slide = -1;

	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);

		if (name != NULL && strcmp(name, "/System/Library/Frameworks/CoreMotion.framework/CoreMotion") == 0) {
			slide = _dyld_get_image_vmaddr_slide(i);
			break;
		}
	}
	if (slide == -1) {
		return;                 /* (linked to it, so never: but a program without CoreMotion has nothing to fix) */
	}
	if (memcmp((const void *)(CAPS_GETTER + slide), getter_code, sizeof(getter_code)) != 0) {
		say("CoreMotion is not 24C65's: its motion capabilities left as they are");
		return;
	}
	uint64_t (*getter)(void) = (uint64_t (*)(void))(CAPS_GETTER + slide);
	volatile uint64_t *value = (volatile uint64_t *)(CAPS_VALUE + slide);
	uint64_t caps = getter();

	if (*value != caps) {
		say("CoreMotion's motion capabilities are not where 24C65 keeps them: left as they are");
		return;
	}
	*value = caps & ~SPU_CAPS;
#endif
}
