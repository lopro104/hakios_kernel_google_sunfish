/*
 * HakiosWLAN: the registry entries by which Darwin finds the Wi-Fi interface.
 *
 * en0 is made with the BSD interface KPI (bsd/dev/board/net.c) and has no IOKit object behind
 * it of its own; Darwin looks for two, as IO80211Family would have made them:
 *
 *   - wifid's device is whatever service has the property IO80211InterfaceRole =
 *     "Infrastructure", and IO80211.framework binds to an interface through a service whose
 *     IOInterfaceName is the interface's name. The service has no user client, on purpose:
 *     the framework's attempt to open one fails, it says "Falling back to IOCTL path", and
 *     from then on every request is an ioctl on a socket, which drivers/wifi/hakios_apple80211.c
 *     answers.
 *   - SystemConfiguration (SCNetworkInterfaceCopyAll) lists the network interfaces it finds as
 *     objects of the class IONetworkInterface, and calls one a Wi-Fi interface when its parent
 *     is of the class IO80211Controller; type, unit, name and built-in-ness are properties of
 *     the interface, the hardware address one of the controller. configd makes a network
 *     service (DHCP and the rest) for an interface it has listed, and only an interface with a
 *     service can be the one the system routes through -- which wifid waits for after a join
 *     ("failed to become routable interface") before Settings ticks the network.
 *
 *   - MobileGestalt, which lsd asks for the Wi-Fi address of every bundle it registers, looks the
 *     address up as the property local-mac-address of the device tree's "wlan" node, as a phone
 *     has it; without that it waits, up to 5 s every time, for a service of the class
 *     IONetworkController under that node. With neither, each such question cost 5 s, and a
 *     LaunchServices database rebuilt in full (a first boot on an empty data volume) takes hours,
 *     SpringBoard waiting. (Found by the ios-sapphire port, patches 0157 and 0158, which carries
 *     this file on: github.com/Angelpro09xd/ios-sapphire, APSL 2.0.)
 *
 * So: a controller of the class IO80211Controller -- an IOEthernetController and so an
 * IONetworkController, as in IO80211Family -- under the "wlan" node (the platform when there is
 * none), the radio's address on that node as local-mac-address, and below the controller one
 * object that is both, an IONetworkInterface with wifid's properties. The classes are ours, named
 * as IO80211Family and IONetworkingFamily name theirs; none has anything but properties.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>

extern "C" void HakiosWLANStart(const char * interface, const uint8_t * address);
extern "C" void sm7150_wlan_sleep(bool asleep);
extern "C" uint32_t hakios_sleep_save;          /* boot-arg sleep_save (osfmk/arm64/psci_smp.c) */

/* The power manager's notice to drivers: before the system sleeps, and once it is awake. */
static IOReturn
hakios_wlan_power(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
	if ((hakios_sleep_save & 1) && type == kIOMessageSystemWillSleep) {
		sm7150_wlan_sleep(true);
	} else if ((hakios_sleep_save & 1) && type == kIOMessageSystemHasPoweredOn) {
		sm7150_wlan_sleep(false);
	}
	return kIOReturnSuccess;        /* (nothing to wait for) */
}

class IONetworkController : public IOService
{
	OSDeclareDefaultStructors(IONetworkController);
};

OSDefineMetaClassAndStructors(IONetworkController, IOService);

class IOEthernetController : public IONetworkController
{
	OSDeclareDefaultStructors(IOEthernetController);
};

OSDefineMetaClassAndStructors(IOEthernetController, IONetworkController);

class IO80211Controller : public IOEthernetController
{
	OSDeclareDefaultStructors(IO80211Controller);
};

OSDefineMetaClassAndStructors(IO80211Controller, IOEthernetController);

class IONetworkInterface : public IOService
{
	OSDeclareDefaultStructors(IONetworkInterface);
};

OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class HakiosWLAN : public IONetworkInterface
{
	OSDeclareDefaultStructors(HakiosWLAN);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosWLAN, IONetworkInterface);

/* There is none (see the top); that somebody asked shows that the service was found. */
IOReturn
HakiosWLAN::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (said++ < 8) {
		IOLog("HakiosWLAN: a user client of type %u is asked for: there is none\n", (unsigned) type);
	}
	return kIOReturnUnsupported;
}

/* attach, start, register: the service, or NULL */
static IOService *
publish(IOService * service, IOService * provider, const char * name)
{
	if (service == NULL || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	service->setName(name);
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	return service;
}

/* An access point's interface (Personal Hotspot): a service of its own beside the radio's, as the Pixel 5 port found wifid wants it. */
class IO80211VirtualInterface : public IOService
{
	OSDeclareDefaultStructors(IO80211VirtualInterface);
};
OSDefineMetaClassAndStructors(IO80211VirtualInterface, IOService);

static IOService * gWLANController;     /* kept: what the interfaces hang from */

extern "C" void HakiosWLANStartVirtual(const char * interface, unsigned unit, const uint8_t * address);

void
HakiosWLANStartVirtual(const char * interface, unsigned unit, const uint8_t * address)
{
	IO80211VirtualInterface * service = OSTypeAlloc(IO80211VirtualInterface);
	OSNumber * number;
	OSData * mac;

	if (gWLANController == NULL || service == NULL || !service->init()) {
		OSSafeReleaseNULL(service);
		IOLog("HakiosWLAN: no service for %s\n", interface);
		return;
	}
	service->setProperty("IOInterfaceName", interface);
	service->setProperty("BSD Name", interface);
	service->setProperty("IOInterfaceNamePrefix", "ap");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		service->setProperty("IOInterfaceType", number);
		number->release();
	}
	if ((number = OSNumber::withNumber(unit, 32)) != NULL) {
		service->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		service->setProperty("IOMACAddress", mac);
		mac->release();
	}
	service->setProperty("IOBuiltin", true);
	service->setProperty("IO80211InterfaceRole", "AP");
	service->setProperty("IO80211VirtualInterfaceRole", "SoftAP");
	if (publish(service, gWLANController, "HakiosWLANAP") != NULL) {
		service->release();
	}
}

/* Once, when the interface of a radio exists. */
void
HakiosWLANStart(const char * interface, const uint8_t * address)
{
	static bool started;

	/*
	 * (net.c calls this for every wireless link it attaches: a second -- a re-attach -- made a second controller under the
	 * same "wlan" node, both interfaces marked primary. The first one stands for the radio.)
	 */
	if (OSCompareAndSwap8(0, 1, (volatile UInt8 *) &started) == false) {
		IOLog("HakiosWLAN: %s: the radio's services are there already\n", interface);
		return;
	}
	IOService * platform = IOService::getPlatform();
	OSDictionary * match = IOService::nameMatching("wlan");
	IOService * node = match != NULL ? IOService::copyMatchingService(match) : NULL;   /* the device tree's */
	IO80211Controller * controller = OSTypeAlloc(IO80211Controller);
	HakiosWLAN * wlan = OSTypeAlloc(HakiosWLAN);
	OSData * mac;
	OSNumber * number;
	unsigned long long unit = 0;

	if (platform == NULL || controller == NULL || wlan == NULL || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		OSSafeReleaseNULL(node);
		OSSafeReleaseNULL(match);
		IOLog("HakiosWLAN: cannot create the services\n");
		started = 0;                    /* (nothing made: the next attach tries again) */
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		if (node != NULL) {
			node->setProperty("local-mac-address", mac);     /* where MobileGestalt reads it first */
		}
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	OSSafeReleaseNULL(match);
	controller = (IO80211Controller *) publish(controller, node != NULL ? node : platform, "HakiosWLANController");
	OSSafeReleaseNULL(node);
	if (controller == NULL) {
		wlan->release();
		IOLog("HakiosWLAN: the controller did not start\n");
		started = 0;                    /* (no controller under the node: the next attach tries again) */
		return;
	}

	wlan->setProperty("IOInterfaceName", interface);
	wlan->setProperty("BSD Name", interface);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		wlan->setProperty("IOInterfaceType", number);
		number->release();
	}
	/* (the whole number after "en": en10's unit is 10, not 1) */
	for (const char * digit = interface + 2; *digit >= '0' && *digit <= '9'; digit++) {
		unit = unit * 10 + (unsigned long long) (*digit - '0');
	}
	if ((number = OSNumber::withNumber(unit, 32)) != NULL) {
		wlan->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	wlan->setProperty("IOBuiltin", true);
	wlan->setProperty("IOPrimaryInterface", true);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
	if (publish(wlan, controller, "HakiosWLAN") == NULL) {
		IOLog("HakiosWLAN: the service did not start\n");
	} else {
		wlan->release();
	}
	gWLANController = controller;           /* (its reference with it) */
	if (registerPrioritySleepWakeInterest(hakios_wlan_power, NULL) == NULL) {
		IOLog("HakiosWLAN: no notice of the system's sleep: the radio stays as it is\n");
	}
}
