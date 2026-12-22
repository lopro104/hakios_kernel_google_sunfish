/*
 * AppleUSBDeviceMux: what lockdownd looks for in the I/O registry before it talks to anybody. It takes a connection from
 * this phone's own loopback -- which is how a computer's connections over the cable arrive -- only while a service of
 * this class is there ("Peer is unsafe (usbmux is not connected to host)" otherwise), and it listens for the service's
 * coming and its messages (below). So the service is there exactly while a computer has configured the phone on the cable
 * (board/sm7150_usb.c calls HakiosUSBHost()), and never as a stand-in: that check keeps programs on the phone, and
 * whoever reaches its loopback, away from pairing.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>

extern "C" void HakiosUSBHost(bool there);

/* the message lockdownd waits for before it asks "Trust This Computer?": its argument 1, a computer is there; 0, it went */
enum { kMuxHostMessage = (int)0xe3ff8201 };

class AppleUSBDeviceMux : public IOService
{
	OSDeclareDefaultStructors(AppleUSBDeviceMux);

	thread_call_t call;

	static void say(thread_call_param_t p0, thread_call_param_t p1);

public:
	virtual bool init(OSDictionary * dictionary = NULL) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IONotifier * registerInterest(const OSSymbol * type, IOServiceInterestHandler handler, void * target,
	    void * ref) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleUSBDeviceMux, IOService);

bool
AppleUSBDeviceMux::init(OSDictionary * dictionary)
{
	if (!IOService::init(dictionary)) {
		return false;
	}
	call = thread_call_allocate(&AppleUSBDeviceMux::say, this);
	return call != NULL;
}

void
AppleUSBDeviceMux::free(void)
{
	if (call != NULL) {
		thread_call_free(call);
		call = NULL;
	}
	IOService::free();
}

void
AppleUSBDeviceMux::say(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	AppleUSBDeviceMux * me = (AppleUSBDeviceMux *)p0;

	if (!me->isInactive()) {
		me->messageClients(kMuxHostMessage, (void *)1);
	}
	me->release();
}

/*
 * This service is there only while a computer is, so whoever asks to hear of it comes after the computer did: it is told
 * then, a moment later, when its own end is ready to hear.
 */
IONotifier *
AppleUSBDeviceMux::registerInterest(const OSSymbol * type, IOServiceInterestHandler handler, void * target, void * ref)
{
	IONotifier * notifier = IOService::registerInterest(type, handler, target, ref);

	if (notifier != NULL && type == gIOGeneralInterest) {
		uint64_t deadline;

		clock_interval_to_deadline(100, kMillisecondScale, &deadline);
		retain();
		if (thread_call_enter_delayed(call, deadline)) {
			release();              /* (it was on its way already) */
		}
	}
	return notifier;
}

/* one caller at a time (board/sm7150_usb.c, under its lock) */
void
HakiosUSBHost(bool there)
{
	static AppleUSBDeviceMux * mux;
	IOService * provider = IOService::getPlatform();

	if (!there) {
		if (mux != NULL) {
			mux->messageClients(kMuxHostMessage, (void *)0);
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
