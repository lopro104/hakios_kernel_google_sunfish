/*
 * libhakios-videocodecd.dylib: an HEVC encoder for videocodecd, the process that encodes and decodes for the others on
 * iOS 27 (etc/inject.conf). Every picture written as HEIC goes through it: chronod's copies of the app icons, Photos'
 * and any app's pictures by ImageIO.
 *
 * iOS registers only the iPhone's hardware HEVC encoders (com.apple.videotoolbox.videoencoder.hevc, behind its AVE), and
 * nothing on the way to a HEIC file asks whether there is one: each write failed (VTVideoEncoderSelection -12908,
 * CMPhotoCompressionSessionAddImage -12782, "session write failed"). Apple's software codec VCPHEVC.videocodec has an
 * encoder too, HEVCVideoEncoder_CreateInstance, which its own registration (VCPHEVCRegisterEncoder, an empty function)
 * leaves out. It is registered here, as not hardware accelerated.
 *
 * Found by the corvette port (userland/src/inject_media.c, for mediaserverd) and for chronod's icons by the davinci port
 * (4c144505, components/media/inject_heic.c); the registration in the process that asks is not enough: the session is
 * videocodecd's.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

extern void hakios_video_encoder_register(void);        /* components/video/video_encoder.c: the phone's hardware */

__attribute__((constructor))
static void
hakios_videocodecd_init(void)
{
	const char *name = getprogname();
	void *codec, *vt, *create;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *);
	CFStringRef *id, *title, *hardware;
	CFDictionaryRef info;
	int status;

	if (name == NULL || strcmp(name, "videocodecd") != 0) {
		return;
	}
	hakios_video_encoder_register();
	codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	register_encoder = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	id = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	title = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	hardware = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	if (create == NULL || register_encoder == NULL || id == NULL || title == NULL || hardware == NULL) {
		syslog(LOG_ERR, "hakios: videocodecd: no software HEVC encoder to register");
		return;
	}
	const void *keys[] = { *id, *title, *hardware };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	syslog(LOG_NOTICE, "hakios: videocodecd: the software HEVC encoder registered (%d)", status);
}
