/*
 * Move the status bar's leading region -- the clock -- past a hole-punch camera at the top left, by the points the
 * board's file gives (screen { } statusbar-leading-shift right, statusbar-leading-drop down; nothing is done on a
 * board that gives neither). Darwin 27's live status bar uses STUIStatusBarVisualProvider, not UIKit's retained
 * _UIStatusBarVisualProvider classes. Both use leadingCenteringOffset.
 *
 * The layout moves, not the drawing: moving the clock's view or its region (a transform, the region's offset)
 * leaves it outside what the status bar laid out, and the status bar hides it. FixedSplit places the trailing
 * region from the leading one (trailingCenteringEdgeInset = leadingCenteringEdgeInset + trailingCenteringOffset), so
 * the leading metric is left unshifted inside that call -- the battery stays -- and the drop goes into the leading side's edge insets
 * only (_edgeInsetsFromCenteringEdgeInset:trailing: with NO). Keep native layout and apply each once across
 * superclass calls.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "user_boards.h"      /* generated from arch/arm64/boot/dts/NAME/board.dts by tools/boards.py gen */

static const char *const providers[] = {
	"_UIStatusBarVisualProvider_Split", "_UIStatusBarVisualProvider_Split828", "_UIStatusBarVisualProvider_Split1080",
	"_UIStatusBarVisualProvider_Split1080_Wide", "_UIStatusBarVisualProvider_Split1125",
	"_UIStatusBarVisualProvider_Split1170", "_UIStatusBarVisualProvider_Split1170_Wide",
	"_UIStatusBarVisualProvider_Split1242", "_UIStatusBarVisualProvider_Split1284",
	"_UIStatusBarVisualProvider_Split1284_Wide", "_UIStatusBarVisualProvider_FixedSplit",
	"_UIStatusBarVisualProvider_CustomSplit",
	"STUIStatusBarVisualProvider_FixedSplit", "STUIStatusBarVisualProvider_Split1125",
	"STUIStatusBarVisualProvider_Split1080", "STUIStatusBarVisualProvider_Split1080_Wide",
	"STUIStatusBarVisualProvider_Split1170_Wide", "STUIStatusBarVisualProvider_Split828",
	"STUIStatusBarVisualProvider_Split1284_Wide",
};

static __thread int depth;      /* > 0 inside a hooked metric: a call to the superclass's is not shifted again */

/* The points this board's status bar is shifted by: its row of the generated table, by the name the
 * loader put in /chosen/darwin-board. 0 for a board that is not there or asks for none. */
static double drop_y;

static double
leading_shift(void)
{
	double points = 0;
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");

	if (chosen) {
		CFTypeRef board = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-board"), kCFAllocatorDefault, 0);
		if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
			CFIndex n = CFDataGetLength((CFDataRef)board);
			const UInt8 *p = CFDataGetBytePtr((CFDataRef)board);

			if (n > 0 && p[n - 1] == 0) n--;        /* (the property is a string with its end) */
			for (size_t i = 0; i < sizeof(hakios_user_boards) / sizeof(hakios_user_boards[0]); i++) {
				const char *name = hakios_user_boards[i].name;

				if (strlen(name) == (size_t)n && memcmp(p, name, (size_t)n) == 0) {
					points = hakios_user_boards[i].statusbar_leading_shift;
					drop_y = hakios_user_boards[i].statusbar_leading_drop;
				}
			}
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
	return points;
}

/* Ignore inherited methods: changing one must not hook its superclass twice. */
static Method
own_class_method(Class cls, SEL sel)
{
	Method method = class_getClassMethod(cls, sel);
	Class parent = class_getSuperclass(cls);
	return method && (!parent || method != class_getClassMethod(parent, sel)) ? method : NULL;
}

__attribute__((constructor))
static void
statusbar26_init(void)
{
	SEL sel = sel_registerName("leadingCenteringOffset");
	const double shift = leading_shift();
	unsigned hooked = 0;

	if (shift <= 0 && drop_y == 0) return;
	for (size_t i = 0; i < sizeof(providers) / sizeof(providers[0]); i++) {
		Class cls = objc_getClass(providers[i]);
		Method method = cls ? own_class_method(cls, sel) : NULL;
		const char *types = method ? method_getTypeEncoding(method) : NULL;

		if (types == NULL || strcmp(types, "d16@0:8") != 0) continue;
		double (*original)(id, SEL) = (double (*)(id, SEL))method_getImplementation(method);
		double (^shifted)(id) = ^double (id self) {
			depth++;
			double offset = original(self, sel);
			depth--;
			return depth == 0 ? offset + shift : offset;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)shifted));
		hooked++;
	}
	/* the trailing side, which FixedSplit measures from the leading one: its own call of the leading metric left unshifted */
	SEL trailing = sel_registerName("trailingCenteringEdgeInset");
	SEL insets = sel_registerName("_edgeInsetsFromCenteringEdgeInset:trailing:");
	unsigned kept_trailing = 0, dropped = 0;

	for (size_t i = 0; i < sizeof(providers) / sizeof(providers[0]); i++) {
		Class cls = objc_getClass(providers[i]);
		Method method = cls ? class_getInstanceMethod(cls, trailing) : NULL;
		Class parent = cls ? class_getSuperclass(cls) : Nil;

		if (method == NULL || (parent && method == class_getInstanceMethod(parent, trailing)) ||
		    strcmp(method_getTypeEncoding(method), "d16@0:8") != 0) {
			continue;
		}
		double (*original)(id, SEL) = (double (*)(id, SEL))method_getImplementation(method);
		double (^back)(id) = ^double (id self) {
			depth++;
			double inset = original(self, trailing);
			depth--;
			return inset;   /* (inside it the leading metric is not shifted: depth > 0) */
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)back));
		kept_trailing++;
	}
	/* the leading side's insets, lowered by the drop (top more, bottom less: the same height) */
	for (size_t i = 0; drop_y != 0 && i < sizeof(providers) / sizeof(providers[0]); i++) {
		Class cls = objc_getClass(providers[i]);
		Method method = cls ? class_getInstanceMethod(cls, insets) : NULL;
		Class parent = cls ? class_getSuperclass(cls) : Nil;

		if (method == NULL || (parent && method == class_getInstanceMethod(parent, insets))) {
			continue;
		}
		typedef struct { double top, left, bottom, right; } edge_insets;
		edge_insets (*original)(id, SEL, double, BOOL) = (edge_insets (*)(id, SEL, double, BOOL))method_getImplementation(method);
		const double drop = drop_y;
		edge_insets (^lowered)(id, double, BOOL) = ^edge_insets (id self, double inset, BOOL is_trailing) {
			edge_insets e = original(self, insets, inset, is_trailing);

			if (!is_trailing) {
				e.top += drop;
				e.bottom -= drop;
			}
			return e;
		};
		method_setImplementation(method, imp_implementationWithBlock((id)(void *)lowered));
		dropped++;
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "hakios: statusbar %s[%d]: leading metric +%.0f pt in %u UIKit/StatusKitUI providers, trailing kept in %u, "
		    "leading %.0f pt lower in %u\n", getprogname(), getpid(), shift, hooked, kept_trailing, drop_y, dropped);
		close(fd);
	}
}
