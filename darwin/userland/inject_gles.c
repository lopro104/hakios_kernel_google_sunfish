/*
 * libhakios-gles.dylib: OpenGL ES for every installed application (kern.exec_inject's @installed, etc/inject.conf).
 *
 * Apple's OpenGL ES cannot draw here: AppleMetalGLRenderer hands Metal its shaders as Apple's own GL IR, which no
 * Metal compiler of ours reads (NOTES: GLIR is a dead end). Mesa can (darwin/userland/eagl_app.m, eagl26.sh), but it is
 * 15 MB and too big for the boot image, so it lives on the data volume (/private/var/hakios/eagl, put there by the
 * device's install step), and loading it into every application would slow every launch for the many that never draw
 * with OpenGL ES. This small library, in the image, waits instead: when the program has OpenGLES (EAGLContext), EAGLContext's inits are pointed here, and the first context made loads the real
 * library, whose constructor puts Mesa's methods in their place; the init is then sent again and reaches Mesa.
 *
 * Where the real library is missing (a wiped data volume) or the program is named in /private/var/hakios/eagl/off (one
 * name a line: Apple's OpenGL ES for it), Apple's inits are put back and the program goes on as without this library.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define REAL_LIBRARY    "/private/var/hakios/eagl/libhakios-eagl.dylib"
#define OPT_OUT         "/private/var/hakios/eagl/off"

static const char *const inits[] = {
	"init", "initWithAPI:", "initWithAPI:sharegroup:", "initWithAPI:properties:", "initWithAPI:sharedWithCompute:",
};
static IMP apple[sizeof(inits) / sizeof(inits[0])];
static Class context_class;

static void
say(const char *line)
{
	char text[256];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	snprintf(text, sizeof(text), "hakios-gles[%s %d]: %s\n", getprogname(), getpid(), line);
	if (fd >= 0) {
		write(fd, text, strlen(text));
		close(fd);
	}
}

/* whether the program is named in OPT_OUT */
static bool
opted_out(void)
{
	FILE *f = fopen(OPT_OUT, "r");
	char line[256];
	bool out = false;

	if (f == NULL) {
		return false;
	}
	while (!out && fgets(line, sizeof(line), f) != NULL) {
		line[strcspn(line, "\r\n")] = 0;
		out = strcmp(line, getprogname()) == 0;
	}
	fclose(f);
	return out;
}

static void
load_real(void *unused)
{
	(void)unused;
	if (opted_out()) {
		say("named in " OPT_OUT ": Apple's OpenGL ES");
	} else if (dlopen(REAL_LIBRARY, RTLD_NOW) != NULL) {
		say("OpenGL ES on Mesa (" REAL_LIBRARY ")");
		return;                         /* (its constructor has replaced the inits) */
	} else {
		say("no " REAL_LIBRARY " (ios27/install-eagl.sh puts it there): Apple's OpenGL ES");
	}
	for (size_t i = 0; i < sizeof(inits) / sizeof(inits[0]); i++) {
		if (apple[i] != NULL) {
			method_setImplementation(class_getInstanceMethod(context_class, sel_registerName(inits[i])), apple[i]);
		}
	}
}

/*
 * Every init comes here first. Their arguments are all in integer registers (an NSUInteger, an object, a BOOL), so one
 * function passes any of them on, and the init's ownership (self consumed, the result returned retained) passes
 * through untouched: this is C, not ARC.
 */
static id
first_init(id self, SEL cmd, uintptr_t a, uintptr_t b)
{
	static dispatch_once_t once;

	dispatch_once_f(&once, NULL, load_real);
	return ((id (*)(id, SEL, uintptr_t, uintptr_t))objc_msgSend)(self, cmd, a, b);
}

__attribute__((constructor))
static void
gles_start(void)
{
	/*
	 * Every image the program starts with is known to the Objective-C runtime before any initializer runs, so
	 * EAGLContext is there now when the program links OpenGLES (GLKit, game engines): the usual case. A program that
	 * loads OpenGLES later is not served. (objc_addLoadImageFunc's callback cannot do this: it runs with the runtime's
	 * lock held, and the lookup takes it again -- os_unfair_lock_recursive_abort, the program killed, 12-18.)
	 */
	Class c = objc_getClass("EAGLContext");

	if (c == Nil) {
		return;
	}
	context_class = c;
	for (size_t i = 0; i < sizeof(inits) / sizeof(inits[0]); i++) {
		Method m = class_getInstanceMethod(c, sel_registerName(inits[i]));

		if (m != NULL) {
			apple[i] = method_setImplementation(m, (IMP)first_init);
		}
	}
}
