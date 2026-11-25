/*
 * Does a keychain item survive a reboot? (rc.jobs: /hakios/bin/keychain_test &, a minute after boot)
 *
 * wifid finds no saved Wi-Fi password after a reboot (SecItemCopyMatching -25300, errSecItemNotFound), so every join
 * asks for it again and the first try fails (the Pixel 4a, iOS 27.2, 2026-11-25). This reads back the items the last
 * boot wrote -- one in each of two protection classes, "always" and "after first unlock" (what Wi-Fi passwords use) --
 * then writes this boot's: two boots tell whether the keychain keeps what it was given. Test values only, no secret;
 * what was read and every status goes to the console.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define SERVICE CFSTR("com.hakios.keychain-test")

static void
probe(CFStringRef account, CFTypeRef accessible, const char *name)
{
	CFMutableDictionaryRef query = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFTypeRef found = NULL;
	OSStatus status;
	char value[64], stamp[64];
	time_t now = time(NULL);

	CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(query, kSecAttrService, SERVICE);
	CFDictionarySetValue(query, kSecAttrAccount, account);
	CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
	status = SecItemCopyMatching(query, &found);
	if (status == errSecSuccess && found != NULL && CFGetTypeID(found) == CFDataGetTypeID()) {
		CFIndex n = CFDataGetLength(found) < (CFIndex)sizeof(value) - 1 ? CFDataGetLength(found) : (CFIndex)sizeof(value) - 1;

		memcpy(value, CFDataGetBytePtr(found), (size_t)n);
		value[n] = 0;
		printf("keychain_test: %s: the last boot's item read back: \"%s\"\n", name, value);
	} else {
		printf("keychain_test: %s: the last boot's item NOT read (status %d)\n", name, (int)status);
	}
	if (found != NULL) {
		CFRelease(found);
	}
	CFDictionaryRemoveValue(query, kSecReturnData);
	(void)SecItemDelete(query);
	strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", localtime(&now));
	snprintf(value, sizeof(value), "written %s", stamp);
	{
		CFDataRef data = CFDataCreate(NULL, (const UInt8 *)value, (CFIndex)strlen(value));

		CFDictionarySetValue(query, kSecValueData, data);
		CFDictionarySetValue(query, kSecAttrAccessible, accessible);
		status = SecItemAdd(query, NULL);
		CFRelease(data);
	}
	printf("keychain_test: %s: this boot's item written (status %d): \"%s\"\n", name, (int)status, value);
	CFDictionaryRemoveValue(query, kSecValueData);
	CFDictionaryRemoveValue(query, kSecAttrAccessible);
	CFDictionarySetValue(query, kSecReturnData, kCFBooleanTrue);
	found = NULL;
	status = SecItemCopyMatching(query, &found);
	printf("keychain_test: %s: read back at once: status %d\n", name, (int)status);
	if (found != NULL) {
		CFRelease(found);
	}
	CFRelease(query);
}

int
main(void)
{
	setbuf(stdout, NULL);
	sleep(60);              /* (securityd and the key store up, the first unlock done) */
	probe(CFSTR("always"), kSecAttrAccessibleAlwaysThisDeviceOnly, "always");
	probe(CFSTR("after-first-unlock"), kSecAttrAccessibleAfterFirstUnlock, "after first unlock");
	return 0;
}
