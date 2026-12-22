/*
 * AppleUSBDeviceMux: what lockdownd looks for in the I/O registry before it talks to anybody. It takes a connection from
 * this phone's own loopback -- which is how a computer's connections over the cable arrive -- only while a service of
 * this class is there ("Peer is unsafe (usbmux is not connected to host)" otherwise), and it listens for the service's
 * coming and its messages. So the service is there exactly while a computer has configured the phone on the cable
 * (board/sm7150_usb.c calls HakiosUSBHost()), and never as a stand-in: that check keeps programs on the phone, and
 * whoever reaches its loopback, away from pairing.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>

extern "C" void HakiosUSBHost(bool there);

class AppleUSBDeviceMux : public IOService
{
	OSDeclareDefaultStructors(AppleUSBDeviceMux);
};

OSDefineMetaClassAndStructors(AppleUSBDeviceMux, IOService);

/* one caller at a time (board/sm7150_usb.c, under its lock) */
void
HakiosUSBHost(bool there)
{
	static AppleUSBDeviceMux * mux;
	IOService * provider = IOService::getPlatform();

	if (!there) {
		if (mux != NULL) {
			mux->terminate();
			OSSafeReleaseNULL(mux);
		}
		return;
	}
	if (mux != NULL || provider == NULL) {
		return;
	}
	mux = OSTypeAlloc(AppleUSBDeviceMux);
	if (mux == NULL || !mux->init() || !mux->attach(provider)) {
		OSSafeReleaseNULL(mux);
		return;
	}
	if (!mux->start(provider)) {
		mux->detach(provider);
		OSSafeReleaseNULL(mux);
		return;
	}
	mux->registerService();
}
