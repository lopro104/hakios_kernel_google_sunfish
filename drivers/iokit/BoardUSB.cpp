/*
 * AppleUSBDeviceMux: what lockdownd looks for in the I/O registry before it talks to anybody. It takes a connection from
 * this phone's own loopback -- which is how a computer's connections over the cable arrive -- only while a service of
 * this class is there ("Peer is unsafe (usbmux is not connected to host)" otherwise), and it listens for the service's
 * coming and its messages (below). So the service is there exactly while a computer has configured the phone on the cable
 * (board/sm7150_usb.c calls HakiosUSBHost()), and never as a stand-in: that check keeps programs on the phone, and
 * whoever reaches its loopback, away from pairing.
 *
 * IOUSBDeviceInterface (at the end): the camera a computer sees, for iOS's own ptpd, which has the photos and minds the
 * lock and "Trust This Computer?" itself.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread_call.h>
#include <kern/ipc_mig.h>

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

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOUSBDeviceInterface: one function of the USB device, as iOS's own IOUSBDeviceFamily offers it to a program. launchd
 * starts /usr/libexec/ptpd when one with USBDeviceFunction "PTP" is registered; the program makes its three pipes, waits
 * for the message that a computer is there, and then reads commands and writes answers (IOUSBDeviceLib, in the shared
 * cache; the calls' numbers and arguments are that library's). The descriptors are not the program's here but the board's
 * (board/sm7150_usb.c), which are the ones ptpd asks for: 06/01/01, bulk out, bulk in, interrupt in.
 *
 * The service is always there; IsActive says whether a computer is.
 */
extern "C" void HakiosUSBCameraHost(bool there);
extern "C" void HakiosUSBCameraDone(unsigned pipe, uint64_t ticket, bool well, uint32_t length);
extern "C" bool hakios_usb_camera_move(unsigned pipe, void * bytes, uint32_t length, uint64_t ticket);
extern "C" void hakios_usb_camera_drop(unsigned pipe);
extern "C" void hakios_usb_camera_stall(unsigned pipe);

enum { kInterfaceActive = (int)0xe3ff8110, kInterfaceNotActive = (int)0xe3ff8111 };
enum { kSpeedHigh = 2 };
/* (ptpd takes three buffers each time a computer comes, and gives none back until it ends) */
enum { kPipes = 3, kBuffers = 96, kBufferLargest = 4 << 20, kBuffersTogether = 32 << 20 };

class IOUSBDeviceInterfaceUserClient;

/* gCameraLock is never held while the board's lock is asked for by HakiosUSBCameraHost()'s caller: that one takes none */
static LCK_GRP_DECLARE(gCameraGroup, "hakios-usb-camera");
static LCK_MTX_DECLARE(gCameraLock, &gCameraGroup);
static IOUSBDeviceInterfaceUserClient * gCameraClient;          /* who has it open (under gCameraLock) */
static _Atomic bool gCameraHost;
static _Atomic uint32_t gCameraChanges;
static mach_port_t gCameraDemand;                                /* (under gCameraLock; stays when its program ends) */
static thread_call_t gCameraCall;

class IOUSBDeviceInterface : public IOService
{
	OSDeclareDefaultStructors(IOUSBDeviceInterface);
};

OSDefineMetaClassAndStructors(IOUSBDeviceInterface, IOService);

class IOUSBDeviceInterfaceUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOUSBDeviceInterfaceUserClient);

public:
	/* (all under gCameraLock) */
	struct {
		bool               busy, waited, done, well;    /* waited: by a call that sleeps for it */
		uint32_t           length, buffer;
		uint64_t           ticket;
		OSAsyncReference64 reference;
	} fPipes[kPipes];
	struct {
		IOBufferMemoryDescriptor * memory;
		IOMemoryMap *              map;
	} fBuffers[kBuffers];
	uint64_t           fBufferBytes;
	OSAsyncReference64 fCommands;           /* where class commands would be told; kept to be given back */
	task_t             fTask;
	uint64_t           fTicket;

	static void tell(OSAsyncReference64 reference, IOReturn result, io_user_reference_t length);

	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;

private:
	IOReturn move(unsigned pipe, IOExternalMethodArguments * args);
	IOReturn createBuffer(IOExternalMethodArguments * args);
	void letGo(void);
};

OSDefineMetaClassAndStructors(IOUSBDeviceInterfaceUserClient, IOUserClient);

bool
IOUSBDeviceInterfaceUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

void
IOUSBDeviceInterfaceUserClient::free(void)
{
	letGo();
	for (unsigned i = 0; i < kBuffers; i++) {
		OSSafeReleaseNULL(fBuffers[i].map);
		OSSafeReleaseNULL(fBuffers[i].memory);
	}
	if (fCommands[0] != 0) {
		releaseAsyncReference64(fCommands);
		fCommands[0] = 0;
	}
	if (fTask != TASK_NULL) {
		task_deallocate(fTask);
		fTask = TASK_NULL;
	}
	IOUserClient::free();
}

/* nobody has the interface open any more: what is under way is dropped before its buffers can go */
void
IOUSBDeviceInterfaceUserClient::letGo(void)
{
	bool had;

	lck_mtx_lock(&gCameraLock);
	had = gCameraClient == this;
	if (had) {
		gCameraClient = NULL;
	}
	lck_mtx_unlock(&gCameraLock);
	if (!had) {
		return;
	}
	for (unsigned i = 0; i < kPipes; i++) {
		OSAsyncReference64 reference = {};

		hakios_usb_camera_drop(i);
		lck_mtx_lock(&gCameraLock);
		if (fPipes[i].busy && fPipes[i].waited) {
			fPipes[i].done = true;
			fPipes[i].well = false;
			thread_wakeup(&fPipes[i]);
		} else if (fPipes[i].busy) {
			bcopy(fPipes[i].reference, reference, sizeof(reference));
			fPipes[i].busy = false;
		}
		lck_mtx_unlock(&gCameraLock);
		if (reference[0] != 0) {
			releaseAsyncReference64(reference);
		}
	}
}

IOReturn
IOUSBDeviceInterfaceUserClient::clientClose(void)
{
	letGo();
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* registerForDemandLaunch(): the port that has launchd start the program when a computer comes */
IOReturn
IOUSBDeviceInterfaceUserClient::registerNotificationPort(mach_port_t port, __unused UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old;

	lck_mtx_lock(&gCameraLock);
	if (gCameraClient == this) {
		old = gCameraDemand;
		gCameraDemand = port;
		lck_mtx_unlock(&gCameraLock);
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
		return kIOReturnSuccess;
	}
	lck_mtx_unlock(&gCameraLock);
	return kIOReturnNotOpen;                /* (the caller gives the port back then) */
}

/* a pipe's number, a buffer's, how many bytes, how long at most (ms; 0: for ever): at once, or told when it is done */
IOReturn
IOUSBDeviceInterfaceUserClient::move(unsigned direction, IOExternalMethodArguments * args)
{
	const uint64_t pipe = args->scalarInputCount == 4 ? args->scalarInput[0] - 1 : kPipes;
	const uint64_t token = args->scalarInputCount == 4 ? args->scalarInput[1] - 1 : kBuffers;
	const bool async = args->asyncWakePort != MACH_PORT_NULL;
	IOBufferMemoryDescriptor * memory;
	uint64_t ticket, length, deadline;
	IOReturn ret = kIOReturnSuccess;

	if (pipe >= kPipes || token >= kBuffers || (pipe == 0) != (direction == 0) || (!async && args->scalarOutputCount != 1)) {
		return kIOReturnBadArgument;
	}
	length = args->scalarInput[2];
	lck_mtx_lock(&gCameraLock);
	memory = fBuffers[token].memory;
	if (gCameraClient != this) {
		ret = kIOReturnNotOpen;
	} else if (memory == NULL || length > memory->getCapacity()) {
		ret = kIOReturnBadArgument;
	} else if (fPipes[pipe].busy) {
		ret = kIOReturnBusy;
	}
	if (ret != kIOReturnSuccess) {
		lck_mtx_unlock(&gCameraLock);
		return ret;
	}
	fPipes[pipe].busy = true;
	fPipes[pipe].waited = !async;
	fPipes[pipe].done = false;
	fPipes[pipe].buffer = (uint32_t)token;
	fPipes[pipe].ticket = ticket = ++fTicket;
	if (async) {
		bcopy(args->asyncReference, fPipes[pipe].reference, sizeof(OSAsyncReference64));
	}
	memory->retain();
	lck_mtx_unlock(&gCameraLock);

	if (!hakios_usb_camera_move((unsigned)pipe, memory->getBytesNoCopy(), (uint32_t)length, ticket)) {
		lck_mtx_lock(&gCameraLock);
		/* (not busy: letGo() came between, and gave an asynchronous call's port back. With a refusal it would go twice) */
		ret = fPipes[pipe].busy ? kIOReturnNotReady : kIOReturnSuccess;
		fPipes[pipe].busy = false;
		lck_mtx_unlock(&gCameraLock);
		memory->release();
		return ret;                     /* (an asynchronous call's port goes with the refusal: externalMethod()) */
	}
	if (async) {
		memory->release();              /* (the buffer cannot go before the transfer: 0x13 and letGo() drop that first) */
		return kIOReturnSuccess;
	}

	clock_interval_to_deadline(args->scalarInput[3] != 0 && args->scalarInput[3] < 60000 ? (uint32_t)args->scalarInput[3] : 60000, kMillisecondScale, &deadline);
	lck_mtx_lock(&gCameraLock);
	while (!fPipes[pipe].done) {
		if (lck_mtx_sleep_deadline(&gCameraLock, LCK_SLEEP_DEFAULT, &fPipes[pipe], THREAD_ABORTSAFE, deadline) != THREAD_AWAKENED &&
		    !fPipes[pipe].done) {
			lck_mtx_unlock(&gCameraLock);
			hakios_usb_camera_drop((unsigned)pipe);
			lck_mtx_lock(&gCameraLock);
			fPipes[pipe].done = true;
			fPipes[pipe].well = false;
			fPipes[pipe].length = 0;
			ret = kIOReturnTimeout;
		}
	}
	if (ret == kIOReturnSuccess && !fPipes[pipe].well) {
		ret = kIOReturnAborted;
	}
	args->scalarOutput[0] = fPipes[pipe].length;
	fPipes[pipe].busy = false;
	fPipes[pipe].ticket = 0;
	lck_mtx_unlock(&gCameraLock);
	memory->release();
	return ret;
}

IOReturn
IOUSBDeviceInterfaceUserClient::createBuffer(IOExternalMethodArguments * args)
{
	IOBufferMemoryDescriptor * memory;
	IOMemoryMap * map;
	unsigned i;

	if (args->scalarInputCount != 1 || args->scalarOutputCount != 3 || args->scalarInput[0] == 0 ||
	    args->scalarInput[0] > kBufferLargest) {
		return kIOReturnBadArgument;
	}
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
	    round_page((vm_size_t)args->scalarInput[0]), PAGE_SIZE);
	if (memory == NULL) {
		return kIOReturnNoMemory;
	}
	bzero(memory->getBytesNoCopy(), memory->getCapacity());
	map = memory->createMappingInTask(fTask, 0, kIOMapAnywhere);
	if (map == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	lck_mtx_lock(&gCameraLock);
	for (i = 0; i < kBuffers && fBuffers[i].memory != NULL; i++) {
	}
	if (fBufferBytes + memory->getCapacity() > kBuffersTogether) {
		i = kBuffers;
	}
	if (i < kBuffers) {
		fBufferBytes += memory->getCapacity();
		fBuffers[i].memory = memory;
		fBuffers[i].map = map;
	}
	lck_mtx_unlock(&gCameraLock);
	if (i == kBuffers) {
		map->release();
		memory->release();
		return kIOReturnNoResources;
	}
	args->scalarOutput[0] = map->getAddress();
	args->scalarOutput[1] = args->scalarInput[0];
	args->scalarOutput[2] = i + 1;
	return kIOReturnSuccess;
}

IOReturn
IOUSBDeviceInterfaceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    __unused IOExternalMethodDispatch * dispatch, __unused OSObject * target, __unused void * reference)
{
	const uint64_t * in = args->scalarInput;
	const uint32_t n = args->scalarInputCount;
	uint64_t * out = args->scalarOutput;
	IOReturn ret = kIOReturnSuccess;

	switch (selector) {
	case 0:         /* open(options): its one user at a time */
		lck_mtx_lock(&gCameraLock);
		if (gCameraClient == NULL) {
			gCameraClient = this;
		} else if (gCameraClient != this) {
			ret = kIOReturnExclusiveAccess;
		}
		lck_mtx_unlock(&gCameraLock);
		if (ret == kIOReturnSuccess && args->scalarOutputCount != 0) {
			out[0] = 0;
		}
		return ret;
	case 1:
		letGo();
		if (args->scalarOutputCount != 0) {
			out[0] = 0;
		}
		return kIOReturnSuccess;
	case 2:         /* the words and numbers of its descriptors, which are the board's already */
	case 3:
	case 4:
	case 5:
	case 6:
	case 7:
	case 0xb:       /* the configuration committed, and unlocked */
	case 0x17:
	case 0x1b:      /* a pipe's property: ours have none */
	case 0x1c:      /* "it took too long": for a log */
		return kIOReturnSuccess;
	case 8:         /* class commands: the board answers how the camera stands, and has no others to tell */
		if (args->asyncWakePort == MACH_PORT_NULL) {
			return kIOReturnBadArgument;
		}
		lck_mtx_lock(&gCameraLock);
		if (fCommands[0] != 0) {
			ret = kIOReturnBusy;
		} else {
			bcopy(args->asyncReference, fCommands, sizeof(fCommands));
		}
		lck_mtx_unlock(&gCameraLock);
		return ret;
	case 0xa:       /* createPipe(type, direction, largest packet, interval, ..): the board's three, by what they are */
	case 0x19:      /* findPipe(type, direction, ..) */
		if (n < 2 || args->scalarOutputCount != 1) {
			return kIOReturnBadArgument;
		}
		if (in[0] == 2 && in[1] <= 1) {
			out[0] = 1 + in[1];
		} else if (in[0] == 3 && in[1] == 1) {
			out[0] = 3;
		} else {
			return kIOReturnUnsupported;
		}
		return kIOReturnSuccess;
	case 0xc:       /* setAlternateSetting: there is one */
		return n == 1 && in[0] == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
	case 0xd:
		return move(0, args);
	case 0xe:
		return move(1, args);
	case 0xf:
	case 0x10:
		if (n != 1 || in[0] == 0 || in[0] > kPipes) {
			return kIOReturnBadArgument;
		}
		lck_mtx_lock(&gCameraLock);
		ret = gCameraClient == this ? kIOReturnSuccess : kIOReturnNotOpen;
		lck_mtx_unlock(&gCameraLock);
		if (ret == kIOReturnSuccess) {
			if (selector == 0xf) {
				hakios_usb_camera_stall((unsigned)in[0] - 1);
			} else {
				hakios_usb_camera_drop((unsigned)in[0] - 1);
			}
		}
		return ret;
	case 0x11:      /* the largest packet */
		if (n != 1 || in[0] == 0 || in[0] > kPipes || args->scalarOutputCount != 1) {
			return kIOReturnBadArgument;
		}
		out[0] = in[0] == 3 ? 64 : 512;
		return kIOReturnSuccess;
	case 0x12:
		return createBuffer(args);
	case 0x13: {    /* a buffer back */
		IOBufferMemoryDescriptor * memory;
		IOMemoryMap * map;

		if (n != 1 || in[0] == 0 || in[0] > kBuffers) {
			return kIOReturnBadArgument;
		}
		lck_mtx_lock(&gCameraLock);
		ret = gCameraClient == this ? kIOReturnSuccess : kIOReturnNotOpen;
		lck_mtx_unlock(&gCameraLock);
		for (unsigned i = 0; ret == kIOReturnSuccess && i < kPipes; i++) {
			bool uses;

			lck_mtx_lock(&gCameraLock);
			uses = fPipes[i].busy && fPipes[i].buffer == in[0] - 1;
			lck_mtx_unlock(&gCameraLock);
			if (uses) {
				hakios_usb_camera_drop(i);
			}
		}
		lck_mtx_lock(&gCameraLock);
		memory = fBuffers[in[0] - 1].memory;
		map = fBuffers[in[0] - 1].map;
		fBuffers[in[0] - 1].memory = NULL;
		fBuffers[in[0] - 1].map = NULL;
		if (memory != NULL) {
			fBufferBytes -= memory->getCapacity();
		}
		lck_mtx_unlock(&gCameraLock);
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(memory);
		return kIOReturnSuccess;
	}
	case 0x14:      /* isActivated, isActive */
	case 0x18:
		for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
			out[i] = gCameraHost;
		}
		return kIOReturnSuccess;
	default:        /* 9 (a class command's answer: none was told), isochronous pipes, a buffer of the program's own */
		return kIOReturnUnsupported;
	}
}

void
IOUSBDeviceInterfaceUserClient::tell(OSAsyncReference64 reference, IOReturn result, io_user_reference_t length)
{
	(void)sendAsyncResult64(reference, result, &length, 1);
	(void)releaseAsyncReference64(reference);
}

/* the board's: a transfer is over (without its lock) */
void
HakiosUSBCameraDone(unsigned pipe, uint64_t ticket, bool well, uint32_t length)
{
	IOUSBDeviceInterfaceUserClient * client;
	OSAsyncReference64 reference = {};

	lck_mtx_lock(&gCameraLock);
	client = gCameraClient;
	if (client != NULL && client->fPipes[pipe].busy && client->fPipes[pipe].ticket == ticket) {
		if (client->fPipes[pipe].waited) {
			client->fPipes[pipe].done = true;
			client->fPipes[pipe].well = well;
			client->fPipes[pipe].length = length;
			thread_wakeup(&client->fPipes[pipe]);
		} else {
			bcopy(client->fPipes[pipe].reference, reference, sizeof(reference));
			client->fPipes[pipe].busy = false;
		}
	}
	lck_mtx_unlock(&gCameraLock);
	if (reference[0] != 0) {
		IOUSBDeviceInterfaceUserClient::tell(reference, well ? kIOReturnSuccess : kIOReturnAborted, length);
	}
}

/*
 * A computer came or went: whoever listens to the service is told as Apple's driver tells them -- lockdownd too, which
 * then knows of a computer that may only want the pictures, and asks about it -- and an empty message goes to the port
 * a program left for this (ptpd's com.apple.usbptpd.demand: launchd starts it again for that).
 */
static void
cameraHostChanged(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static IOUSBDeviceInterface * camera;
	static uint32_t seen;
	static bool told;
	IOService * provider = IOService::getPlatform();
	const uint32_t changes = gCameraChanges;
	const bool there = gCameraHost;

	if (camera == NULL) {
		OSDictionary * types;
		const OSString * library;

		if (provider == NULL) {
			uint64_t deadline;

			clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
			(void)thread_call_enter_delayed(gCameraCall, deadline);
			return;
		}
		camera = OSTypeAlloc(IOUSBDeviceInterface);
		if (camera == NULL || !camera->init()) {
			OSSafeReleaseNULL(camera);
			return;
		}
		types = OSDictionary::withCapacity(1);
		library = OSString::withCStringNoCopy("IOUSBDeviceFamily.kext/PlugIns/IOUSBDeviceLib.plugin");
		if (types != NULL && library != NULL) {
			types->setObject("9E72217E-8A60-11DB-BF57-000D936D06D2", library);
			camera->setProperty("IOCFPlugInTypes", types);
		}
		OSSafeReleaseNULL(types);
		OSSafeReleaseNULL(library);
		camera->setProperty("USBDeviceFunction", "PTP");
		camera->setProperty("IOUserClientClass", "IOUSBDeviceInterfaceUserClient");
		camera->setProperty("IsActive", kOSBooleanFalse);
		if (!camera->attach(provider)) {
			OSSafeReleaseNULL(camera);
			return;
		}
		if (!camera->start(provider)) {
			camera->detach(provider);
			OSSafeReleaseNULL(camera);
			return;
		}
		camera->registerService();
	}
	if (changes == seen && there == told) {
		return;
	}
	seen = changes;
	if (told) {
		camera->setProperty("IsActive", kOSBooleanFalse);
		camera->removeProperty("ActiveSpeed");
		camera->messageClients((UInt32)kInterfaceNotActive);
	}
	told = there;
	if (there) {
		struct { uint32_t fast, speed; uint64_t none; } active = { 1, kSpeedHigh, 0 };
		mach_msg_header_t message = {};

		camera->setProperty("IsActive", kOSBooleanTrue);
		camera->setProperty("ActiveSpeed", kSpeedHigh, 32);
		camera->messageClients((UInt32)kInterfaceActive, &active, sizeof(active));
		lck_mtx_lock(&gCameraLock);
		if (gCameraDemand != MACH_PORT_NULL) {
			message.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
			message.msgh_size = sizeof(message);
			message.msgh_remote_port = gCameraDemand;
			(void)mach_msg_send_from_kernel(&message, sizeof(message));
		}
		lck_mtx_unlock(&gCameraLock);
	}
}

/* one caller at a time, which holds the board's lock: the rest is done without it. (Called once with nobody there, too:
 * the service is there from the start, as on an iPhone) */
void
HakiosUSBCameraHost(bool there)
{
	gCameraHost = there;
	gCameraChanges++;
	if (gCameraCall == NULL) {
		gCameraCall = thread_call_allocate_with_options(cameraHostChanged, NULL, THREAD_CALL_PRIORITY_KERNEL,
		    THREAD_CALL_OPTIONS_ONCE);
	}
	if (gCameraCall != NULL) {
		(void)thread_call_enter(gCameraCall);
	}
}
