/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks.
 *
 * Without the boot-arg passcode= it describes one fixed situation: a device that has no passcode --
 * never locked, unlocked since boot. With it there is the screen's passcode, which drivers/board/passcode.c
 * keeps and checks: here iOS sets, tries and removes it, locks, and reads the state. A passcode comes as
 * its bytes or as a reference to a context of the credential manager (MiniCredentialManager.cpp) it was
 * typed into. It guards the screen and nothing else (board/passcode_core.h).
 *
 * No keys exist here. The keychain (securityd) gives every item a key of its own and
 * has it wrapped by the key of the item's protection class (kAKSWrapKey) before it stores it, and
 * unwrapped (kAKSUnwrapKey) to read the item: that is answered, so that the keychain works -- but
 * with nothing secret to wrap with, the "wrapping" is a reversible transformation and protects
 * nothing. The keychain lives in /private/var, in memory, and is gone at the next start -- unless
 * the data volume is kept in the phone's flash (init/var_store.c) and the keychain with it, which
 * var_store does only when asked (var_store_keychain=1): then whoever reads the flash reads every
 * item, as good as in plaintext. The passcode-only class is refused on a device without a
 * passcode, as it is on Apple's.
 * With a passcode there are also the keys of what an app keeps behind it (kAKSReferenceKey, refkey_core.h).
 * Requests that would need real keys or bags otherwise (creating or loading bags, keys that sign) are
 * refused, logged once.
 *
 * The protocol was worked out from the user-space side of Darwin 16.5 and 27.3: selectors, and the
 * DER-encoded answers ("SET of SEQUENCE { UTF8String key, INTEGER value }"). What the passcode needs of it
 * was found first by the Redmi Note 9 Pro port (DenialOfGravity/ios-redfin, SweetKeyStore.cpp, MIT): the
 * selectors, the message that makes SpringBoard look again, and that a lock assertion has to be refused
 * while it is locked.
 */

#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/random.h>

#include "MiniDrivers.h"
#include "refkey_core.h"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSSaveBag             = 0x03,         /* out: the bag, for a file of keybagd's */
	kAKSUnloadBag           = 0x04,
	kAKSSetSystem           = 0x05,
	kAKSLoadBag             = 0x06,         /* in: a saved bag; out: its handle */
	kAKSGetLockState        = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,         /* in: handle, passcode, its length, whether it is a reference */
	kAKSWrapKey             = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey           = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag           = 0x0c,         /* in: as kAKSUnlockDevice */
	kAKSGetSystem           = 0x0e,         /* out: the handle of the system keybag */
	kAKSChangeSecret        = 0x0f,         /* in: 12 numbers: 3 and 4 the passcode and its length, 5 and 6 the new one, 11 flags */
	kAKSGetDeviceState      = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID          = 0x17,         /* out: 16 bytes */
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration          = 0x28,
	kAKSVerifyPassword      = 0x2a,         /* in: handle, ?, two packed things, their length, whether the first is a reference */
	kAKSReferenceKey        = 0x2b,         /* in: handle; a request in DER; out: DER (refkey_core.h) */
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet    = 0x67,
	kAKSChangeSecretEpilogue = 0x69,
	kAKSSecureElementSet    = 0x6b,         /* out: whether a secure element keeps part of the passcode */
	kAKSPrewarm             = 0x73,
};

#define kAKSChangeSecretReferences 0x4  /* flag: the passcodes are references */
#define kAKSChangeSecretPrepare 0x4     /* flag of number 1: into a bag of its own, which kAKSSetSystem makes the phone's */
#define kAKSPreparedBag         0x7e    /* that bag's handle: keybagd saves it, makes it the phone's and unloads it */
#define kAKSReferenceSize       16      /* a context of the credential manager */
#define kAKSBadPasscode         ((IOReturn) 0xe007c008)
#define kAKSStatusChanged       0xe3ffd00d      /* the message after which MobileKeyBag's clients read the state again */
#define kAKSPasscodeMost        128

/*
 * The protection classes, numbered as libaks numbers them (key_class_ak = 6, ck, dk, aku, cku, dku, akpu:
 * Security's SecKeybagSupport.h): the last, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly, is wrapped by a
 * key only a passcode makes.
 */
#define kAKSClassPasscodeOnly   12

static uint64_t gAKSLogged[4];          /* selectors already reported */
static bool     gAKSNotifyState;
static IOService * gAKSService;

/* Append SEQUENCE { UTF8String key, INTEGER value }; returns the new length. */
static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint32_t value)
{
	size_t keyLength = strlen(key), bytes = 1;

	/* as few bytes as hold it with the sign's bit clear */
	while (bytes < 5 && ((uint64_t) value >> (8 * bytes - 1)) != 0) {
		bytes++;
	}
	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 4 + bytes);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = (uint8_t) bytes;
	while (bytes-- > 0) {
		buf[length++] = (uint8_t) ((uint64_t) value >> (8 * bytes));
	}
	return length;
}

/* The answer to "device state" (buf holds 128 bytes): every field zero, except what the passcode makes of it. */
static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;
	uint32_t state[4];                              /* flags, lock state, wrong tries, seconds to wait */

	board_passcode_state(state);
	length = derPut(buf, length, "sb", state[3]);   /* backoff */
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", state[0]);
	length = derPut(buf, length, "sas", 0);         /* assertion set */
	length = derPut(buf, length, "sfa", state[2]);  /* failed attempts */
	length = derPut(buf, length, "sgs", 0);         /* generation state */
	length = derPut(buf, length, "sls", state[1]);  /* 0 unlocked, 1 locked, 2 locking, 3 no passcode */
	length = derPut(buf, length, "sgpe", 0);        /* grace period enabled */
	length = derPut(buf, length, "srcd", 0);        /* recovery countdown */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);          /* backoff delay */
	length = derPut(buf, length, "gp", 0);          /* grace period */
	length = derPut(buf, length, "mua", 10);        /* maximum unlock attempts */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

/* The passcode was set, removed, tried, or the screen locked: SpringBoard reads the state when it is told so. */
extern "C" void
board_passcode_changed(void)
{
	if (gAKSService != NULL) {
		gAKSService->messageClients(kAKSStatusChanged);
	}
}

/*
 * A passcode as a program hands it over: its bytes at an address of the program's, or (isReference) the sixteen bytes
 * of the context it was typed into, which are kept in reference then. No length is no passcode, not an error.
 */
struct AKSPasscode {
	uint8_t bytes[kAKSPasscodeMost];
	uint32_t length;
	bool isReference;
	uint8_t reference[kAKSReferenceSize];
};

static IOReturn
passcodeGet(AKSPasscode * passcode, uint64_t address, uint64_t length, bool isReference, bool isNew)
{
	bzero(passcode, sizeof(*passcode));
	if (length == 0 || address == 0) {
		return kIOReturnSuccess;
	}
	if (isReference) {
		if (length != kAKSReferenceSize || copyin((user_addr_t) address, passcode->reference, kAKSReferenceSize) != 0) {
			return kIOReturnBadArgument;
		}
		passcode->isReference = true;
		passcode->length = (uint32_t) MiniCredentialSecret(passcode->reference, isNew, passcode->bytes,
		    sizeof(passcode->bytes));
		return kIOReturnSuccess;
	}
	if (length > sizeof(passcode->bytes) || copyin((user_addr_t) address, passcode->bytes, (vm_size_t) length) != 0) {
		return kIOReturnBadArgument;
	}
	passcode->length = (uint32_t) length;
	return kIOReturnSuccess;
}

static IOReturn
passcodeResult(int error)
{
	switch (error) {
	case 0:
		return kIOReturnSuccess;
	case EAUTH:
		return kAKSBadPasscode;
	case EBUSY:
		return kIOReturnNotPermitted;           /* too many wrong ones: to wait */
	case EINVAL:
		return kIOReturnBadArgument;
	case ENOTSUP:
		return kIOReturnUnsupported;
	default:
		return kIOReturnError;
	}
}

/* A try; one typed into a context counts there as found right. */
static IOReturn
passcodeTry(uint64_t address, uint64_t length, bool isReference, bool unlock)
{
	AKSPasscode passcode;
	IOReturn result = passcodeGet(&passcode, address, length, isReference, false);

	if (result == kIOReturnSuccess) {
		result = passcodeResult(board_passcode_check(passcode.bytes, passcode.length, unlock));
	}
	if (result == kIOReturnSuccess && passcode.isReference && passcode.length != 0) {
		MiniCredentialPasscodeWasRight(passcode.reference);
	}
	memset_s(&passcode, sizeof(passcode), 0, sizeof(passcode));
	return result;
}

/*
 * kAKSVerifyPassword: a passcode, and a context it is to count in once it is right. The two come packed: how many, then
 * each one's length and bytes, filled up to a multiple of four.
 */
static IOReturn
passcodeVerify(uint64_t address, uint64_t length, bool isReference)
{
	uint8_t packed[4 + 4 + kAKSPasscodeMost + 4 + 64];
	uint8_t secret[kAKSPasscodeMost];
	uint32_t count, first, second = 0, at;
	size_t secretLength;
	IOReturn result;

	if (length < 8 || length > sizeof(packed)) {
		return kIOReturnBadArgument;
	}
	if (copyin((user_addr_t) address, packed, (vm_size_t) length) != 0) {
		memset_s(packed, sizeof(packed), 0, sizeof(packed));
		return kIOReturnBadArgument;
	}
	memcpy(&count, packed, 4);
	memcpy(&first, packed + 4, 4);
	at = 8 + ((first + 3) & ~3U);
	if (count == 0 || count > 2 || first > kAKSPasscodeMost || at > length) {
		result = kIOReturnBadArgument;
		goto done;
	}
	if (count == 2 && at + 4 <= length) {
		memcpy(&second, packed + at, 4);
		if (second > length - at - 4) {
			result = kIOReturnBadArgument;
			goto done;
		}
	}
	if (isReference) {
		if (first != kAKSReferenceSize) {
			result = kIOReturnBadArgument;
			goto done;
		}
		secretLength = MiniCredentialSecret(packed + 8, false, secret, sizeof(secret));
	} else {
		secretLength = first;
		memcpy(secret, packed + 8, first);
	}
	result = passcodeResult(board_passcode_check(secret, (uint32_t) secretLength, false));
	if (result == kIOReturnSuccess && secretLength != 0) {
		if (isReference) {
			MiniCredentialPasscodeWasRight(packed + 8);
		}
		if (second == kAKSReferenceSize) {
			MiniCredentialPasscodeWasRight(packed + at + 4);
		}
	}
	memset_s(secret, sizeof(secret), 0, sizeof(secret));
done:
	memset_s(packed, sizeof(packed), 0, sizeof(packed));
	return result;
}

static IOReturn
passcodeChange(const uint64_t * in)
{
	bool references = (in[11] & kAKSChangeSecretReferences) != 0;
	AKSPasscode old, next;
	IOReturn result = passcodeGet(&old, in[3], in[4], references, false);

	bzero(&next, sizeof(next));
	if (result == kIOReturnSuccess) {
		result = passcodeGet(&next, in[5], in[6], references, true);
	}
	/* (Settings has a context for each; one typed without a purpose in a context of its own is the new one) */
	if (result == kIOReturnSuccess && next.isReference && next.length == 0 &&
	    memcmp(next.reference, old.reference, sizeof(next.reference)) != 0) {
		next.length = (uint32_t) MiniCredentialSecret(next.reference, false, next.bytes, sizeof(next.bytes));
	}
	/* (a reference to no passcode is not the wish to have none, unless it says so) */
	if (result == kIOReturnSuccess && next.isReference && next.length == 0 && !MiniCredentialSaysNone(next.reference)) {
		result = kIOReturnBadArgument;
	}
	if (result == kIOReturnSuccess) {
		result = passcodeResult(board_passcode_change(old.bytes, old.length, next.bytes, next.length,
		    (in[1] & kAKSChangeSecretPrepare) != 0));
	}
	memset_s(&old, sizeof(old), 0, sizeof(old));
	memset_s(&next, sizeof(next), 0, sizeof(next));
	return result;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	gAKSService = this;
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);
	static IOReturn referenceKey(IOExternalMethodArguments * args);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
private:
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	bool passcodeMethod(uint32_t selector, IOExternalMethodArguments * args, IOReturn * result);
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* keybagd asks to be told about keys to back up and bags to save; there never are any. */
IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey. A wrapped key is 8 bytes longer than the key, as with AES key
 * wrap (RFC 3394), which is what callers size their buffers for: a mark, the class, and the key
 * mixed with a fixed pattern. Not encryption: there is no secret here to encrypt with. So the
 * copies on the stack are as good as the key itself, and are cleared before the call returns.
 */
static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };

static void
wrapMix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

/*
 * A key of a class for an open phone only, while it is locked: securityd tells the app that its item cannot be had now.
 * Those for after the first unlock are not held back before it: Wi-Fi and calls work after a restart, then, and nothing
 * is lost, as nothing here is encrypted with a passcode.
 */
static bool
classShut(uint64_t class_)
{
	struct refkey_host host = {};

	host.passcode = true;
	host.locked = board_passcode_on() && board_passcode_keys_shut();
	return refkey_class_allows(&host, (uint32_t) class_) == REFKEY_LOCKED;
}

/* A structure answer; a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

/* (an asynchronous call's wake port is the driver's once it succeeds, and none is kept: given back, not left behind) */
IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOReturn result = method(selector, args);

	(void) dispatch;
	(void) target;
	(void) reference;
	if (result == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	return result;
}

static bool
referenceKeyMet(const uint8_t * id, struct der condition)
{
	return MiniCredentialMeets(id, condition.bytes, condition.length);
}

/* The keychain's keys with a condition. */
IOReturn
AppleKeyStoreUserClient::referenceKey(IOExternalMethodArguments * args)
{
	static const struct credential_crypto crypto = {
		.hmac_sha256 = board_credential_hmac_sha256,
		.aes256 = board_credential_aes256,
	};
	static uint32_t logged;
	IOMemoryDescriptor * inMemory = args->structureInputDescriptor;
	size_t length = inMemory != NULL ? inMemory->getLength() : args->structureInputSize;
	uint8_t random[REFKEY_ID + CREDENTIAL_SEAL_NONCE];
	struct refkey_host host = {};
	struct der_out out = {};
	uint32_t state[4];
	uint8_t * bytes;
	IOReturn result = kIOReturnSuccess;

	if (length == 0 || length > REFKEY_REQUEST_MOST || (inMemory == NULL && args->structureInput == NULL)) {
		return kIOReturnBadArgument;
	}
	/* the request, and behind it the answer, which is never longer than that */
	bytes = (uint8_t *) IOMallocZeroData(length + REFKEY_REQUEST_MOST);
	if (bytes == NULL) {
		return kIOReturnNoMemory;
	}
	if (inMemory == NULL) {
		memcpy(bytes, args->structureInput, length);
	} else if ((result = inMemory->prepare()) == kIOReturnSuccess) {
		if (inMemory->readBytes(0, bytes, length) != length) {
			result = kIOReturnVMError;
		}
		inMemory->complete();
	}
	if (result == kIOReturnSuccess) {
		read_random(random, sizeof(random));
		board_passcode_state(state);
		host.passcode = state[1] != 3;
		host.locked = board_passcode_keys_shut() != 0;
		host.met = referenceKeyMet;
		host.random = random;
		host.crypto = &crypto;
		out.bytes = bytes + length;
		out.at = REFKEY_REQUEST_MOST;
		result = refkey_request(&host, bytes, length, &out);
		if (result == REFKEY_OK) {
			result = answer(args, out.bytes + out.at, REFKEY_REQUEST_MOST - out.at);
		} else if (result != REFKEY_ASK && result != REFKEY_LOCKED && !(logged & (1U << (result & 0x1f)))) {
			char procname[32] = "?";

			logged |= 1U << (result & 0x1f);
			proc_selfname(procname, sizeof(procname));
			IOLog("MiniAppleKeyStore: %s[%d] a key with a condition refused, 0x%x (%lu bytes)\n", procname, proc_selfpid(),
			    result, length);
		}
	}
	credential_wipe(bytes, length + REFKEY_REQUEST_MOST);   /* (a secret is in it) */
	IOFreeData(bytes, length + REFKEY_REQUEST_MOST);
	return result;
}

/* What is answered in another way with the boot-arg passcode=; false: not one of these. */
bool
AppleKeyStoreUserClient::passcodeMethod(uint32_t selector, IOExternalMethodArguments * args, IOReturn * result)
{
	static const uint8_t bag[8] = { 'H', 'K', 'b', 'a', 'g', '1', 0, 0 };
	const uint64_t * in = args->scalarInput;
	uint32_t count = args->scalarInputCount;

	/*
	 * Who may: the programs that carry Apple's entitlements for it, as on Apple's -- or an app could go through the
	 * passcodes, or shut the owner out with wrong ones.
	 */
	switch (selector) {
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSChangeSecret:
		*result = kIOReturnNotPrivileged;
		if (!IOCurrentTaskHasEntitlement("com.apple.keystore.device")) {
			return true;
		}
		break;
	case kAKSVerifyPassword:
		*result = kIOReturnNotPrivileged;
		if (!IOCurrentTaskHasEntitlement("com.apple.keystore.device.verify")) {
			return true;
		}
		break;
	default:
		break;
	}
	switch (selector) {
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
		board_passcode_lock();
		*result = kIOReturnSuccess;
		return true;

	case kAKSUnlockDevice:
	case kAKSUnlockBag:
		*result = count < 4 ? kIOReturnBadArgument : passcodeTry(in[1], in[2], (in[3] & 1) != 0, selector == kAKSUnlockDevice);
		return true;

	case kAKSVerifyPassword:
		*result = count < 5 ? kIOReturnBadArgument : passcodeVerify(in[2], in[3], in[4] != 0);
		return true;

	case kAKSChangeSecret:
		*result = count < 12 ? kIOReturnBadArgument : passcodeChange(in);
		if (*result == kIOReturnSuccess && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = (in[1] & kAKSChangeSecretPrepare) != 0 ? kAKSPreparedBag : 0;
			args->scalarOutputCount = 1;
		}
		return true;

	/* keybagd saves the bag after a change and loads it at the next start: there is nothing in it */
	case kAKSSaveBag:
		*result = answer(args, bag, sizeof(bag));
		return true;

	case kAKSLoadBag:
		if (args->scalarOutputCount < 1) {
			*result = kIOReturnBadArgument;
			return true;
		}
		args->scalarOutput[0] = 0;
		args->scalarOutputCount = 1;
		*result = kIOReturnSuccess;
		return true;

	case kAKSReferenceKey:
		*result = referenceKey(args);
		return true;

	case kAKSSecureElementSet:
		if (args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		}
		*result = kIOReturnSuccess;
		return true;

	case kAKSSetSystem:
	case kAKSUnloadBag:
		*result = kIOReturnSuccess;
		if (count >= 1 && in[0] == kAKSPreparedBag) {
			if (!IOCurrentTaskHasEntitlement("com.apple.keystore.device")) {
				*result = kIOReturnNotPrivileged;
				return true;
			}
			*result = board_passcode_prepared(selector == kAKSSetSystem) == 0 ? kIOReturnSuccess : kIOReturnError;
		}
		return true;

	case kAKSChangeSecretEpilogue:
		*result = kIOReturnSuccess;
		return true;

	/* keeping it unlocked for a while: not when it is locked, or SpringBoard takes the phone for one that is still open */
	case kAKSAssertHold: {
		uint32_t state[4];

		board_passcode_state(state);
		*result = state[1] == 1 ? kIOReturnNotPermitted : kIOReturnSuccess;
		return true;
	}

	default:
		return false;
	}
}

IOReturn
AppleKeyStoreUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	static const uint8_t bagUUID[16] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x00, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;
	uint32_t state[4];
	IOReturn result;

	if (board_passcode_on() && passcodeMethod(selector, args, &result)) {
		return result;
	}
	switch (selector) {
	case kAKSOpenCheck:
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		board_passcode_state(state);
		out[0] = state[0];
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
		return answer(args, der, deviceState(der));

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

	case kAKSWrapKey: {
		uint8_t wrapped[8 + 64];
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (args->structureInput == NULL || length == 0 || length > 64 || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		if (classShut(args->scalarInput[1])) {
			return REFKEY_LOCKED;
		}
		/* (the class as the wrapped key keeps it: its low byte) */
		if ((uint8_t)args->scalarInput[1] == kAKSClassPasscodeOnly) {
			board_passcode_state(state);
			if (state[1] == 3) {
				return kIOReturnNotPermitted;
			}
		}
		memcpy(wrapped, kWrapMark, sizeof(kWrapMark));
		wrapped[4] = (uint8_t)args->scalarInput[1];
		wrapped[5] = wrapped[6] = wrapped[7] = 0;
		memcpy(wrapped + 8, args->structureInput, length);
		wrapMix(wrapped + 8, length);
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		ret = answer(args, wrapped, 8 + length);
		memset_s(wrapped, sizeof(wrapped), 0, sizeof(wrapped));
		return ret;
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;
		IOReturn ret;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) != 0) {
			return kIOReturnBadArgument;
		}
		/* a key wrapped for one class is not given out to a caller that asks for it under another */
		if (args->scalarInputCount >= 2 && wrapped[4] != (uint8_t)args->scalarInput[1]) {
			return kIOReturnNotPermitted;
		}
		if (classShut(wrapped[4])) {
			return REFKEY_LOCKED;
		}
		memcpy(key, wrapped + 8, length - 8);
		wrapMix(key, length - 8);
		ret = answer(args, key, length - 8);
		memset_s(key, sizeof(key), 0, sizeof(key));
		return ret;
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleKeyStoreStart(void)
{
	/* user space looks for it by class, and by the path IOService:/IOResources/AppleKeyStore */
	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store = OSTypeAlloc(AppleKeyStore);

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	}
	store->release();
}
