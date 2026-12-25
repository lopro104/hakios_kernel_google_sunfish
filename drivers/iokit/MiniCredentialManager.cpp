/*
 * MiniCredentialManager: a stand-in for Apple's AppleCredentialManager, the kernel's side of the Secure Enclave's
 * credential manager, as LocalAuthenticationCore speaks to it: coreauthd, ctkd (keys that ask for the owner), SpringBoard
 * and Settings make "contexts" there, put the passcode somebody typed into one, hand it on, and ask whether a policy is
 * met in it. credential_core.h keeps them and says who found out what; here is the service, its user client and the lock.
 *
 * The passcode typed into a context is checked by the key store (MiniAppleKeyStore.cpp), which is also the only one to say
 * that it was right. No finger and no face is ever recognised here.
 *
 * There with the boot-arg passcode= only: without a passcode to ask for, iOS is left as it was.
 * kern.hakios.credentials counts.
 */

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "MiniDrivers.h"
#include "credential_core.h"

#define CREDENTIAL_COMMAND_MOST 16384

static IOLock *                 gCredentialLock;
static struct credential_store  gCredentials;
static uint64_t                 gCredentialClients;     /* the last one's number */
static uint32_t                 gCredentialCommands;
static uint32_t                 gCredentialRefused;
static uint64_t                 gCredentialLogged[4];   /* the commands refused, each said once */

static uint64_t
credentialMilliseconds(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static const struct credential_crypto gCredentialCrypto = {
	.hmac_sha256 = board_credential_hmac_sha256,
	.aes256 = board_credential_aes256,
};

/* ---- for the key store ---- */

size_t
MiniCredentialSecret(const uint8_t * id, bool isNew, uint8_t * secret, size_t room)
{
	size_t length = 0;

	if (gCredentialLock != NULL && room >= CREDENTIAL_SECRET_MOST) {
		IOLockLock(gCredentialLock);
		length = credential_secret(&gCredentials, id, isNew, secret, credentialMilliseconds());
		IOLockUnlock(gCredentialLock);
	}
	return length;
}

bool
MiniCredentialSaysNone(const uint8_t * id)
{
	bool none = false;

	if (gCredentialLock != NULL) {
		IOLockLock(gCredentialLock);
		none = credential_says_none(&gCredentials, id);
		IOLockUnlock(gCredentialLock);
	}
	return none;
}

void
MiniCredentialPasscodeWasRight(const uint8_t * id)
{
	if (gCredentialLock != NULL) {
		IOLockLock(gCredentialLock);
		(void) credential_passcode_was_right(&gCredentials, id, credentialMilliseconds());
		IOLockUnlock(gCredentialLock);
	}
}

bool
MiniCredentialMeets(const uint8_t * id, const uint8_t * condition, size_t length)
{
	struct der der = { condition, length };
	bool met = false;

	if (gCredentialLock != NULL) {
		IOLockLock(gCredentialLock);
		met = credential_condition_met(&gCredentials, id, der, credentialMilliseconds());
		IOLockUnlock(gCredentialLock);
	}
	return met;
}

/* ---- the service ---- */

class AppleCredentialManager : public IOService
{
	OSDeclareDefaultStructors(AppleCredentialManager);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleCredentialManager, IOService);

bool
AppleCredentialManager::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleCredentialManagerUserClient");
	setName("AppleCredentialManager");
	registerService();
	return true;
}

class AppleCredentialManagerUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleCredentialManagerUserClient);

	uint64_t number;                /* the contexts made over it have it */
	void contextsGo(void);
	IOReturn command(IOExternalMethodArguments * args);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient);

/* Apple's own programs only, by the entitlement they carry for it; an app asks coreauthd. */
bool
AppleCredentialManagerUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type)
{
	return IOTaskHasEntitlement(owningTask, "com.apple.private.applecredentialmanager.allow") &&
	       IOUserClient::initWithTask(owningTask, securityID, type);
}

bool
AppleCredentialManagerUserClient::start(IOService * provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	IOLockLock(gCredentialLock);
	number = ++gCredentialClients;
	IOLockUnlock(gCredentialLock);
	return true;
}

void
AppleCredentialManagerUserClient::contextsGo(void)
{
	IOLockLock(gCredentialLock);
	credential_owner_gone(&gCredentials, number);
	IOLockUnlock(gCredentialLock);
}

void
AppleCredentialManagerUserClient::stop(IOService * provider)
{
	contextsGo();
	IOUserClient::stop(provider);
}

/* (also when the program ended without closing it) */
IOReturn
AppleCredentialManagerUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* The bytes of a structure argument, wherever they are; a big one comes as a memory descriptor. */
static IOReturn
credentialCopy(IOMemoryDescriptor * memory, void * bytes, size_t length, bool out)
{
	IOReturn result = memory->prepare();

	if (result == kIOReturnSuccess) {
		if ((out ? memory->writeBytes(0, bytes, length) : memory->readBytes(0, bytes, length)) != length) {
			result = kIOReturnVMError;
		}
		memory->complete();
	}
	return result;
}

IOReturn
AppleCredentialManagerUserClient::command(IOExternalMethodArguments * args)
{
	IOMemoryDescriptor * inMemory = args->structureInputDescriptor;
	IOMemoryDescriptor * outMemory = args->structureOutputDescriptor;
	size_t inLength = inMemory != NULL ? inMemory->getLength() : args->structureInputSize;
	size_t outRoom = outMemory != NULL ? outMemory->getLength() : args->structureOutputSize;
	struct credential_call call = {};
	uint8_t random[CREDENTIAL_RANDOM];
	uint8_t * in, * out = NULL;
	IOReturn result = kIOReturnSuccess;

	/* (what it left there is not to be taken for an answer) */
	args->structureOutputSize = 0;
	args->structureOutputDescriptorSize = 0;
	if (inLength < CREDENTIAL_HEADER || inLength > CREDENTIAL_COMMAND_MOST || outRoom > CREDENTIAL_COMMAND_MOST) {
		return CREDENTIAL_UNSUPPORTED;
	}
	in = (uint8_t *) IOMallocData(inLength);
	if (outRoom != 0) {
		out = (uint8_t *) IOMallocZeroData(outRoom);
	}
	if (in == NULL || (outRoom != 0 && out == NULL)) {
		result = kIOReturnNoMemory;
	} else if (inMemory != NULL) {
		result = credentialCopy(inMemory, in, inLength, false);
	} else {
		memcpy(in, args->structureInput, inLength);
	}
	if (result == kIOReturnSuccess && credential_word(in) != CREDENTIAL_MAGIC) {
		result = CREDENTIAL_UNSUPPORTED;
	}
	if (result == kIOReturnSuccess) {
		read_random(random, sizeof(random));
		call.command = in[4];
		call.in = in + CREDENTIAL_HEADER;
		call.in_length = inLength - CREDENTIAL_HEADER;
		call.out = out;
		call.out_room = outRoom;
		call.now = credentialMilliseconds();
		call.owner = number;
		call.random = random;
		call.crypto = &gCredentialCrypto;
		call.may_read_secure = call.command == CREDENTIAL_GET_DATA &&
		    IOCurrentTaskHasEntitlement("com.apple.private.applecredentialmanager.contextcopydata.securepassphrase.allow");
		IOLockLock(gCredentialLock);
		gCredentialCommands++;
		result = credential_command(&gCredentials, &call);
		if (result != CREDENTIAL_OK && result != CREDENTIAL_NOT_FOUND) {
			gCredentialRefused++;
			if (!(gCredentialLogged[call.command / 64] & (1ULL << (call.command % 64)))) {
				char name[32] = "?";

				gCredentialLogged[call.command / 64] |= 1ULL << (call.command % 64);
				proc_selfname(name, sizeof(name));
				IOLog("MiniCredentialManager: %s[%d] command 0x%x refused, %d (%lu bytes in, room for %lu)\n", name,
				    proc_selfpid(), call.command, result, inLength, outRoom);
			}
		}
		IOLockUnlock(gCredentialLock);
	}
	if (result == kIOReturnSuccess && call.out_length != 0) {
		if (outMemory != NULL) {
			result = credentialCopy(outMemory, out, call.out_length, true);
			args->structureOutputDescriptorSize = result == kIOReturnSuccess ? (uint32_t) call.out_length : 0;
		} else {
			memcpy(args->structureOutput, out, call.out_length);
			args->structureOutputSize = (uint32_t) call.out_length;
		}
	}
	if (in != NULL) {
		credential_wipe(in, inLength);          /* (a passcode may be in it) */
		IOFreeData(in, inLength);
	}
	if (out != NULL) {
		IOFreeData(out, outRoom);
	}
	return result;
}

/* 0: a command; 1: the side button was pressed twice; 2: how much the library is to log */
IOReturn
AppleCredentialManagerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	(void) dispatch;
	(void) target;
	(void) reference;
	if (args->asyncWakePort != MACH_PORT_NULL) {
		return kIOReturnUnsupported;
	}
	switch (selector) {
	case 0:
		return command(args);
	case 1:
	case 2:
		if (args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	default:
		return kIOReturnUnsupported;
	}
}

SYSCTL_DECL(_kern_hakios);

static int
credentialsSysctl(__unused struct sysctl_oid * oid, __unused void * arg1, __unused int arg2, struct sysctl_req * req)
{
	char text[200];
	uint32_t there = 0;

	if (gCredentialLock == NULL) {
		strlcpy(text, "off", sizeof(text));
		return SYSCTL_OUT(req, text, strlen(text) + 1);
	}
	IOLockLock(gCredentialLock);
	for (size_t i = 0; i < CREDENTIAL_CONTEXTS; i++) {
		there += gCredentials.contexts[i].used;
	}
	snprintf(text, sizeof(text), "%u commands, %u refused, %u contexts made, %u there, %u pushed out, policies %u met, %u not",
	    gCredentialCommands, gCredentialRefused, gCredentials.made, there, gCredentials.pushed_out, gCredentials.met,
	    gCredentials.not_met);
	IOLockUnlock(gCredentialLock);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, credentials, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, credentialsSysctl, "A",
    "the credential manager's contexts and answers");

void
MiniCredentialManagerStart(void)
{
	IOService * resources = IOService::getResourceService();
	AppleCredentialManager * manager;

	if (!board_passcode_on()) {
		return;
	}
	gCredentialLock = IOLockAlloc();
	manager = OSTypeAlloc(AppleCredentialManager);
	if (gCredentialLock == NULL || resources == NULL || manager == NULL || !manager->init() || !manager->attach(resources)) {
		OSSafeReleaseNULL(manager);
		IOLog("MiniCredentialManager: cannot create the service\n");
		return;
	}
	if (!manager->start(resources)) {
		manager->detach(resources);
	}
	manager->release();
}
