/*
 * Settings' Auto-Brightness switch. MobileGestalt's "ambient-light-sensor" is whether an IOService with PrimaryUsagePage
 * 0xff00 and PrimaryUsage 4 exists (Evsio0n/instantnoodle-xnu, 20F66; the 16.5 port's hakios.cmdbright.cpp did the same
 * on the Pixel 4a). Without it Settings > Accessibility > Display & Text Size has no Auto-Brightness row, and
 * hw.backlight.auto (drivers/board/backlight.c) is never switched on, though the Pixel 4a's TCS3701 readings reach
 * hw.backlight.lux (hakios-sensors). A plain service, not a HID one: CoreBrightness, which took down backboardd on a light
 * sensor HID service of ours, looks only at HID services.
 *
 * Published at boot with boot-arg sns=2 (the DSP's sensors), before anything asks MobileGestalt: the readings themselves
 * come minutes later.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>

class HakiosLightSensor : public IOService
{
	OSDeclareDefaultStructors(HakiosLightSensor);
};

OSDefineMetaClassAndStructors(HakiosLightSensor, IOService);

extern "C" void HakiosLightSensorPublish(IOService * platform);

void
HakiosLightSensorPublish(IOService * platform)
{
	HakiosLightSensor * sensor;
	uint32_t sns = 0;

	if (!PE_parse_boot_argn("sns", &sns, sizeof(sns)) || sns < 2 || platform == NULL) {
		return;
	}
	if ((sensor = OSTypeAlloc(HakiosLightSensor)) == NULL || !sensor->init()) {
		OSSafeReleaseNULL(sensor);
		return;
	}
	sensor->setProperty("PrimaryUsagePage", 0xff00ULL, 32);
	sensor->setProperty("PrimaryUsage", 4ULL, 32);
	sensor->setName("als");
	if (sensor->attach(platform)) {
		sensor->registerService();
		IOLog("HakiosLightSensor: published (PrimaryUsagePage 0xff00, PrimaryUsage 4): Settings' Auto-Brightness switch\n");
	}
	OSSafeReleaseNULL(sensor);
}
