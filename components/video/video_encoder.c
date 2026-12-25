/*
 * VideoToolbox's encoder for the phone's video hardware: H.264 and HEVC (8 bits, 4:2:0) by the kernel's HakiosVideo service
 * (drivers/iokit/BoardVideo.cpp, selectors 3 and 6 to 9; the SM7150's Venus: drivers/board/sm7150_venus_enc.h), for the
 * camera's films, screen recording and any app that writes a video. It is part of libhakios-videocodecd.dylib
 * (components/media/inject_videocodecd.c: videocodecd encodes for the others) and of libhakios-capture.dylib
 * (components/camera/src/inject_capture.c: cameracaptured encodes its own).
 *
 * VideoToolbox takes hardware encoders first, whatever their rating, and goes on to the next one when a session does not
 * start: a size the core does not take is declined there. What shows only later -- a profile the core has not (10 bits), or
 * the core in use when the pictures begin (it has one session at a time, the decoder's included) -- goes to Apple's
 * software encoder all the same: one of its instances is made for the session and everything passed on to it (`soft').
 *
 * A picture's packet is there 8 to 13 ms after it at 1920x1080, so each is waited for: nothing is ever held back.
 *
 * The encoder class (version 3: its functions' order and their signing discriminators) was read from the class of
 * VCPHEVC.videocodec in iOS 27.3.1; that the same one serves on 27.2.1, and the session's functions, are also in the
 * Scion port's tools/ios27/hevcenc/hevcenc27.c (MIT-0).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <syslog.h>

typedef struct OpaqueVTVideoEncoder *VTVideoEncoderRef;
typedef struct OpaqueVTVideoEncoderSession *VTVideoEncoderSession;
typedef struct OpaqueVTVideoEncoderFrame *VTVideoEncoderFrame;

#define ERR_COULD_NOT_FIND      (-12908)        /* kVTCouldNotFindVideoEncoderErr */
#define ERR_MALFUNCTION         (-12912)        /* kVTVideoEncoderMalfunctionErr */

#define FN(disc) __ptrauth(ptrauth_key_asia, 1, disc)
#define DP(disc) __ptrauth(ptrauth_key_asda, 1, disc)

/* CoreMedia's base class, version 1 (as in video_decoder.c) */
struct base_class {
	uintptr_t version;
	size_t storage;
	void *equal;
	OSStatus (*FN(0x3af8) invalidate)(void *);
	void (*FN(0x5680) finalize)(void *);
	CFStringRef (*FN(0xf18e) copy_debug_description)(void *);
	OSStatus (*FN(0x9725) copy_property)(void *, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*FN(0x2724) set_property)(void *, CFStringRef, CFTypeRef);
	void *rest[4];
};

/* VideoToolbox's encoder class, version 3 */
struct encoder_class {
	uintptr_t version;
	OSStatus (*FN(0x6411) start_session)(void *, VTVideoEncoderSession, CMVideoDimensions, CFDictionaryRef);
	OSStatus (*FN(0x89f7) encode_frame)(void *, VTVideoEncoderFrame, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
	OSStatus (*FN(0x434e) complete_frames)(void *, CMTime);
	OSStatus (*FN(0x78fe) copy_supported_properties)(void *, CFDictionaryRef *);
	void *set_properties, *copy_serializable_properties;
	OSStatus (*FN(0x3929) prepare)(void *);
	void *rest[20];
};

typedef OSStatus (*create_fn)(FourCharCode, CFAllocatorRef, VTVideoEncoderRef *);

struct vtable {
	void *reserved;
	const struct base_class *DP(0xb911) base;
	const struct encoder_class *DP(0x76b) encoder;
};

/* what a session was asked for */
struct want {
	double rate, fps, key_seconds, quality;         /* 0 (quality: < 0): not said */
	int32_t key_frames, min_qp, max_qp;             /* 0: not said */
	int profile, level;                             /* the firmware's; level 0: by size and rate */
	bool cavlc, all_key;
	CFTypeRef matrix, primaries, transfer;
};

struct encoder {
	VTVideoEncoderSession session;
	VTVideoEncoderRef soft;                 /* Apple's software encoder in this one's place (NULL: the hardware) */
	CFDictionaryRef options;                /* the session's */
	CFMutableDictionaryRef asked;           /* every property set, for `soft' */
	pthread_mutex_t lock;
	io_connect_t kernel;
	int32_t width, height;
	bool hevc, open, dead;
	struct want want;
	bool rate_changed;
	int color[4];                           /* what the kernel's session was started with: primaries, transfer, matrix, full range */
	uint8_t *packet, *sets;                 /* the last packet; the parameter sets, Annex B */
	size_t packet_room, sets_len;
	CMVideoFormatDescriptionRef format;
	uint64_t next_tag;
	uint32_t frames;
};

static struct base_class base_class;
static struct encoder_class encoder_class;
static struct vtable vtable;
static bool verbose;

/* VideoToolbox's and CoreMedia's private functions, looked up when it is registered */
static CFTypeID (*get_class_id)(void);
static OSStatus (*derived_create)(CFAllocatorRef, const void *, CFTypeID, void *);
static void *(*derived_storage)(void *);
static OSStatus (*set_attributes)(VTVideoEncoderSession, CFDictionaryRef);
static OSStatus (*emit)(VTVideoEncoderSession, VTVideoEncoderFrame, OSStatus, uint32_t, CMSampleBufferRef);
static OSStatus (*register_encoder)(FourCharCode, CFDictionaryRef, void *);
static const struct vtable *(*get_vtable)(VTVideoEncoderRef);
static create_fn soft_hevc;                     /* Apple's software encoder for HEVC; H.264's is found by its ID */
static OSStatus (*select_encoder)(FourCharCode, CFAllocatorRef, CFDictionaryRef, VTVideoEncoderRef *);

/* ------------------------------------------------ the kernel's session ------------------------------------------------ */

static io_connect_t
open_service(void)
{
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("HakiosVideo"));
	io_connect_t c = MACH_PORT_NULL;

	if (service != MACH_PORT_NULL) {
		if (IOServiceOpen(service, mach_task_self(), 0, &c) != KERN_SUCCESS) {
			c = MACH_PORT_NULL;
		}
		IOObjectRelease(service);
	}
	return c;
}

static void
shut(struct encoder *e)
{
	if (e->kernel != MACH_PORT_NULL) {
		if (e->open) {
			IOConnectCallScalarMethod(e->kernel, 3, NULL, 0, NULL, NULL);
		}
		IOServiceClose(e->kernel);
		e->kernel = MACH_PORT_NULL;
	}
	e->open = false;
}

static double
rate_of(const struct encoder *e)
{
	double fps = e->want.fps > 0 ? e->want.fps : 30;
	double rate = e->want.rate;

	if (rate <= 0) {        /* (nothing said: 6 Mbit/s for 1920x1080 at 30 in H.264, 4 in HEVC) */
		rate = e->width * (double)e->height * fps * (e->hevc ? 0.065 : 0.1);
	}
	return rate < 64e3 ? 64e3 : rate > 160e6 ? 160e6 : rate;
}

static int
gop_of(const struct encoder *e)
{
	double fps = e->want.fps > 0 ? e->want.fps : 30;
	double n = e->want.key_frames > 0 ? e->want.key_frames : 0;

	if (e->want.key_seconds > 0 && (n == 0 || e->want.key_seconds * fps < n)) {
		n = e->want.key_seconds * fps;
	}
	if (n == 0) {
		n = 2 * fps;
	}
	return e->want.all_key || n < 1 ? 1 : n > 3600 ? 3600 : (int)n;
}

/* the lowest level the size, the frame rate and the bit rate fit in, as the firmware's bit for it (H.264's table A-1, main and
 * high profiles; H.265's table A.8, main tier) */
static uint32_t
level_of(const struct encoder *e)
{
	static const struct { uint32_t size, second, kbit, bit; } avc[] = {
		{ 1620, 40500, 10000, 0x100 }, { 3600, 108000, 14000, 0x200 }, { 5120, 216000, 20000, 0x400 },
		{ 8192, 245760, 20000, 0x800 }, { 8192, 245760, 50000, 0x1000 }, { 8704, 522240, 50000, 0x2000 },
		{ 22080, 589824, 135000, 0x4000 }, { 36864, 983040, 240000, 0x8000 }, { 36864, 2073600, 240000, 0x10000 },
	}, hevc[] = {
		{ 552960, 16588800, 6000, 0x8 }, { 983040, 33177600, 10000, 0x10 }, { 2228224, 66846720, 12000, 0x20 },
		{ 2228224, 133693440, 20000, 0x40 }, { 8912896, 267386880, 25000, 0x80 }, { 8912896, 534773760, 40000, 0x100 },
		{ 8912896, 1069547520, 60000, 0x200 },
	};
	double fps = e->want.fps > 0 ? e->want.fps : 30, kbit = rate_of(e) / 1000;
	uint32_t w = (uint32_t)e->width, h = (uint32_t)e->height;
	uint32_t size = e->hevc ? ((w + 7) & ~7u) * ((h + 7) & ~7u) : ((w + 15) / 16) * ((h + 15) / 16);
	uint32_t n = e->hevc ? sizeof(hevc) / sizeof(hevc[0]) : sizeof(avc) / sizeof(avc[0]);

	for (uint32_t i = 0; i < n; i++) {
		const uint32_t *l = e->hevc ? &hevc[i].size : &avc[i].size;

		if (size <= l[0] && size * fps <= l[1] && kbit <= l[2]) {
			return l[3];
		}
	}
	return e->hevc ? 0x200 : 0x10000;
}

static int
code_point(CFTypeRef property, CVPixelBufferRef image, CFStringRef attachment, int32_t (*lookup)(CFStringRef))
{
	CFTypeRef value = property != NULL ? CFRetain(property) : image != NULL ? CVBufferCopyAttachment(image, attachment, NULL) : NULL;
	int32_t code = 2;       /* (not said) */

	if (value != NULL) {
		code = CFGetTypeID(value) == CFStringGetTypeID() ? lookup(value) : 2;
		CFRelease(value);
	}
	return code > 0 && code < 256 ? code : 2;
}

/* the colours the stream will name: those asked for, or the picture's (NULL: none yet, and BT.709 it is) */
static void
colors_of(const struct encoder *e, CVPixelBufferRef image, int color[4])
{
	color[0] = code_point(e->want.primaries, image, kCVImageBufferColorPrimariesKey, CVColorPrimariesGetIntegerCodePointForString);
	color[1] = code_point(e->want.transfer, image, kCVImageBufferTransferFunctionKey, CVTransferFunctionGetIntegerCodePointForString);
	color[2] = code_point(e->want.matrix, image, kCVImageBufferYCbCrMatrixKey, CVYCbCrMatrixGetIntegerCodePointForString);
	color[3] = image != NULL && CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	for (int i = 0; i < 3 && image == NULL; i++) {
		color[i] = color[i] == 2 ? 1 : color[i];
	}
}

/* the session started in the kernel for what is wanted, with the colours of e->color */
static OSStatus
kernel_open(struct encoder *e)
{
	uint32_t l[128];
	uint32_t k = 0;
	const struct want *w = &e->want;
	double fps = w->fps > 0 ? w->fps : 30;
	int gop = gop_of(e);
	const int *color = e->color;
	kern_return_t kr;

#define PROP(id, n) (l[k] = (id), l[k + 1] = (n), k += 2)
#define WORD(v) (l[k++] = (uint32_t)(v))
	PROP(0x2001, 2), WORD(2), WORD(fps * 65536);                    /* frames a second */
	PROP(0x1005, 2), WORD(w->profile), WORD(w->level != 0 ? w->level : level_of(e));
	PROP(0x2005004, 1), WORD(0x1000005);                            /* constant bit rate (the kernel takes no other) */
	PROP(0x2006001, 2), WORD(rate_of(e)), WORD(0);
	PROP(0x2006002, 1), WORD(1);                                    /* each key frame an IDR */
	PROP(0x2006003, 2), WORD(gop - 1), WORD(0);                     /* the P frames between them; no B frames */
	if (!e->hevc) {
		bool cavlc = w->cavlc || w->profile == 1 || w->profile == 0x20;

		PROP(0x2005002, 2), WORD(cavlc ? 0x1 : 0x2), WORD(0x1);
		PROP(0x2005025, 1), WORD(w->profile == 4 || w->profile == 0x40);        /* 8x8 transforms: high profiles */
	}
	PROP(0x200501d, 7), WORD(1), WORD(5), WORD(color[3]), WORD(1), WORD(color[0]), WORD(color[1]), WORD(color[2]);
	bool by_quality = w->quality >= 0 && w->rate <= 0;             /* (with a bit rate as well, the bit rate it is) */

	if (w->min_qp > 0 || w->max_qp > 0 || by_quality) {
		int q = 51 - (int)(w->quality * 41 + 0.5);              /* 1: 10, 0.75: 20, 0.5: 30 */
		int low = w->min_qp > 0 ? w->min_qp : by_quality ? q : 1;
		int high = w->max_qp > 0 ? w->max_qp : by_quality ? q : 51;

		PROP(0x2005009, 16);
		WORD(low * 0x10101), WORD(0), WORD(7), WORD(0), WORD(0), WORD(0);
		WORD(high * 0x10101), WORD(0), WORD(7), WORD(0), WORD(0), WORD(0);
		WORD(0), WORD(0), WORD(0), WORD(0);
	}
	const uint64_t in[5] = { (uint64_t)e->width, (uint64_t)e->height, e->hevc, (uint64_t)(uintptr_t)l, k };

	kr = IOConnectCallScalarMethod(e->kernel, 6, in, 5, NULL, NULL);
	e->open = kr == KERN_SUCCESS;
	e->rate_changed = false;
	if (verbose || !e->open) {
		syslog(e->open ? LOG_NOTICE : LOG_ERR, "hakios-video: %s encoder %dx%d, %.0f bit/s, %.2f frames/s, a key frame every %d: %#x",
		    e->hevc ? "HEVC" : "H.264", e->width, e->height, rate_of(e), fps, gop, kr);
	}
	return e->open ? 0 : ERR_MALFUNCTION;
}

/* a property while it runs: a new bit rate, or a key frame now */
static void
kernel_set(struct encoder *e, uint32_t id, uint32_t n, uint32_t a, uint32_t b)
{
	const uint32_t l[4] = { id, n, a, b };
	const uint64_t in[2] = { (uint64_t)(uintptr_t)l, 2 + n };

	IOConnectCallScalarMethod(e->kernel, 9, in, 2, NULL, NULL);
}

static void
put_int(CFMutableDictionaryRef d, CFStringRef key, int32_t value)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);

	CFDictionarySetValue(d, key, n);
	CFRelease(n);
}

/* the pictures VideoToolbox is to hand over: it converts the client's when they are others */
static OSStatus
take_pictures(struct encoder *e)
{
	const int32_t formats[2] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange };
	CFMutableDictionaryRef attributes;
	CFDictionaryRef surface;
	CFMutableArrayRef list;
	OSStatus status;

	attributes = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	for (int i = 0; i < 2; i++) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[i]);

		CFArrayAppendValue(list, n);
		CFRelease(n);
	}
	CFDictionarySetValue(attributes, kCVPixelBufferPixelFormatTypeKey, list);
	CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, surface);
	put_int(attributes, kCVPixelBufferWidthKey, e->width);
	put_int(attributes, kCVPixelBufferHeightKey, e->height);
	put_int(attributes, kCVPixelBufferBytesPerRowAlignmentKey, 128);
	status = set_attributes(e->session, attributes);
	CFRelease(list);
	CFRelease(surface);
	CFRelease(attributes);
	return status;
}

static const struct vtable *
soft_class(const struct encoder *e)
{
	return get_vtable(e->soft);
}

static void
soft_set(const void *key, const void *value, void *to)
{
	struct encoder *e = to;

	(void)soft_class(e)->base->set_property(e->soft, key, value == kCFNull ? NULL : value);
}

/* an instance of the software encoder VideoToolbox has for H.264, whose maker its library does not export */
static OSStatus
soft_avc(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out)
{
	CFArrayRef list = NULL;
	OSStatus status = ERR_COULD_NOT_FIND;

	*out = NULL;
	if (select_encoder == NULL || VTCopyVideoEncoderList(NULL, &list) != 0 || list == NULL) {
		return status;
	}
	for (CFIndex i = 0; i < CFArrayGetCount(list) && status != 0; i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(list, i);
		CFNumberRef type = CFDictionaryGetValue(d, kVTVideoEncoderList_CodecType);
		CFStringRef id = CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID);
		int32_t t = 0;

		if (type == NULL || id == NULL || !CFNumberGetValue(type, kCFNumberSInt32Type, &t) || (FourCharCode)t != codec ||
		    CFStringHasPrefix(id, CFSTR("org.hakios."))) {
			continue;
		}
		const void *keys[1] = { kVTVideoEncoderSpecification_EncoderID }, *values[1] = { id };
		CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		status = select_encoder(codec, allocator, spec, out);
		CFRelease(spec);
	}
	CFRelease(list);
	return status;
}

/* the session to Apple's software encoder, before its first picture, with all it was told; false: it stays here */
static bool
to_software(struct encoder *e, CFStringRef key, CFTypeRef value)
{
	create_fn create = e->hevc ? soft_hevc : soft_avc;
	const CMVideoDimensions size = { e->width, e->height };

	if (create == NULL || e->soft != NULL || e->frames != 0 || create(e->hevc ? 'hvc1' : 'avc1', NULL, &e->soft) != 0) {
		return false;
	}
	CFDictionaryApplyFunction(e->asked, soft_set, e);
	if (soft_class(e)->encoder->start_session(e->soft, e->session, size, e->options) != 0 ||
	    (key != NULL && soft_class(e)->base->set_property(e->soft, key, value) != 0)) {
		(void)soft_class(e)->base->invalidate(e->soft);
		CFRelease(e->soft);
		e->soft = NULL;
		(void)take_pictures(e);
		return false;
	}
	CFDictionaryApplyFunction(e->asked, soft_set, e);       /* (what it takes only once started) */
	shut(e);
	e->dead = false;
	syslog(LOG_NOTICE, "hakios-video: a %dx%d %s session goes to the software encoder (%s)", e->width, e->height,
	    e->hevc ? "HEVC" : "H.264", key != NULL ? "its profile" : "the hardware is in use");
	return true;
}

/* ----------------------------------------------------- properties ----------------------------------------------------- */

static bool
number(CFTypeRef v, double *out)
{
	return v != NULL && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue(v, kCFNumberDoubleType, out) && *out == *out;
}

static bool
truth(CFTypeRef v)
{
	double n = 0;

	return v == kCFBooleanTrue || (number(v, &n) && n != 0);
}

static void
keep(CFTypeRef *slot, CFTypeRef value)
{
	if (value != NULL) {
		CFRetain(value);
	}
	if (*slot != NULL) {
		CFRelease(*slot);
	}
	*slot = value;
}

/* "H264_High_4_1", "HEVC_Main_AutoLevel": the firmware's profile and level; false: not one the core encodes here */
static bool
take_profile(struct encoder *e, CFTypeRef value)
{
	static const struct { const char *name; int profile; } avc[] = { { "Baseline", 1 }, { "Main", 2 }, { "High", 4 },
		{ "ConstrainedBaseline", 0x20 }, { "ConstrainedHigh", 0x40 } };
	static const struct { const char *name; int bit; } levels[] = { { "1_3", 0x10 }, { "3_0", 0x100 }, { "3_1", 0x200 },
		{ "3_2", 0x400 }, { "4_0", 0x800 }, { "4_1", 0x1000 }, { "4_2", 0x2000 }, { "5_0", 0x4000 }, { "5_1", 0x8000 },
		{ "5_2", 0x10000 }, { "AutoLevel", 0 } };
	char s[64], *level;

	if (value == NULL) {
		e->want.profile = e->hevc ? 1 : 4;
		e->want.level = 0;
		return true;
	}
	if (CFGetTypeID(value) != CFStringGetTypeID() || !CFStringGetCString(value, s, sizeof(s), kCFStringEncodingASCII)) {
		return false;
	}
	if (e->hevc) {
		return strcmp(s, "HEVC_Main_AutoLevel") == 0;
	}
	if (strncmp(s, "H264_", 5) != 0 || (level = strchr(s + 5, '_')) == NULL) {
		return false;
	}
	*level++ = 0;
	for (size_t i = 0; i < sizeof(avc) / sizeof(avc[0]); i++) {
		for (size_t j = 0; strcmp(s + 5, avc[i].name) == 0 && j < sizeof(levels) / sizeof(levels[0]); j++) {
			if (strcmp(level, levels[j].name) == 0) {
				/* (a level too low for the picture would be a stream that lies: the one it needs then) */
				e->want.profile = avc[i].profile;
				e->want.level = levels[j].bit != 0 && (uint32_t)levels[j].bit >= level_of(e) ? levels[j].bit : 0;
				return true;
			}
		}
	}
	return false;
}

/* what a session can be asked for: those that change something, and those whose wish is met as it is (no B frames, nothing held
 * back, one picture at a time: `held') */
enum prop { P_NONE, P_RATE, P_FPS, P_KEY_FRAMES, P_KEY_SECONDS, P_PROFILE, P_ENTROPY, P_TEMPORAL, P_QUALITY, P_MIN_QP, P_MAX_QP,
	P_MATRIX, P_PRIMARIES, P_TRANSFER, P_HELD, P_HARDWARE, P_PENDING, P_POOL_SHARED };
static struct { const char *name; enum prop p; char type; CFStringRef key; } props[] = {
	{ "AverageBitRate", P_RATE, 'n' }, { "ExpectedFrameRate", P_FPS, 'n' }, { "MaxKeyFrameInterval", P_KEY_FRAMES, 'n' },
	{ "MaxKeyFrameIntervalDuration", P_KEY_SECONDS, 'n' }, { "ProfileLevel", P_PROFILE, 'p' }, { "H264EntropyMode", P_ENTROPY, 'e' },
	{ "AllowTemporalCompression", P_TEMPORAL, 'b' }, { "Quality", P_QUALITY, 'n' }, { "MinAllowedFrameQP", P_MIN_QP, 'n' },
	{ "MaxAllowedFrameQP", P_MAX_QP, 'n' }, { "YCbCrMatrix", P_MATRIX, 's' }, { "ColorPrimaries", P_PRIMARIES, 's' },
	{ "TransferFunction", P_TRANSFER, 's' },
	{ "AllowFrameReordering", P_HELD, 'b' }, { "AllowOpenGOP", P_HELD, 'b' }, { "RealTime", P_HELD, 'b' },
	{ "MaxFrameDelayCount", P_HELD, 'n' }, { "DataRateLimits", P_HELD, 'a' }, { "Priority", P_HELD, 'n' },
	{ "PrioritizeEncodingSpeedOverQuality", P_HELD, 'b' }, { "MaximizePowerEfficiency", P_HELD, 'b' },
	{ "SourceFrameCount", P_HELD, 'n' }, { "ExpectedDuration", P_HELD, 'n' }, { "ThrottleForBackground", P_HELD, 'b' },
	{ "UsingHardwareAcceleratedVideoEncoder", P_HARDWARE, 'B' }, { "NumberOfPendingFrames", P_PENDING, 'N' },
	{ "PixelBufferPoolIsShared", P_POOL_SHARED, 'B' },
};
#define NPROPS (sizeof(props) / sizeof(props[0]))
static CFStringRef key_force;
static CFDictionaryRef supported[2];            /* H.264's, HEVC's */

static OSStatus
set_property(void *object, CFStringRef key, CFTypeRef value)
{
	struct encoder *e = derived_storage(object);
	enum prop p = P_NONE;
	OSStatus status = 0;
	double n = 0;

	if (key == NULL) {
		return kVTParameterErr;
	}
	if (verbose) {
		CFStringRef s = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@ = %@"), key, value);
		char line[900] = "";

		if (s != NULL) {
			CFStringGetCString(s, line, sizeof(line), kCFStringEncodingUTF8);
			CFRelease(s);
		}
		syslog(LOG_NOTICE, "hakios-video: %p set %s", (void *)e, line);
	}
	for (size_t i = 0; i < NPROPS; i++) {
		if (props[i].key != NULL && CFEqual(props[i].key, key)) {
			p = props[i].p;
		}
	}
	pthread_mutex_lock(&e->lock);
	if (e->soft != NULL) {
		pthread_mutex_unlock(&e->lock);
		return soft_class(e)->base->set_property(e->soft, key, value);
	}
	switch (p) {
	case P_RATE:
		if (value != NULL && (!number(value, &n) || n < 0)) {
			status = kVTParameterErr;
		} else if (n != e->want.rate) {
			e->want.rate = n;
			e->rate_changed = true;
		}
		break;
	case P_FPS:
		status = value != NULL && (!number(value, &n) || n < 0 || n > 960) ? kVTParameterErr : 0;
		e->want.fps = status == 0 ? n : e->want.fps;
		break;
	case P_KEY_FRAMES:
		status = value != NULL && (!number(value, &n) || n < 0) ? kVTParameterErr : 0;
		e->want.key_frames = status == 0 ? (n > 1e6 ? 1000000 : (int32_t)n) : e->want.key_frames;
		break;
	case P_KEY_SECONDS:
		status = value != NULL && (!number(value, &n) || n < 0) ? kVTParameterErr : 0;
		e->want.key_seconds = status == 0 ? n : e->want.key_seconds;
		break;
	case P_PROFILE:
		status = take_profile(e, value) || to_software(e, key, value) ? 0 : kVTPropertyNotSupportedErr;
		break;
	case P_ENTROPY:
		e->want.cavlc = value != NULL && CFEqual(value, CFSTR("CAVLC"));
		break;
	case P_TEMPORAL:
		e->want.all_key = value != NULL && !truth(value);
		break;
	case P_QUALITY:
		status = value != NULL && !number(value, &n) ? kVTParameterErr : 0;
		e->want.quality = status != 0 ? e->want.quality : value == NULL ? -1 : n < 0 ? 0 : n > 1 ? 1 : n;
		break;
	case P_MIN_QP:
	case P_MAX_QP:
		if (value != NULL && (!number(value, &n) || n < 1 || n > 51)) {
			status = kVTParameterErr;
		} else if (p == P_MIN_QP) {
			e->want.min_qp = (int32_t)n;
		} else {
			e->want.max_qp = (int32_t)n;
		}
		break;
	case P_MATRIX:
		keep(&e->want.matrix, value);
		break;
	case P_PRIMARIES:
		keep(&e->want.primaries, value);
		break;
	case P_TRANSFER:
		keep(&e->want.transfer, value);
		break;
	case P_HELD:
		break;
	default:
		status = kVTPropertyNotSupportedErr;
		break;
	}
	CFDictionarySetValue(e->asked, key, value != NULL ? value : kCFNull);
	pthread_mutex_unlock(&e->lock);
	return status;
}

static OSStatus
copy_property(void *object, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct encoder *e = derived_storage(object);
	enum prop p = P_NONE;
	double n = 0;

	if (e->soft != NULL) {
		return soft_class(e)->base->copy_property(e->soft, key, allocator, out);
	}
	for (size_t i = 0; i < NPROPS && key != NULL; i++) {
		if (props[i].key != NULL && CFEqual(props[i].key, key)) {
			p = props[i].p;
		}
	}
	switch (p) {
	case P_HARDWARE:
		*(CFTypeRef *)out = kCFBooleanTrue;
		return 0;
	case P_POOL_SHARED:
		*(CFTypeRef *)out = kCFBooleanFalse;
		return 0;
	case P_RATE:
		n = rate_of(e);
		break;
	case P_FPS:
		n = e->want.fps;
		break;
	case P_KEY_FRAMES:
		n = e->want.key_frames;
		break;
	case P_KEY_SECONDS:
		n = e->want.key_seconds;
		break;
	case P_PENDING:
		break;
	default:
		return kVTPropertyNotSupportedErr;
	}
	*(CFTypeRef *)out = CFNumberCreate(allocator, kCFNumberDoubleType, &n);
	return 0;
}

static CFDictionaryRef
make_supported(bool hevc)
{
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	static const char *const profiles[] = { "Baseline", "Main", "High" };
	static const char *const levels[] = { "3_0", "3_1", "3_2", "4_0", "4_1", "4_2", "5_0", "5_1", "5_2", "AutoLevel" };

	for (size_t i = 0; i < NPROPS; i++) {
		CFMutableDictionaryRef d;
		char t = props[i].type;

		if (props[i].key == NULL || (hevc && t == 'e')) {
			continue;
		}
		d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionarySetValue(d, kVTPropertyReadWriteStatusKey, t == 'B' || t == 'N' ? kVTPropertyReadWriteStatus_ReadOnly :
		    kVTPropertyReadWriteStatus_ReadWrite);
		if (t == 'b' || t == 'B') {
			CFDictionarySetValue(d, kVTPropertyTypeKey, kVTPropertyType_Boolean);
		} else if (t == 'n' || t == 'N') {
			CFDictionarySetValue(d, kVTPropertyTypeKey, kVTPropertyType_Number);
		} else if (t == 'p' || t == 'e') {
			CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

			if (t == 'e') {
				CFArrayAppendValue(list, CFSTR("CAVLC"));
				CFArrayAppendValue(list, CFSTR("CABAC"));
			} else if (hevc) {
				CFArrayAppendValue(list, CFSTR("HEVC_Main_AutoLevel"));
			} else {
				for (size_t p = 0; p < 3; p++) {
					for (size_t q = 0; q < sizeof(levels) / sizeof(levels[0]); q++) {
						CFStringRef s = CFStringCreateWithFormat(NULL, NULL, CFSTR("H264_%s_%s"), profiles[p], levels[q]);

						CFArrayAppendValue(list, s);
						CFRelease(s);
					}
				}
				CFArrayAppendValue(list, CFSTR("H264_ConstrainedBaseline_AutoLevel"));
				CFArrayAppendValue(list, CFSTR("H264_ConstrainedHigh_AutoLevel"));
			}
			CFDictionarySetValue(d, kVTPropertyTypeKey, kVTPropertyType_Enumeration);
			CFDictionarySetValue(d, kVTPropertySupportedValueListKey, list);
			CFRelease(list);
		}
		CFDictionarySetValue(all, props[i].key, d);
		CFRelease(d);
	}
	return all;
}

static OSStatus
copy_supported_properties(void *object, CFDictionaryRef *out)
{
	struct encoder *e = derived_storage(object);

	if (e->soft != NULL) {
		return soft_class(e)->encoder->copy_supported_properties(e->soft, out);
	}
	*out = CFRetain(supported[e->hevc]);
	return 0;
}

/* ----------------------------------------------------- the session ----------------------------------------------------- */

static OSStatus
start_session(void *object, VTVideoEncoderSession session, CMVideoDimensions size, CFDictionaryRef options)
{
	struct encoder *e = derived_storage(object);

	if (size.width < 128 || size.height < 128 || size.width > 4096 || size.height > 4096 ||
	    (size.width + 15) / 16 * ((size.height + 15) / 16) > 36864 || (size.width & 1) != 0 ||
	    (size.height & 1) != 0) {
		return ERR_COULD_NOT_FIND;      /* (the software's) */
	}
	e->session = session;
	e->width = size.width;
	e->height = size.height;
	e->options = options != NULL ? CFRetain(options) : NULL;
	take_profile(e, NULL);
	e->kernel = open_service();
	if (e->kernel == MACH_PORT_NULL) {
		return ERR_COULD_NOT_FIND;
	}
	return take_pictures(e);
}

/* the packet's units one by one: `each' with where a unit begins and its length */
static size_t
next_unit(const uint8_t *b, size_t len, size_t *at)
{
	size_t i = *at, end;

	while (i + 3 <= len && !(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)) {
		i++;
	}
	if (i + 3 >= len) {
		return 0;
	}
	*at = i += 3;
	for (end = i; end + 3 <= len; end++) {
		if (b[end] == 0 && b[end + 1] == 0 && b[end + 2] <= 1) {
			break;
		}
	}
	if (end + 3 > len) {
		end = len;
	}
	return end - i;
}

/* the format of the stream from its parameter sets in Annex B */
static OSStatus
make_format(struct encoder *e, const uint8_t *b, size_t len, CVPixelBufferRef image)
{
	const uint8_t *set[8];
	size_t size[8], count = 0, at = 0, n;
	CMVideoFormatDescriptionRef f = NULL, with = NULL;
	CFMutableDictionaryRef x;
	const struct { CFTypeRef value; CFStringRef attachment, extension; } colour[] = {
		{ e->want.matrix, kCVImageBufferYCbCrMatrixKey, kCMFormatDescriptionExtension_YCbCrMatrix },
		{ e->want.primaries, kCVImageBufferColorPrimariesKey, kCMFormatDescriptionExtension_ColorPrimaries },
		{ e->want.transfer, kCVImageBufferTransferFunctionKey, kCMFormatDescriptionExtension_TransferFunction },
	};
	CFDictionaryRef had;
	OSStatus status;

	if (e->format != NULL && len == e->sets_len && memcmp(b, e->sets, len) == 0) {
		return 0;
	}
	while (count < 8 && (n = next_unit(b, len, &at)) != 0) {
		while (n > 1 && b[at + n - 1] == 0) {   /* (a set ends with a one bit: zeros after it are not its) */
			n--;
		}
		set[count] = b + at;
		size[count++] = n;
		at += n;
	}
	status = e->hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, set, size, 4, NULL, &f) :
	    CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, set, size, 4, &f);
	if (status != 0) {
		return status;
	}
	/* ... and the colours, in words, for who reads the file and not the stream */
	had = CMFormatDescriptionGetExtensions(f);
	x = had != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, had) :
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	for (int i = 0; i < 3; i++) {
		CFTypeRef v = colour[i].value != NULL ? CFRetain(colour[i].value) : CVBufferCopyAttachment(image, colour[i].attachment, NULL);

		if (v != NULL) {
			CFDictionarySetValue(x, colour[i].extension, v);
			CFRelease(v);
		}
	}
	CFDictionarySetValue(x, kCMFormatDescriptionExtension_FullRangeVideo, e->color[3] ? kCFBooleanTrue : kCFBooleanFalse);
	status = CMVideoFormatDescriptionCreate(NULL, CMFormatDescriptionGetMediaSubType(f), e->width, e->height, x, &with);
	CFRelease(x);
	CFRelease(f);
	if (status != 0) {
		return status;
	}
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	e->format = with;
	free(e->sets);
	e->sets = malloc(len);
	e->sets_len = e->sets != NULL ? len : 0;
	if (e->sets != NULL) {
		memcpy(e->sets, b, len);
	}
	return 0;
}

/* a packet in Annex B as a sample: each unit with its length before it */
static OSStatus
make_sample(struct encoder *e, size_t len, bool key, CMTime pts, CMTime duration, CMSampleBufferRef *out)
{
	const CMSampleTimingInfo timing = { duration, pts, kCMTimeInvalid };
	size_t at = 0, n, units = 0, total = 0;
	CMBlockBufferRef block = NULL;
	CFArrayRef attachments;
	uint8_t *d, *to;
	OSStatus status;

	while ((n = next_unit(e->packet, len, &at)) != 0) {
		units++;
		at += n;
	}
	if (units == 0 || e->format == NULL || (d = to = malloc(len + units)) == NULL) {
		return ERR_MALFUNCTION;
	}
	for (at = 0; (n = next_unit(e->packet, len, &at)) != 0; at += n) {
		to[0] = (uint8_t)(n >> 24);
		to[1] = (uint8_t)(n >> 16);
		to[2] = (uint8_t)(n >> 8);
		to[3] = (uint8_t)n;
		memcpy(to + 4, e->packet + at, n);
		to += 4 + n;
	}
	total = (size_t)(to - d);
	status = CMBlockBufferCreateWithMemoryBlock(NULL, d, total, kCFAllocatorMalloc, NULL, 0, total, 0, &block);
	if (status != 0) {
		free(d);
		return status;
	}
	status = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &total, out);
	CFRelease(block);
	if (status != 0) {
		return status;
	}
	attachments = CMSampleBufferGetSampleAttachmentsArray(*out, true);
	if (attachments != NULL && CFArrayGetCount(attachments) > 0) {
		CFMutableDictionaryRef a = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);

		if (!key) {
			CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
		}
		CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
	}
	return 0;
}

/* the kernel's session for this picture's colours (NULL: none yet) */
static bool
start(struct encoder *e, CVPixelBufferRef image)
{
	colors_of(e, image, e->color);
	return kernel_open(e) == 0;
}

/* one picture in and its packet out */
static OSStatus
encode_one(struct encoder *e, CVPixelBufferRef image, CMTime pts, CMTime duration, bool force_key, CMSampleBufferRef *sample)
{
	IOSurfaceRef surface = CVPixelBufferGetIOSurface(image);
	OSType format = CVPixelBufferGetPixelFormatType(image);
	bool full = format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	uint64_t tag;
	OSStatus status;
	kern_return_t kr;
	int color[4];

	if (e->dead) {
		return ERR_MALFUNCTION;
	}
	if (surface == NULL || (!full && format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)) {
		return kVTPixelTransferNotSupportedErr;
	}
	if (e->frames == 0) {
		colors_of(e, image, color);
		if (memcmp(color, e->color, sizeof(color)) != 0) {      /* (prepared for other colours: again) */
			IOConnectCallScalarMethod(e->kernel, 3, NULL, 0, NULL, NULL);
			e->open = false;
			(void)start(e, image);
		}
	}
	if (!e->open) {
		e->dead = true;
		return ERR_MALFUNCTION;
	}
	if (e->rate_changed) {
		e->rate_changed = false;
		kernel_set(e, 0x2006001, 2, (uint32_t)rate_of(e), 0);
	}
	if (force_key && e->frames != 0) {
		kernel_set(e, 0x2006004, 1, 1, 0);
	}
	/* (the tag is the picture's time for the rate control, in microseconds: a steady clock, one of its own) */
	tag = e->next_tag;
	e->next_tag += (uint64_t)(1e6 / (e->want.fps > 0 ? e->want.fps : 30));
	const uint64_t in[3] = { IOSurfaceGetID(surface), tag, 200 };

	kr = IOConnectCallScalarMethod(e->kernel, 7, in, 3, NULL, NULL);
	for (int tries = 0; kr == KERN_SUCCESS && tries < 8;) {
		const uint64_t take[3] = { 250, (uint64_t)(uintptr_t)e->packet, e->packet_room };
		uint64_t got[3] = { 0 };
		uint32_t n = 3;

		kr = IOConnectCallScalarMethod(e->kernel, 8, take, 3, got, &n);
		if (kr == kIOReturnOverrun) {
			size_t room = e->packet_room != 0 ? e->packet_room * 2 : 1 << 20;
			uint8_t *more = room <= 32 << 20 ? realloc(e->packet, room) : NULL;

			if (more != NULL) {
				e->packet = more;
				e->packet_room = room;
				kr = KERN_SUCCESS;
			}
			continue;
		}
		if (kr == kIOReturnNotReady) {
			kr = ++tries < 4 ? KERN_SUCCESS : kr;
			continue;
		}
		if (kr != KERN_SUCCESS) {
			break;
		}
		if (got[1] & 0x80) {            /* the parameter sets, before the first picture */
			if ((status = make_format(e, e->packet, got[2], image)) != 0) {
				e->dead = true;
				return status;
			}
			continue;
		}
		if (got[0] != tag) {            /* (one given up earlier) */
			continue;
		}
		e->frames++;
		return make_sample(e, got[2], (got[1] & 0x20) != 0, pts, duration, sample);
	}
	syslog(LOG_ERR, "hakios-video: picture %u was not encoded (%#x)", e->frames, kr);
	e->dead = true;
	return ERR_MALFUNCTION;
}

static OSStatus
encode_frame(void *object, VTVideoEncoderFrame frame, CVPixelBufferRef image, CMTime pts, CMTime duration, CFDictionaryRef options,
    uint32_t *info)
{
	struct encoder *e = derived_storage(object);
	bool force = options != NULL && CFGetTypeID(options) == CFDictionaryGetTypeID() && key_force != NULL &&
	    truth(CFDictionaryGetValue(options, key_force));
	CMSampleBufferRef sample = NULL;
	OSStatus status;

	if (info != NULL) {
		*info = 0;
	}
	pthread_mutex_lock(&e->lock);
	if (e->soft == NULL && !e->open && !e->dead && image != NULL && !start(e, image)) {
		(void)to_software(e, NULL, NULL);
	}
	if (e->soft != NULL) {
		pthread_mutex_unlock(&e->lock);
		return soft_class(e)->encoder->encode_frame(e->soft, frame, image, pts, duration, options, info);
	}
	status = image != NULL ? encode_one(e, image, pts, duration, force, &sample) : kVTParameterErr;
	pthread_mutex_unlock(&e->lock);
	/* (outside the lock: the client's own code may run in it and ask this encoder something) */
	emit(e->session, frame, status, 0, sample);
	if (sample != NULL) {
		CFRelease(sample);
	}
	return status;
}

/* before the first picture, when the client says so: starting the core takes 0.3 s */
static OSStatus
prepare(void *object)
{
	struct encoder *e = derived_storage(object);
	OSStatus status = 0;

	pthread_mutex_lock(&e->lock);
	if (e->soft == NULL && !e->open && !e->dead && !start(e, NULL)) {
		(void)to_software(e, NULL, NULL);
	}
	if (e->soft != NULL && soft_class(e)->encoder->prepare != NULL) {
		status = soft_class(e)->encoder->prepare(e->soft);
	}
	pthread_mutex_unlock(&e->lock);
	return status;
}

static OSStatus
complete_frames(void *object, CMTime until)
{
	struct encoder *e = derived_storage(object);

	if (e->soft != NULL) {
		return soft_class(e)->encoder->complete_frames(e->soft, until);
	}
	return 0;                               /* (each picture's packet is out before encode_frame returns) */
}

static OSStatus
invalidate(void *object)
{
	struct encoder *e = derived_storage(object);

	pthread_mutex_lock(&e->lock);
	if (e->soft != NULL) {
		(void)soft_class(e)->base->invalidate(e->soft);
	}
	shut(e);
	e->dead = true;
	pthread_mutex_unlock(&e->lock);
	return 0;
}

static void
finalize(void *object)
{
	struct encoder *e = derived_storage(object);

	shut(e);
	if (e->soft != NULL) {
		CFRelease(e->soft);
	}
	if (e->options != NULL) {
		CFRelease(e->options);
	}
	CFRelease(e->asked);
	keep(&e->want.matrix, NULL);
	keep(&e->want.primaries, NULL);
	keep(&e->want.transfer, NULL);
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	free(e->packet);
	free(e->sets);
	pthread_mutex_destroy(&e->lock);
}

static OSStatus
create_instance(FourCharCode codec, CFAllocatorRef allocator, VTVideoEncoderRef *out)
{
	OSStatus status;
	struct encoder *e;

	*out = NULL;
	status = derived_create(allocator, &vtable, get_class_id(), out);
	if (status == 0) {
		e = derived_storage(*out);
		memset(e, 0, sizeof(*e));
		pthread_mutex_init(&e->lock, NULL);
		e->want.quality = -1;
		e->asked = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		e->hevc = codec == 'hvc1';
	}
	return status;
}

static void
register_encoders(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);
	void *hevc = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	CFStringRef *p;
	OSStatus status[2];

	if (vt == NULL || cm == NULL) {
		syslog(LOG_ERR, "hakios-video: no VideoToolbox or CoreMedia: no hardware encoder registered");
		return;
	}
	get_class_id = dlsym(vt, "VTVideoEncoderGetClassID");
	set_attributes = dlsym(vt, "VTEncoderSessionSetPixelBufferAttributes");
	emit = dlsym(vt, "VTEncoderSessionEmitEncodedFrame");
	register_encoder = dlsym(vt, "VTRegisterVideoEncoderWithInfo");
	derived_create = dlsym(cm, "CMDerivedObjectCreate");
	derived_storage = dlsym(cm, "CMBaseObjectGetDerivedStorage");
	get_vtable = dlsym(cm, "CMBaseObjectGetVTable");
	soft_hevc = get_vtable != NULL && hevc != NULL ? (create_fn)dlsym(hevc, "HEVCVideoEncoder_CreateInstance") : NULL;
	select_encoder = get_vtable != NULL ? dlsym(vt, "VTSelectAndCreateVideoEncoderInstance") : NULL;
	if (!get_class_id || !set_attributes || !emit || !register_encoder || !derived_create || !derived_storage) {
		syslog(LOG_ERR, "hakios-video: VideoToolbox has not what an encoder needs: none registered");
		return;
	}
	for (size_t i = 0; i < NPROPS; i++) {
		char name[96];

		snprintf(name, sizeof(name), "kVTCompressionPropertyKey_%s", props[i].name);
		p = dlsym(vt, name);
		props[i].key = p != NULL ? *p : NULL;
	}
	p = dlsym(vt, "kVTEncodeFrameOptionKey_ForceKeyFrame");
	key_force = p != NULL ? *p : NULL;
	base_class.version = 1;
	base_class.storage = sizeof(struct encoder);
	base_class.invalidate = invalidate;
	base_class.finalize = finalize;
	base_class.copy_property = copy_property;
	base_class.set_property = set_property;
	encoder_class.version = 3;
	encoder_class.start_session = start_session;
	encoder_class.encode_frame = encode_frame;
	encoder_class.complete_frames = complete_frames;
	encoder_class.copy_supported_properties = copy_supported_properties;
	encoder_class.prepare = prepare;
	vtable.base = &base_class;
	vtable.encoder = &encoder_class;
	for (int i = 0; i < 2; i++) {
		const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("VTEncoderName"), kVTVideoEncoderList_IsHardwareAccelerated };
		const void *values[] = { i ? CFSTR("org.hakios.videoencoder.venus.hevc") : CFSTR("org.hakios.videoencoder.venus.avc"),
			i ? CFSTR("HEVC (Venus)") : CFSTR("H.264 (Venus)"), kCFBooleanTrue };
		CFDictionaryRef d = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		supported[i] = make_supported(i);
		status[i] = register_encoder(i ? 'hvc1' : 'avc1', d, create_instance);
		CFRelease(d);
	}
	syslog(LOG_NOTICE, "hakios-video: the hardware's encoders registered (H.264 %d, HEVC %d)", (int)status[0], (int)status[1]);
}

/* the service is there: at once, or when the kernel has brought the core up */
static void
service_is_up(__unused void *context, io_iterator_t services)
{
	static dispatch_once_t once;
	io_service_t service;
	bool any = false;

	while ((service = IOIteratorNext(services)) != MACH_PORT_NULL) {
		IOObjectRelease(service);
		any = true;
	}
	if (any) {
		dispatch_once(&once, ^{
			register_encoders();
		});
	}
}

/*
 * Registers the encoder in this process, when the phone has the hardware. The kernel brings the core up about a minute
 * after its start (sm7150_venus.c, venus_delay), long after cameracaptured's: looking once left that one with Apple's
 * software encoder until it started again (36 s for a film's first picture, 12-25). VideoToolbox looks its encoders up
 * for each session, so a later registration serves every session made after it.
 */
__attribute__((visibility("hidden"))) void
hakios_video_encoder_register(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	IONotificationPortRef port;
	io_iterator_t services = MACH_PORT_NULL;
	kern_return_t kr;

	sysctlbyname("kern.bootargs", args, &size, NULL, 0);
	verbose = strstr(args, "hakios_venc=2") != NULL || getenv("HAKIOS_VENC_VERBOSE") != NULL;
	if (strstr(args, "hakios_venc=0") != NULL) {
		syslog(LOG_NOTICE, "hakios-video: no hardware encoder registered (hakios_venc=0)");
		return;
	}
	port = IONotificationPortCreate(kIOMainPortDefault);
	if (port == NULL) {
		syslog(LOG_ERR, "hakios-video: no notification port: no hardware encoder registered");
		return;
	}
	IONotificationPortSetDispatchQueue(port, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
	kr = IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, IOServiceMatching("HakiosVideo"), service_is_up, NULL,
	    &services);
	if (kr != KERN_SUCCESS) {
		syslog(LOG_ERR, "hakios-video: the HakiosVideo service cannot be waited for (%#x): no hardware encoder registered", kr);
		IONotificationPortDestroy(port);
		return;
	}
	service_is_up(NULL, services);  /* the ones there already; this also arms the notification */
}
