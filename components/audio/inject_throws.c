/*
 * A diagnostic, in an image built with THROWS=1 only: where a program throws std::bad_variant_access. The audio server's
 * VirtualAudio catches it and says no more than "Standard Library exception thrown during ProcessRoute" (iOS 27.3: the
 * route of Camera's microphone, 2026-12-17). The callers are said as image+offset, the first 8 times.
 */
#include <dlfcn.h>
#include <execinfo.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern void __cxa_throw(void *, void *, void (*)(void *)) __attribute__((noreturn));

__attribute__((noreturn)) static void
hakios_throw(void *object, void *type, void (*destroy)(void *))
{
	static int told;
	/* (std::type_info: its vtable, then its name, whose top bit says that the name is not unique) */
	const char *name = (const char *)(((uintptr_t *)type)[1] & ~(1ULL << 63));

	if (name != NULL && strstr(name, "bad_variant_access") != NULL && __atomic_fetch_add(&told, 1, __ATOMIC_RELAXED) < 8) {
		void *frames[24];
		int n = backtrace(frames, 24);

		for (int i = 1; i < n; i++) {
			Dl_info at;
			char line[200];
			const char *base = "?";
			uintptr_t pc = (uintptr_t)__builtin_ptrauth_strip(frames[i], 0), start = 0;

			if (dladdr((void *)pc, &at) != 0 && at.dli_fname != NULL) {
				base = strrchr(at.dli_fname, '/') != NULL ? strrchr(at.dli_fname, '/') + 1 : at.dli_fname;
				start = (uintptr_t)at.dli_fbase;
			}
			int len = snprintf(line, sizeof(line), "hakios: throw: %s %d: %s+%#lx\n", name, i, base, (unsigned long)(pc - start));
			write(2, line, (size_t)len);
		}
	}
	__cxa_throw(object, type, destroy);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *ours, *theirs; } interpose[] = {
	{ (const void *)hakios_throw, (const void *)__cxa_throw },
};
