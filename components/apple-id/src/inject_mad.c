/*
 * libhakios.mad.dylib: code of ours inside mobileactivationd.
 *
 * mobileactivationd's DeviceType::init reads four MobileGestalt fusing answers --
 * CertificateProductionStatus, EffectiveProductionStatusAp, CertificateSecurityMode and
 * EffectiveSecurityModeSEP -- and, when they read as a development-fused part (0, 0, 1, 1) or a
 * production-fused-demoted one, sets should_hactivate. dealwith_activation then short-circuits the
 * activation state straight to "Activated" ("Hactivation is enabled, short circuiting ...") with no
 * record and no certificate at all -- which is the state the App Store's copyActivationRecord insists
 * on (the forged-record path reaches only "FactoryActivated").
 *
 * This phone has no Secure Enclave to fuse, so those answers are ours to give. Through dyld's
 * interposing (__DATA,__interpose) this returns the development-fused answer for those four keys and
 * passes every other key through untouched. It is the mobileactivationd process alone that is told
 * this (getprogname guards it), so nothing else on the system sees a changed fusing state.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static bool ours;

/* (what is wrong or was changed, once each: the state is asked for every few seconds, the PC's battery polls included) */
static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	{
		int fd = open("/private/var/mobile/hakios_mad.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

		if (fd >= 0) {
			write(fd, line, (size_t)n);
			close(fd);
		}
	}
}

extern CFTypeRef MGCopyAnswer(CFStringRef key);

/* the development-fused answer: the key's forced integer, or INT_MIN to leave the key alone */
static int
forced_answer(CFStringRef key)
{
	char name[64] = "";

	if (key == NULL || !CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8)) {
		return -2147483647 - 1;
	}
	if (strcmp(name, "CertificateProductionStatus") == 0) {
		return 0;
	}
	if (strcmp(name, "EffectiveProductionStatusAp") == 0) {
		return 0;
	}
	if (strcmp(name, "CertificateSecurityMode") == 0) {
		return 1;
	}
	if (strcmp(name, "EffectiveSecurityModeSEP") == 0) {
		return 1;
	}
	return -2147483647 - 1;
}

static CFTypeRef
watched_MGCopyAnswer(CFStringRef key)
{
	int forced = ours ? forced_answer(key) : (-2147483647 - 1);

	if (forced != (-2147483647 - 1)) {
		return CFNumberCreate(NULL, kCFNumberIntType, &forced);
	}
	return MGCopyAnswer(key);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} interposed[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)watched_MGCopyAnswer, (const void *)MGCopyAnswer },
};

/*
 * ... and, because iOS 27's mobileactivationd reads the fusing keys under OBFUSCATED MobileGestalt names
 * (MGByqGSM and the like), the MGCopyAnswer interpose above for the plain key names never matches. So the
 * decision itself is forced instead: -[DeviceType should_hactivate] is hooked to answer YES, which is what
 * the development-fused answers would have produced, and dealwith_activation then short-circuits the state
 * straight to "Activated" ("Hactivation is enabled, short circuiting ..."). API-agnostic.
 */
static char (*old_should_hactivate)(id, SEL);

static char
new_should_hactivate(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 1;
}

/*
 * ... and the state the daemon actually hands back to clients: wrap
 * -[MobileActivationDaemon getActivationStateWithCompletionBlock:] to say what it reports and, if it is not
 * already "Activated", force it, so there is no doubt what the App Store receives. iOS 27 reports a
 * dictionary ({ActivationState: ...}), not a bare string: the reply keeps its own shape (a string handed to a
 * dictionary's reader -- or CFStringGetCString on the dictionary, as this did until 2026-12-09 -- throws, the
 * daemon dies on every request, and its clients wait for ever: lsd's identifierForVendor, then every app
 * asking for it, TikTok and YouTube on their launch screens).
 */
static void (*old_get_state)(id, SEL, void (^)(id, id));

static void
new_get_state(id self, SEL _cmd, void (^block)(id, id))
{
	void (^wrapped)(id, id) = ^(id state, id err) {
		CFStringRef activated = CFSTR("Activated");
		CFTypeRef answer = (CFTypeRef)state;
		CFMutableDictionaryRef forced = NULL;
		CFTypeRef was = NULL;
		char s[128] = "(nil)";

		if (state != NULL && CFGetTypeID((CFTypeRef)state) == CFStringGetTypeID()) {
			was = (CFTypeRef)state;
			answer = activated;
		} else if (state != NULL && CFGetTypeID((CFTypeRef)state) == CFDictionaryGetTypeID()) {
			was = CFDictionaryGetValue((CFDictionaryRef)state, CFSTR("ActivationState"));
			if (was == NULL || CFGetTypeID(was) != CFStringGetTypeID() ||
			    CFStringCompare((CFStringRef)was, activated, 0) != kCFCompareEqualTo) {
				forced = CFDictionaryCreateMutableCopy(NULL, 0, (CFDictionaryRef)state);
				CFDictionarySetValue(forced, CFSTR("ActivationState"), activated);
				answer = forced;
			}
		}
		if (was != NULL && CFGetTypeID(was) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)was, s, sizeof(s), kCFStringEncodingUTF8);
		}
		if (answer != (CFTypeRef)state && strcmp(s, "Activated") != 0) {
			static atomic_flag said = ATOMIC_FLAG_INIT;

			if (!atomic_flag_test_and_set(&said)) {
				say("hakios: mad: getActivationState -> \"%s\" (err %p); forcing \"Activated\"\n", s, (void *)err);
			}
		}
		block((id)answer, answer != (CFTypeRef)state ? NULL : err);
		if (forced != NULL) {
			CFRelease(forced);
		}
	};
	old_get_state(self, _cmd, wrapped);
}

__attribute__((constructor))
static void
hakios_mad_init(void)
{
	const char *name = getprogname();

	ours = name != NULL && strcmp(name, "mobileactivationd") == 0;
	if (ours) {
		Class device_type = objc_getClass("DeviceType");
		Method m = device_type != Nil ? class_getInstanceMethod(device_type,
		    sel_registerName("should_hactivate")) : NULL;

		if (m != NULL) {
			old_should_hactivate = (char (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)new_should_hactivate);
		} else {
			say("hakios: mad: DeviceType/should_hactivate NOT found (class %s)\n",
			    device_type != Nil ? "there" : "MISSING");
		}
		{
			Class daemon = objc_getClass("MobileActivationDaemon");
			Method g = daemon != Nil ? class_getInstanceMethod(daemon,
			    sel_registerName("getActivationStateWithCompletionBlock:")) : NULL;

			if (g != NULL) {
				old_get_state = (void (*)(id, SEL, void (^)(id, id)))method_getImplementation(g);
				method_setImplementation(g, (IMP)new_get_state);
			} else {
				say("hakios: mad: getActivationStateWithCompletionBlock: NOT found (daemon %s)\n",
				    daemon != Nil ? "there" : "MISSING");
			}
		}
	}
}
