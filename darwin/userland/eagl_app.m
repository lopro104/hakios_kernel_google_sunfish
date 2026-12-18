/*
 * libhakios-eagl.dylib: an application's OpenGL ES, drawn by Mesa (OSMesa, freedreno on the Adreno 618), behind
 * Darwin's own OpenGLES.framework -- inserted into the applications that ask for it (kern.exec_inject).
 *
 * Darwin's gl* functions (27.3, all 457 of them) do one thing: P = the calling thread's TSD slot 30, return if NULL,
 * then call *(P + 0x20 + slot)(*(P + 0x20), arguments...) (braaz: signed IA, zero modifier). +[EAGLContext
 * setCurrentContext:] puts the context's ivar at +8 into slot 30 (pthread_setspecific(30, P)), and keeps
 * P->object retained unless bit 0 of the byte at P + 0x18 is set. So an EAGLContext made here carries a P of ours:
 * its table (mkeagl.py, from src/eagl_slots.txt -- the same offsets as 16.5's) passes each call on to Mesa's function
 * of that name. Darwin's setCurrentContext: is kept; ours also makes the Mesa context current on the thread.
 *
 * The screen: -renderbufferStorage:fromDrawable: makes the application's renderbuffer of an IOSurface of the layer's
 * size (BGRA), through our Mesa's glEGLImageTargetRenderbufferStorageOES with the surface's ID (the freedreno-darwin
 * patch): the GPU draws in the memory the compositor shows. -presentRenderbuffer: waits for the GPU (glFinish), gives
 * that surface to a sublayer of the CAEAGLLayer (turned over: GL's rows go up) and the renderbuffer the other of two.
 * Where Mesa cannot (or EAGL_COPY is set) a plain renderbuffer is read back into the surfaces at each present.
 * 2.5 ms a 2340x1080 frame drawn in place, 12-16 ms copied (12-18). Geometry Dash's menu draws (12-18).
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <IOSurface/IOSurfaceRef.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <GL/gl.h>
#include <GL/glext.h>
typedef int GLclampx;              /* OpenGL ES 1 (gl.xml), not in the desktop headers */
#ifndef GL_RGBA8_OES
#define GL_RGBA8_OES 0x8058
#endif

typedef struct osmesa_context *OSMesaContext;
extern void *OSMesaGetProcAddress(const char *name);
extern OSMesaContext OSMesaCreateContextAttribs(const int *attribList, OSMesaContext sharelist);
extern GLboolean OSMesaMakeCurrent(OSMesaContext ctx, void *buffer, GLenum type, GLsizei width, GLsizei height);
extern void OSMesaDestroyContext(OSMesaContext ctx);
#define OSMESA_FORMAT                0x22
#define OSMESA_RGBA                  GL_RGBA
#define OSMESA_PROFILE               0x33
#define OSMESA_ES_PROFILE            0x38
#define OSMESA_CONTEXT_MAJOR_VERSION 0x36
#define OSMESA_CONTEXT_MINOR_VERSION 0x37

static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void
say(const char *format, ...)
{
	va_list ap;

	char line[512];
	int n = snprintf(line, sizeof(line), "hakios-eagl[%s %d]: ", getprogname(), getpid());
	static int console = -2;

	va_start(ap, format);
	vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	fputs(line, stderr);
	if (console == -2) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY);  /* (an application's stderr goes nowhere: the USB log) */
	}
	if (console >= 0 && !isatty(2)) {
		write(console, line, strlen(line));
	}
}

/* what mkeagl.py's table asks of the file that includes it (no tracing here) */
static int eagl_tracing;
static void eagl_trace(const char *format, ...) { (void)format; }
static void eagl_trace_floats(const GLfloat *v, int n) { (void)v; (void)n; }
static long eagl_missing(void *context, unsigned offset);
#define EAGL_ENTER(context, offset) ((void)0)
#define EAGL_LEAVE(context, offset) ((void)0)
#define EAGL_GEN_DECLARATIONS
#include "eagl_gen.h"
#undef EAGL_GEN_DECLARATIONS
#define EAGL_GEN_TABLE
#include "eagl_gen.h"
#undef EAGL_GEN_TABLE

/* P, where Darwin's OpenGLES looks for it */
struct eagl_private {
	void *object;                           /* +0x00: the EAGLContext (not retained by us) */
	void *sharegroup;                       /* +0x08: -[EAGLContext sharegroup] reads it */
	void *unused10;                         /* +0x10 */
	uint8_t flags[8];                       /* +0x18: bit 0: setCurrentContext: does not retain P->object */
	void *table[EAGL_TABLE_SIZE / 8];       /* +0x20: table[0] is every entry's first argument */
	/* ours */
	OSMesaContext mesa;
	NSUInteger api;
	uint32_t dummy;                         /* the 1x1 buffer OSMesa is made current with (drawing goes to FBOs) */
	GLuint renderbuffer, readFramebuffer;
	GLuint flipRenderbuffer, flipFramebuffer; /* the frame upright, read from there (0: the CPU turns it) */
	BOOL cpuOnly;                           /* Mesa would not read BGRA rows into the surface */
	BOOL direct;                            /* the renderbuffer IS surfaces[next] (no copy at all) */
	GLsizei width, height;
	CALayer *layer, *shown;                 /* the drawable, and our sublayer of it */
	IOSurfaceRef surfaces[2];
	unsigned next;
	uint8_t *readback;
	CFTypeRef debugLabel;                   /* -setDebugLabel:'s, retained */
};
_Static_assert(__builtin_offsetof(struct eagl_private, table) == 0x20, "the table is at P + 0x20");

static long
eagl_missing(void *context, unsigned offset)
{
	static uint8_t said[EAGL_TABLE_SIZE / 8];

	(void)context;
	if (offset / 8 < sizeof(said) && !said[offset / 8]) {
		said[offset / 8] = 1;
		say("%s (table %#x) is not there: 0\n", eagl_slot_name(offset), offset);
	}
	return 0;
}

/* the EAGLContext's ivar at +8 (P) */
static struct eagl_private **
private_of(id context)
{
	return (struct eagl_private **)((uint8_t *)(__bridge void *)context + 8);
}

/* the sharegroup: one Mesa context its contexts share with */
@interface HakiosEAGLSharegroup : NSObject
@property (nonatomic) OSMesaContext first;
@end
@implementation HakiosEAGLSharegroup
@end

/* an init: self consumed, the result returned retained (what -[EAGLContext alloc] initWithAPI: callers count on under ARC) */
static id __attribute__((ns_returns_retained))
eagl_init(__attribute__((ns_consumed)) id self, SEL _cmd, NSUInteger api, id sharegroup)
{
	(void)_cmd;
	if (api != 2 && api != 3) {
		say("an OpenGL ES %lu context asked for: only 2 and 3\n", (unsigned long)api);
		return nil;
	}
	struct eagl_private *p = calloc(1, sizeof(*p));
	HakiosEAGLSharegroup *group = [sharegroup isKindOfClass:[HakiosEAGLSharegroup class]] ? sharegroup : nil;
	const int attributes[] = { OSMESA_FORMAT, OSMESA_RGBA, OSMESA_PROFILE, OSMESA_ES_PROFILE, OSMESA_CONTEXT_MAJOR_VERSION,
				   api == 3 ? 3 : 2, OSMESA_CONTEXT_MINOR_VERSION, 0, 0 };

	if (p == NULL) {
		return nil;
	}
	p->mesa = OSMesaCreateContextAttribs(attributes, group != nil ? group.first : NULL);
	if (p->mesa == NULL) {
		say("Mesa made no OpenGL ES %lu context\n", (unsigned long)api);
		free(p);
		return nil;
	}
	if (group == nil) {
		group = [HakiosEAGLSharegroup new];
		group.first = p->mesa;
	}
	p->sharegroup = (__bridge_retained void *)group;
	p->object = (__bridge void *)self;
	p->api = api;
	p->table[0] = p;
	eagl_fill_table(p->table);
	*private_of(self) = p;
	return self;
}

static id __attribute__((ns_returns_retained)) my_initWithAPI(__attribute__((ns_consumed)) id self, SEL _cmd, NSUInteger api) { return eagl_init(self, _cmd, api, nil); }
static id __attribute__((ns_returns_retained)) my_initWithAPI_sharegroup(__attribute__((ns_consumed)) id self, SEL _cmd, NSUInteger api, id group) { return eagl_init(self, _cmd, api, group); }
static id __attribute__((ns_returns_retained)) my_init(__attribute__((ns_consumed)) id self, SEL _cmd) { return eagl_init(self, _cmd, 2, nil); }
static id __attribute__((ns_returns_retained)) my_initWithAPI_properties(__attribute__((ns_consumed)) id self, SEL _cmd, NSUInteger api, id properties) { (void)properties; return eagl_init(self, _cmd, api, nil); }
static id __attribute__((ns_returns_retained)) my_initWithAPI_sharedWithCompute(__attribute__((ns_consumed)) id self, SEL _cmd, NSUInteger api, BOOL compute) { (void)compute; return eagl_init(self, _cmd, api, nil); }
static id my_debugLabel(__unsafe_unretained id self, SEL _cmd) { (void)_cmd; return (__bridge id)(*private_of(self))->debugLabel; }
static void
my_setDebugLabel(__unsafe_unretained id self, SEL _cmd, id label)
{
	struct eagl_private *p = *private_of(self);
	CFTypeRef old = p->debugLabel;

	(void)_cmd;
	p->debugLabel = label != nil ? CFBridgingRetain([label copy]) : NULL;
	if (old != NULL) {
		CFRelease(old);
	}
}

/*
 * Darwin's methods that read its own context (our P is not one) and that Mesa does not do here yet: answered NO / nil,
 * said once per method -- -texImageIOSurface:... (CVOpenGLESTextureCache: video into a texture), -getParameter:to: and
 * -setParameter:to:, -attachImage:toCoreSurface:invertedRender:, -setBlockFence:onQueue:, -getMacroContextPrivate.
 */
static long
my_refused(__unsafe_unretained id self, SEL _cmd)
{
	static SEL said[16];
	static unsigned count;

	(void)self;
	for (unsigned i = 0; i < count; i++) {
		if (said[i] == _cmd) {
			return 0;
		}
	}
	if (count < sizeof(said) / sizeof(said[0])) {
		said[count++] = _cmd;
	}
	say("-%s is not done on Mesa: answered NO\n", sel_getName(_cmd));
	return 0;
}

static NSUInteger my_API(__unsafe_unretained id self, SEL _cmd) { (void)_cmd; return (*private_of(self))->api; }
static void my_setMultiThreaded(__unsafe_unretained id self, SEL _cmd, BOOL on) { (void)self; (void)_cmd; (void)on; }
static BOOL my_isMultiThreaded(__unsafe_unretained id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }

/*
 * +setCurrentContext: as Darwin's does it -- P into the thread's slot 30, the new context retained and the old one let
 * go -- but without its second key (eagl_pkey): that one is made by Darwin's own -initWithAPI: (eagl_init_once), and
 * its destructor would take our P for Darwin's at the thread's end. +currentContext reads slot 30 alone.
 */
static BOOL
my_setCurrentContext(__unsafe_unretained id self, SEL _cmd, id context)
{
	struct eagl_private *old = pthread_getspecific(30), *p = context != nil ? *private_of(context) : NULL;

	(void)self;
	(void)_cmd;
	if (old == p) {
		return YES;
	}
	if (pthread_setspecific(30, p) != 0) {
		say("the thread's slot 30 was not written\n");
		return NO;
	}
	if (p != NULL) {
		CFRetain((__bridge CFTypeRef)context);
		if (!OSMesaMakeCurrent(p->mesa, &p->dummy, GL_UNSIGNED_BYTE, 1, 1)) {
			say("Mesa did not make the context current\n");
		}
	} else {
		OSMesaMakeCurrent(NULL, NULL, 0, 0, 0);
	}
	if (old != NULL && old->object != NULL) {
		CFRelease(old->object);
	}
	return YES;
}

static void
release_surfaces(struct eagl_private *p)
{
	for (int i = 0; i < 2; i++) {
		if (p->surfaces[i] != NULL) {
			CFRelease(p->surfaces[i]);
			p->surfaces[i] = NULL;
		}
	}
	free(p->readback);
	p->readback = NULL;
	if (p->flipRenderbuffer != 0) {
		glDeleteRenderbuffers(1, &p->flipRenderbuffer);
		p->flipRenderbuffer = 0;
	}
}

static IOSurfaceRef
new_surface(GLsizei width, GLsizei height)
{
	NSDictionary *properties = @{ (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
				      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };

	return IOSurfaceCreate((__bridge CFDictionaryRef)properties);
}

/*
 * The renderbuffer bound to `target` made of an IOSurface's own memory: our Mesa takes an IOSurface's ID where EGL
 * would give an image (components/metal/tools/mesa/freedreno-darwin.patch). What the GPU draws is then what the
 * layer shows, with nothing copied; GL's rows go up, so the sublayer shows it turned over (in the compositor, free).
 */
static BOOL
surface_storage(GLenum target, IOSurfaceRef surface)
{
	static void (*storage)(GLenum, void *);
	static BOOL asked;

	if (!asked) {
		asked = YES;
		storage = (void (*)(GLenum, void *))OSMesaGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
	}
	if (storage == NULL || surface == NULL) {
		return NO;
	}
	while (glGetError() != GL_NO_ERROR) {
	}
	storage(target, (void *)(uintptr_t)IOSurfaceGetID(surface));
	return glGetError() == GL_NO_ERROR;
}

static BOOL
my_renderbufferStorage(__unsafe_unretained id self, SEL _cmd, NSUInteger target, id drawable)
{
	struct eagl_private *p = *private_of(self);
	GLint bound = 0;

	(void)_cmd;
	release_surfaces(p);
	[p->shown removeFromSuperlayer];
	p->shown = nil;
	p->layer = nil;
	if (drawable == nil || ![drawable isKindOfClass:[CALayer class]]) {
		return drawable == nil;
	}
	CALayer *layer = drawable;
	CGFloat scale = layer.contentsScale > 0 ? layer.contentsScale : 1;

	p->width = (GLsizei)(layer.bounds.size.width * scale);
	p->height = (GLsizei)(layer.bounds.size.height * scale);
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &bound);
	p->direct = NO;
	if (getenv("EAGL_COPY") == NULL) {
		p->surfaces[0] = new_surface(p->width, p->height);
		p->surfaces[1] = new_surface(p->width, p->height);
		p->next = 0;
		p->direct = p->surfaces[1] != NULL && surface_storage((GLenum)target, p->surfaces[0]);
		if (!p->direct) {
			release_surfaces(p);
		}
	}
	if (!p->direct) {
		while (glGetError() != GL_NO_ERROR) {
		}
		glRenderbufferStorage((GLenum)target, GL_RGBA8_OES, p->width, p->height);
		if (glGetError() != GL_NO_ERROR) {
			say("no %dx%d renderbuffer for the layer\n", p->width, p->height);
			return NO;
		}
	}
	p->renderbuffer = (GLuint)bound;
	p->layer = layer;
	p->shown = [CALayer layer];
	p->shown.frame = layer.bounds;
	p->shown.contentsScale = scale;
	if (p->direct) {
		p->shown.affineTransform = CGAffineTransformMakeScale(1, -1);
	}
	[layer addSublayer:p->shown];
	say("a %dx%d renderbuffer (%u) for the layer, %s\n", p->width, p->height, p->renderbuffer,
	    p->direct ? "drawn in the surface itself" : "copied out at each present");
	return YES;
}

static BOOL present(__unsafe_unretained id self);

/*
 * A frame-rate summary, for measuring: only where the file FPS_FLAG exists when the library loads (looked at once),
 * then one line every two seconds -- presents per second, and the share of the time inside -presentRenderbuffer:
 * (mostly glFinish: waiting for the GPU). Nothing per frame.
 */
#define FPS_FLAG "/private/var/hakios/eagl/fps"
static bool gFps;

static BOOL
my_presentRenderbuffer(__unsafe_unretained id self, SEL _cmd, NSUInteger target)
{
	(void)_cmd;
	(void)target;
	if (!gFps) {
		return present(self);
	}
	static uint64_t since, inside;
	static unsigned frames;
	static mach_timebase_info_data_t tb;
	const uint64_t t0 = mach_absolute_time();
	const BOOL shown = present(self);
	const uint64_t t1 = mach_absolute_time();

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
		since = t0;
	}
	frames++;
	inside += t1 - t0;
	const double span = (double)(t1 - since) * tb.numer / tb.denom / 1e9;
	if (span >= 2.0) {
		say("%.1f frames a second, %.1f ms a present (%.0f%% of the time in present)\n", frames / span,
		    (double)inside * tb.numer / tb.denom / 1e6 / frames, 100.0 * (double)inside / (double)(t1 - since));
		since = t1;
		inside = 0;
		frames = 0;
	}
	return shown;
}

static BOOL
present(__unsafe_unretained id self)
{
	struct eagl_private *p = *private_of(self);
	if (p->layer == nil || p->width <= 0 || p->height <= 0) {
		return NO;
	}
	if (p->direct) {
		/* the frame is in surfaces[next] once the GPU is done; the next one goes into the other surface */
		GLint renderbufferBinding = 0;
		IOSurfaceRef drawn = p->surfaces[p->next];

		glFinish();
		[CATransaction begin];
		[CATransaction setDisableActions:YES];
		p->shown.contents = (__bridge id)drawn;
		[CATransaction commit];
		p->next ^= 1;
		glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbufferBinding);
		glBindRenderbuffer(GL_RENDERBUFFER, p->renderbuffer);
		if (!surface_storage(GL_RENDERBUFFER, p->surfaces[p->next])) {
			say("the renderbuffer did not take the next surface: the frames stay in one\n");
			p->next ^= 1;
			surface_storage(GL_RENDERBUFFER, p->surfaces[p->next]);
		}
		glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)renderbufferBinding);
		return YES;
	}
	if (p->surfaces[0] == NULL) {
		NSDictionary *properties = @{ (id)kIOSurfaceWidth: @(p->width), (id)kIOSurfaceHeight: @(p->height),
					      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') };

		for (int i = 0; i < 2; i++) {
			p->surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
		}
		if (p->surfaces[0] == NULL || p->surfaces[1] == NULL) {
			release_surfaces(p);
			return NO;
		}
	}
	if (p->readFramebuffer == 0) {
		glGenFramebuffers(1, &p->readFramebuffer);
		glGenFramebuffers(1, &p->flipFramebuffer);
	}

	/* the application's state this touches, put back at the end */
	GLint readBinding = 0, drawBinding = 0, renderbufferBinding = 0, rowLength = 0, alignment = 4;
	GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readBinding);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawBinding);
	glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbufferBinding);
	glGetIntegerv(GL_PACK_ROW_LENGTH, &rowLength);
	glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);

	glBindFramebuffer(GL_READ_FRAMEBUFFER, p->readFramebuffer);
	glFramebufferRenderbuffer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, p->renderbuffer);
	IOSurfaceRef surface = p->surfaces[p->next];
	IOSurfaceLock(surface, 0, NULL);
	uint8_t *to = IOSurfaceGetBaseAddress(surface);
	size_t row = IOSurfaceGetBytesPerRow(surface);
	BOOL done = NO;

	if (!p->cpuOnly) {
		/* GL's rows go up, the surface's down: one blit turns the frame over, and Mesa reads it out blue first,
		   straight into the surface (no copy, no loop on the CPU) */
		if (p->flipRenderbuffer == 0) {
			glGenRenderbuffers(1, &p->flipRenderbuffer);
			glBindRenderbuffer(GL_RENDERBUFFER, p->flipRenderbuffer);
			glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, p->width, p->height);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, p->flipFramebuffer);
			glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, p->flipRenderbuffer);
		}
		while (glGetError() != GL_NO_ERROR) {
			/* (errors the application has not read yet would be taken for ours: they are lost either way) */
		}
		glDisable(GL_SCISSOR_TEST);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, p->flipFramebuffer);
		glBlitFramebuffer(0, 0, p->width, p->height, 0, p->height, p->width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		glBindFramebuffer(GL_READ_FRAMEBUFFER, p->flipFramebuffer);
		glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)(row / 4));
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glReadPixels(0, 0, p->width, p->height, GL_BGRA, GL_UNSIGNED_BYTE, to);
		GLenum error = glGetError();
		if (error == GL_NO_ERROR) {
			done = YES;
		} else {
			say("the GPU did not turn the frame over (0x%x): the CPU does it from now on\n", error);
			p->cpuOnly = YES;
			glBindFramebuffer(GL_READ_FRAMEBUFFER, p->readFramebuffer);
		}
		glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	}
	if (!done) {
		if (p->readback == NULL && (p->readback = malloc((size_t)p->width * p->height * 4)) == NULL) {
			IOSurfaceUnlock(surface, 0, NULL);
			return NO;
		}
		glPixelStorei(GL_PACK_ALIGNMENT, 4);
		glReadPixels(0, 0, p->width, p->height, GL_RGBA, GL_UNSIGNED_BYTE, p->readback);
		for (GLsizei y = 0; y < p->height; y++) {
			const uint8_t *s = p->readback + (size_t)(p->height - 1 - y) * p->width * 4;
			uint8_t *d = to + (size_t)y * row;
			for (GLsizei x = 0; x < p->width; x++, s += 4, d += 4) {
				d[0] = s[2];
				d[1] = s[1];
				d[2] = s[0];
				d[3] = s[3];
			}
		}
	}
	IOSurfaceUnlock(surface, 0, NULL);

	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)readBinding);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)drawBinding);
	glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)renderbufferBinding);
	glPixelStorei(GL_PACK_ROW_LENGTH, rowLength);
	glPixelStorei(GL_PACK_ALIGNMENT, alignment);
	if (scissor) {
		glEnable(GL_SCISSOR_TEST);
	}
	p->next ^= 1;
	[CATransaction begin];
	[CATransaction setDisableActions:YES];
	p->shown.contents = (__bridge id)surface;
	[CATransaction commit];
	return YES;
}

static BOOL my_presentRenderbuffer_atTime(__unsafe_unretained id self, SEL _cmd, NSUInteger target, double t) { (void)t; return my_presentRenderbuffer(self, _cmd, target); }
static BOOL my_presentRenderbuffer_afterMinimumDuration(__unsafe_unretained id self, SEL _cmd, NSUInteger target, double d) { (void)d; return my_presentRenderbuffer(self, _cmd, target); }

static void
my_dealloc(__unsafe_unretained id self, SEL _cmd)
{
	struct eagl_private *p = *private_of(self);

	if (p != NULL) {
		release_surfaces(p);
		[p->shown removeFromSuperlayer];
		p->shown = nil;
		p->layer = nil;
		OSMesaDestroyContext(p->mesa);
		CFRelease(p->sharegroup);
		if (p->debugLabel != NULL) {
			CFRelease(p->debugLabel);
		}
		free(p);
		*private_of(self) = NULL;
	}
	struct objc_super up = { self, class_getSuperclass(object_getClass(self)) };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&up, _cmd);
}

static void
replace(Class class, const char *name, IMP with, IMP *old)
{
	SEL selector = sel_registerName(name);
	Method method = class_getInstanceMethod(class, selector);

	if (method == NULL) {
		say("EAGLContext has no %s\n", name);
		return;
	}
	IMP was = method_setImplementation(method, with);
	if (old != NULL) {
		*old = was;
	}
}

__attribute__((constructor))
static void
eagl_start(void)
{
	Class context = objc_getClass("EAGLContext");

	if (context == Nil) {
		return;                         /* a program without OpenGLES */
	}
	gFps = access(FPS_FLAG, F_OK) == 0;
	if (gFps) {
		say("frame-rate summary on (%s)\n", FPS_FLAG);
	}
	replace(context, "initWithAPI:", (IMP)my_initWithAPI, NULL);
	replace(context, "initWithAPI:sharegroup:", (IMP)my_initWithAPI_sharegroup, NULL);
	replace(context, "API", (IMP)my_API, NULL);
	replace(context, "setMultiThreaded:", (IMP)my_setMultiThreaded, NULL);
	replace(context, "isMultiThreaded", (IMP)my_isMultiThreaded, NULL);
	replace(context, "renderbufferStorage:fromDrawable:", (IMP)my_renderbufferStorage, NULL);
	replace(context, "presentRenderbuffer:", (IMP)my_presentRenderbuffer, NULL);
	replace(context, "presentRenderbuffer:atTime:", (IMP)my_presentRenderbuffer_atTime, NULL);
	replace(context, "presentRenderbuffer:afterMinimumDuration:", (IMP)my_presentRenderbuffer_afterMinimumDuration, NULL);
	replace(context, "init", (IMP)my_init, NULL);
	replace(context, "initWithAPI:properties:", (IMP)my_initWithAPI_properties, NULL);
	replace(context, "initWithAPI:sharedWithCompute:", (IMP)my_initWithAPI_sharedWithCompute, NULL);
	replace(context, "debugLabel", (IMP)my_debugLabel, NULL);
	replace(context, "setDebugLabel:", (IMP)my_setDebugLabel, NULL);
	static const char *const refused[] = {
		"texImageIOSurface:target:internalFormat:width:height:format:type:plane:",
		"texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:",
		"getParameter:to:", "setParameter:to:", "attachImage:toCoreSurface:invertedRender:", "setBlockFence:onQueue:",
		"getMacroContextPrivate", "GetMacroContextPrivate",
	};
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		replace(context, refused[i], (IMP)my_refused, NULL);
	}
	replace(context, "dealloc", (IMP)my_dealloc, NULL);
	replace(object_getClass(context), "setCurrentContext:", (IMP)my_setCurrentContext, NULL);
	say("OpenGL ES through Mesa\n");
}
