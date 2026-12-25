/*
 * ExampleIPB.videoencoder: VideoToolbox's encoders of ours, for every process: the phone's video hardware
 * (video_encoder.c) and Apple's own software HEVC encoder behind it.
 *
 * How VideoToolbox finds it: _vtLoadVideoEncodersGuts dlopen()s a fixed list and calls each one's register function;
 * /System/Library/VideoEncoders/ExampleIPB.videoencoder with ExampleIPBEncoderRegister is on it and no iOS build ships
 * it, as its twin for decoders (video_decoder.c). init binds /hakios/videoencoders over that (empty) directory. A system
 * image made before 12-25 lacks the directory (mkimage26.py left empty ones out): for those the same code is inserted,
 * as libhakios-encoders.dylib, into the services that need it (etc/inject.conf), and does nothing where the plug-in is.
 *
 * Why every process: a session is made in cameracaptured (films), videocodecd (VTCompressionSession, HEIC) or
 * mediaplaybackd (AVAssetWriter: screen recording, movies of apps), and before any of that the program that asks looks
 * for the codec in its own list (-[AVVideoSettingsVideoOutputSettings encoderIsAvailableOnCurrentSystemReturningError:],
 * VTCopyVideoEncoderList). iOS has only the iPhone's hardware HEVC encoders, so replayd got AVFoundationErrorDomain
 * -11834, "encoder not found", and no recording (12-25).
 *
 * The software one: VCPHEVC.videocodec has an encoder, HEVCVideoEncoder_CreateInstance, which its own registration
 * (VCPHEVCRegisterEncoder, an empty function) leaves out. Every HEIC picture is written with it. Found by the corvette
 * port (userland/src/inject_media.c, for mediaserverd) and for chronod's icons by the davinci port (4c144505).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <syslog.h>
#include <unistd.h>

extern void hakios_video_encoder_register(void);        /* video_encoder.c */

__attribute__((visibility("default"))) OSStatus
ExampleIPBEncoderRegister(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	OSStatus (*register_encoder)(uint32_t, CFDictionaryRef, void *) = dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
	const void *keys[] = { kVTVideoEncoderList_EncoderID, kVTVideoEncoderList_EncoderName,
		kVTVideoEncoderList_IsHardwareAccelerated };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info;
	OSStatus status;

	hakios_video_encoder_register();
	if (create == NULL || register_encoder == NULL) {
		syslog(LOG_ERR, "hakios-video: no software HEVC encoder to register");
		return 0;
	}
	info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	if (status != 0) {
		syslog(LOG_ERR, "hakios-video: the software HEVC encoder was not registered (%d)", (int)status);
	}
	return status;
}

#ifdef INSERTED
__attribute__((constructor)) static void
register_in_service(void)
{
	if (access("/System/Library/VideoEncoders/ExampleIPB.videoencoder", F_OK) != 0) {
		(void)ExampleIPBEncoderRegister();
	}
}
#endif
