/*
 * wifid: a scan result without a timestamp is given one -- now minus its AGE (ms) -- on the clock
 * -[CWFScanResult age] reads (clock_gettime_nsec_np(4), ns). Our Wi-Fi driver's results come through IO80211's
 * ioctl path, which leaves the record's TIMESTAMP out (Apple's DriverKit path gives one), so every result was as
 * old as the phone's uptime and auto-join, which asks maximumAge 5000 ms (CWFFilteredScanResults), dropped them
 * all: the phone never rejoined a known network by itself. With this it rejoined ~30 s after boot (iOS 27.2,
 * Pixel 4a, 2026-11-27; found by swizzling CWFScanParameters/CWFScanResult getters in wifid).
 */
#include <objc/runtime.h>
#include <objc/message.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

static IMP orig_timestamp;
static atomic_uint said;

static unsigned long long
fixed_timestamp(id self, SEL _cmd)
{
	unsigned long long ts = ((unsigned long long (*)(id, SEL))orig_timestamp)(self, _cmd);

	if (ts != 0) {
		return ts;
	}
	unsigned long long now = clock_gettime_nsec_np(4), age_ms = 0;
	id record = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("scanRecord"));
	if (record != nil) {
		id key = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"),
		    sel_registerName("stringWithUTF8String:"), "AGE");
		id age = ((id (*)(id, SEL, id))objc_msgSend)(record, sel_registerName("objectForKey:"), key);
		if (age != nil) {
			age_ms = ((unsigned long long (*)(id, SEL))objc_msgSend)(age, sel_registerName("unsignedLongLongValue"));
		}
	}
	if (atomic_fetch_add(&said, 1) < 8) {
		char line[160];
		int k = snprintf(line, sizeof line, "hakios-scanage: a result without a timestamp: record %s, AGE %llu ms -> given now - AGE\n",
		    record != nil ? "there" : "missing", age_ms);
		write(2, line, k);
	}
	return now > age_ms * 1000000ull ? now - age_ms * 1000000ull : now;
}

__attribute__((constructor)) static void
start(void)
{
	Class c = objc_getClass("CWFScanResult");
	Method m = c ? class_getInstanceMethod(c, sel_registerName("timestamp")) : NULL;

	if (m != NULL) {
		orig_timestamp = method_setImplementation(m, (IMP)fixed_timestamp);
		write(2, "hakios-scanage: on\n", 19);
	}
}
