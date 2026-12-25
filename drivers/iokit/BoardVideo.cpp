/*
 * HakiosVideo: the phone's video decoder (board/sm7150_venus.c, boot-arg venus=7) for VideoToolbox's decoder of ours
 * (components/video/video_decoder.c, in videocodecd). Published once the core has answered SYS_INIT.
 *
 * One decoder session at a time: the client that opens it owns it until it closes it or goes (clientClose(), which
 * IOKit calls for a client that dies as well: the session is ended as a close would, so a crashed videocodecd leaves
 * the core free). Another client's open is told kIOReturnBusy, and its VideoToolbox session takes the software
 * decoder. Everything is scalars (externalMethod):
 *
 *   0 open    in: width, height [, 1: zero copy, + 2: HEVC (else H.264)]
 *   1 decode  in: address and length of one access unit (Annex B) in the caller's memory, its tag, 1 = end of stream
 *   2 frame   in: the IOSurface to put the next decoded frame into (0: thrown away), how long to wait (ms)
 *             out: its tag, its flags, its size (width << 16 | height); kIOReturnNotReady: none yet; kIOReturnNoFrames
 *             (kIOReturnUnderrun): the end of the stream and none left
 *   3 close
 *   4 lend    in: an IOSurface for the decoder to write a frame into itself (open's third scalar 1: zero copy)
 *             kIOReturnNoSpace: enough are lent; kIOReturnBadArgument: not the layout the core writes
 *   5 take    in: how long to wait (ms); out: tag, flags, size, the surface's id, 1 = a frame (0: given back unwritten)
 *
 * Zero copy (open in: width, height, 1): no copy -- the client lends surfaces of its pool (4) and the core decodes into
 * them; take (5) says which holds the next frame. A lent surface is held here until it is taken or the session ends.
 *
 * The encoder (sm7150_venus_enc.h), a session in the decoder's place:
 *
 *   6 open    in: width, height, 1 = HEVC (else H.264), address and words of the list of properties to set
 *   7 picture in: an NV12 IOSurface (0: the end of the stream), the tag its packet will have, how long to wait (ms)
 *             kIOReturnNotReady: no input buffer free yet (take packets)
 *   8 packet  in: how long to wait (ms), address and room for it; out: its tag, flags, length; kIOReturnNotReady: none
 *             yet; kIOReturnOverrun: it needs more room; kIOReturnUnderrun: the end and none left
 *   9 set     in: address and words of a list, while the session runs
 *
 * The frame is copied by the kernel from the core's buffer into the surface's planes (NV12, the layout the client
 * asked VideoToolbox's pool for: rows of a multiple of 128 bytes, the chroma plane after a multiple of 32 rows). The
 * surface's memory must be the kernel's (a surface made by IOSurface.framework), not memory of the client's own.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/errno.h>
#include "MiniIOSurface.h"

struct hakios_venus_dst {
	uint8_t *y, *c;
	uint32_t y_stride, c_stride, y_rows, c_rows;
};

extern "C" {
int hakios_venus_open(uint32_t width, uint32_t height, int zc, int hevc);
int hakios_venus_lend(uint32_t sid, uint64_t va, uint64_t bytes, uint32_t ystride, uint64_t coff);
int hakios_venus_take(uint32_t ms, uint32_t *sid, uint64_t *tag, uint32_t *flags, uint32_t *size, int *filled);
void hakios_venus_close(void);
int hakios_venus_decode(uint64_t data, uint32_t len, uint64_t tag, int eos);
int hakios_venus_frame(uint32_t ms, const struct hakios_venus_dst *dst, uint64_t *tag, uint32_t *flags, uint32_t *size);
int hakios_venus_enc_open(uint32_t width, uint32_t height, int hevc, uint64_t list, uint32_t words);
int hakios_venus_enc_set(uint64_t list, uint32_t words);
int hakios_venus_enc_frame(const struct hakios_venus_dst *src, uint64_t tag, uint32_t ms);
int hakios_venus_enc_take(uint32_t ms, uint64_t data, uint32_t room, uint32_t *len, uint64_t *tag, uint32_t *flags);
void HakiosVideoStart(void);
}

static IOLock * gVideoLock;
static void * gVideoOwner;              /* the user client whose session there is */
static MiniIOSurface * gLent[64];       /* zero copy: surfaces the core may write (held) */

/* (with gVideoLock held) the lent surface `sid' no longer held: NULL when there was none, else it (held by the caller) */
static MiniIOSurface *
lentTake(uint32_t sid)
{
	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] != NULL && gLent[i]->sid == sid) {
			MiniIOSurface * s = gLent[i];

			gLent[i] = NULL;
			return s;
		}
	}
	return NULL;
}

/* (with gVideoLock held) after the session ended: every surface still lent let go */
static void
lentDropAll(void)
{
	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] != NULL) {
			MiniIOSurfaceDrop(gLent[i]);
			gLent[i] = NULL;
		}
	}
}

class HakiosVideo : public IOService
{
	OSDeclareDefaultStructors(HakiosVideo);
public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosVideo, IOService);

bool
HakiosVideo::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosVideoUserClient");
	setName("HakiosVideo");
	registerService();
	return true;
}

void
HakiosVideoStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosVideo * video;

	gVideoLock = IOLockAlloc();
	video = OSTypeAlloc(HakiosVideo);
	if (video == NULL || provider == NULL || gVideoLock == NULL || !video->init() || !video->attach(provider)) {
		OSSafeReleaseNULL(video);
		IOLog("HakiosVideo: cannot create the service\n");
		return;
	}
	if (!video->start(provider)) {
		video->detach(provider);
		IOLog("HakiosVideo: the service did not start\n");
	}
	video->release();
}

class HakiosVideoUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosVideoUserClient);

	IOReturn frame(uint32_t sid, uint32_t ms, uint64_t * out);
	IOReturn lend(uint32_t sid);
	IOReturn take(uint32_t ms, uint64_t * out);
	IOReturn picture(uint32_t sid, uint64_t tag, uint32_t ms);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosVideoUserClient, IOUserClient);

static IOReturn
fromErrno(int error)
{
	switch (error) {
	case 0: return kIOReturnSuccess;
	case EBUSY: return kIOReturnBusy;
	case EAGAIN: return kIOReturnNotReady;
	case ENOENT: return kIOReturnUnderrun;
	case EINVAL: return kIOReturnBadArgument;
	case E2BIG: return kIOReturnOverrun;
	case EFAULT: return kIOReturnVMError;
	case ENODEV: return kIOReturnNoDevice;
	case ENXIO: return kIOReturnNotOpen;
	case ENOSPC: return kIOReturnNoSpace;
	default: return kIOReturnIOError;
	}
}

IOReturn
HakiosVideoUserClient::clientClose(void)
{
	IOLockLock(gVideoLock);
	if (gVideoOwner == this) {
		hakios_venus_close();
		lentDropAll();
		gVideoOwner = NULL;
	}
	IOLockUnlock(gVideoLock);
	terminate();
	return kIOReturnSuccess;
}

/* a surface's two planes in the kernel: false when they are not there or not within it */
static bool
planesOf(MiniIOSurface * s, struct hakios_venus_dst * dst)
{
	const struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];
	uint64_t room = s->info.allocSize;

	if (s->client != NULL || s->kbase == NULL || s->info.planeCount < 2 ||
	    (uint64_t)y->offset + (uint64_t)y->bytesPerRow * y->height > room ||
	    (uint64_t)c->offset + (uint64_t)c->bytesPerRow * c->height > room) {
		return false;
	}
	dst->y = s->pixels() + y->offset;
	dst->c = s->pixels() + c->offset;
	dst->y_stride = y->bytesPerRow;
	dst->c_stride = c->bytesPerRow;
	dst->y_rows = y->height;
	dst->c_rows = c->height;
	return true;
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::picture(uint32_t sid, uint64_t tag, uint32_t ms)
{
	struct hakios_venus_dst src = { };
	MiniIOSurface * s;
	IOReturn ret;

	if (sid == 0) {
		return fromErrno(hakios_venus_enc_frame(NULL, tag, ms));
	}
	s = MiniIOSurfaceCopyForCaller(sid);
	if (s == NULL) {
		return kIOReturnNotFound;
	}
	ret = planesOf(s, &src) ? fromErrno(hakios_venus_enc_frame(&src, tag, ms)) : kIOReturnBadArgument;
	MiniIOSurfaceDrop(s);
	return ret;
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::frame(uint32_t sid, uint32_t ms, uint64_t * out)
{
	struct hakios_venus_dst dst = { };
	MiniIOSurface * s = NULL;
	uint64_t tag = 0;
	uint32_t flags = 0, size = 0;
	int error;

	if (sid != 0) {
		s = MiniIOSurfaceCopyForCaller(sid);
		if (s == NULL) {
			return kIOReturnNotFound;
		}
		if (!planesOf(s, &dst)) {
			MiniIOSurfaceDrop(s);
			return kIOReturnBadArgument;
		}
	}
	error = hakios_venus_frame(ms, sid != 0 ? &dst : NULL, &tag, &flags, &size);
	if (s != NULL) {
		if (error == 0) {
			s->shared()->seed++;    /* (somebody has written the pixels) */
		}
		MiniIOSurfaceDrop(s);
	}
	out[0] = tag;
	out[1] = flags;
	out[2] = size;
	return fromErrno(error);
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::lend(uint32_t sid)
{
	MiniIOSurface * s = MiniIOSurfaceCopyForCaller(sid);
	unsigned slot;
	int error;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	for (slot = 0; slot < 64 && gLent[slot] != NULL; slot++) {
	}
	const struct minisurf_plane * y = &s->planes[0], * c = &s->planes[1];
	uint64_t at = (uint64_t)s->info.offset + y->offset;

	for (unsigned i = 0; i < 64; i++) {
		if (gLent[i] == s) {    /* (lent already: the core has it) */
			MiniIOSurfaceDrop(s);
			return kIOReturnExclusiveAccess;
		}
	}
	if (slot == 64) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoSpace;
	}
	if (s->client != NULL || s->kbase == NULL || s->info.planeCount < 2 || y->bytesPerRow != c->bytesPerRow ||
	    c->offset <= y->offset || at >= s->info.allocSize) {
		IOLog("HakiosVideo: surface %u not lent: client %d, kbase %d, %u planes, rows %u/%u, offsets %u/%u, at %llu of %u\n",
		    sid, s->client != NULL, s->kbase != NULL, s->info.planeCount, y->bytesPerRow, c->bytesPerRow, y->offset,
		    c->offset, at, s->info.allocSize);
		MiniIOSurfaceDrop(s);
		return kIOReturnBadArgument;
	}
	error = hakios_venus_lend(sid, (uint64_t)(uintptr_t)(s->kpixels + at), s->info.allocSize - at, y->bytesPerRow,
	    (uint64_t)c->offset - y->offset);
	if (error != 0) {
		MiniIOSurfaceDrop(s);
		return fromErrno(error);
	}
	gLent[slot] = s;
	return kIOReturnSuccess;
}

/* (with gVideoLock held) */
IOReturn
HakiosVideoUserClient::take(uint32_t ms, uint64_t * out)
{
	uint64_t tag = 0;
	uint32_t sid = 0, flags = 0, size = 0;
	int filled = 0, error = hakios_venus_take(ms, &sid, &tag, &flags, &size, &filled);

	if (error == 0) {
		MiniIOSurface * s = lentTake(sid);

		if (s != NULL) {
			if (filled) {
				s->shared()->seed++;    /* (somebody has written the pixels) */
			}
			MiniIOSurfaceDrop(s);
		}
	}
	out[0] = tag;
	out[1] = flags;
	out[2] = size;
	out[3] = sid;
	out[4] = (uint64_t)filled;
	return fromErrno(error);
}

IOReturn
HakiosVideoUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static const uint32_t ins[10] = { 2, 4, 2, 0, 1, 1, 5, 3, 3, 2 }, outs[10] = { 0, 0, 3, 0, 0, 5, 0, 0, 3, 0 };
	IOReturn ret = kIOReturnSuccess;

	(void)dispatch, (void)target, (void)reference;
	if (selector > 9 || (args->scalarInputCount != ins[selector] && !(selector == 0 && args->scalarInputCount == 3)) ||
	    args->scalarOutputCount < outs[selector]) {
		return kIOReturnBadArgument;
	}
	args->scalarOutputCount = outs[selector];
	IOLockLock(gVideoLock);
	if (selector == 0) {
		if (gVideoOwner != NULL) {
			ret = kIOReturnBusy;
		} else if ((ret = fromErrno(hakios_venus_open((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1],
		    args->scalarInputCount == 3 && (args->scalarInput[2] & 1) != 0,
		    args->scalarInputCount == 3 && (args->scalarInput[2] & 2) != 0))) ==
		    kIOReturnSuccess) {
			gVideoOwner = this;
		}
	} else if (selector == 6) {
		if (gVideoOwner != NULL) {
			ret = kIOReturnBusy;
		} else if ((ret = fromErrno(hakios_venus_enc_open((uint32_t)args->scalarInput[0], (uint32_t)args->scalarInput[1],
		    args->scalarInput[2] != 0, args->scalarInput[3], (uint32_t)args->scalarInput[4]))) == kIOReturnSuccess) {
			gVideoOwner = this;
		}
	} else if (gVideoOwner != this) {
		ret = kIOReturnNotOpen;
	} else if (selector == 1) {
		ret = fromErrno(hakios_venus_decode(args->scalarInput[0], (uint32_t)args->scalarInput[1], args->scalarInput[2],
		    args->scalarInput[3] != 0));
	} else if (selector == 2) {
		ret = frame((uint32_t)args->scalarInput[0], (uint32_t)(args->scalarInput[1] < 1000 ? args->scalarInput[1] : 1000), args->scalarOutput);
	} else if (selector == 4) {
		ret = lend((uint32_t)args->scalarInput[0]);
	} else if (selector == 5) {
		ret = take((uint32_t)(args->scalarInput[0] < 1000 ? args->scalarInput[0] : 1000), args->scalarOutput);
	} else if (selector == 7) {
		ret = picture((uint32_t)args->scalarInput[0], args->scalarInput[1],
		    (uint32_t)(args->scalarInput[2] < 1000 ? args->scalarInput[2] : 1000));
	} else if (selector == 8) {
		uint32_t len = 0, flags = 0;
		uint64_t tag = 0;

		ret = fromErrno(hakios_venus_enc_take((uint32_t)(args->scalarInput[0] < 1000 ? args->scalarInput[0] : 1000),
		    args->scalarInput[1], (uint32_t)args->scalarInput[2], &len, &tag, &flags));
		args->scalarOutput[0] = tag;
		args->scalarOutput[1] = flags;
		args->scalarOutput[2] = len;
	} else if (selector == 9) {
		ret = fromErrno(hakios_venus_enc_set(args->scalarInput[0], (uint32_t)args->scalarInput[1]));
	} else {
		hakios_venus_close();
		lentDropAll();
		gVideoOwner = NULL;
	}
	IOLockUnlock(gVideoLock);
	return ret;
}
