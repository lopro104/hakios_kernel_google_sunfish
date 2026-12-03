/*
 * Move the status bar's leading region -- the clock -- past a hole-punch camera at the top left, by the points the
 * board's file gives (screen { } statusbar-leading-shift right, statusbar-leading-drop down; nothing is done on a
 * board that gives neither).
 *
 * Not through the visual provider's leadingCenteringOffset: the Split layouts put both ears at that distance from
 * their own edge, so a larger one moved the battery left as well. Instead, after the status bar lays itself out
 * (STUIStatusBar, Darwin 27's live one; UIKit's _UIStatusBar for the bars applications still draw themselves), the
 * leading region's items are drawn moved by those points (move_items): the trailing region is left alone. The regions' names are said once per process, so a layout whose leading region is named otherwise shows.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "user_boards.h"      /* generated from arch/arm64/boot/dts/NAME/board.dts by tools/boards.py gen */

#define LEADING_REGION  "leading"

static double shift_x, drop_y;
static IMP original_layout[2];
static const char *const bar_classes[2] = { "STUIStatusBar", "_UIStatusBar" };

static void
say_console(const char *format, const char *a, const char *b)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, format, getprogname(), getpid(), a, b);
		close(fd);
	}
}

static id
send(id target, const char *selector)
{
	return target ? ((id (*)(id, SEL))objc_msgSend)(target, sel_registerName(selector)) : nil;
}

typedef struct { double a, b, c, d, tx, ty; } affine_t;         /* CGAffineTransform */

/*
 * The leading region's display items (the clock) drawn moved by the board's points: each item's viewTransform, which
 * moves its view without changing the frame the layout gave it (moving the region itself -- its offset -- puts the
 * clock outside the frame it was laid out in, and the status bar hides an item that overflows). Only a transform that
 * is the identity or ours is replaced: one of Apple's own (an item's animation) is left to finish.
 */
static bool
move_items(id region)
{
	SEL get = sel_registerName("viewTransform"), set = sel_registerName("setViewTransform:");
	SEL count = sel_registerName("count"), at = sel_registerName("objectAtIndex:");
	id items = send(region, "displayItems");
	affine_t ours = { 1, 0, 0, 1, shift_x, drop_y };

	if (items == nil) {
		return false;
	}
	for (unsigned long i = 0, n = ((unsigned long (*)(id, SEL))objc_msgSend)(items, count); i < n; i++) {
		id item = ((id (*)(id, SEL, unsigned long))objc_msgSend)(items, at, i);
		affine_t now;

		if (item == nil || !class_respondsToSelector(object_getClass(item), get)) {
			continue;
		}
		now = ((affine_t (*)(id, SEL))objc_msgSend)(item, get);
		if (now.a == 1 && now.b == 0 && now.c == 0 && now.d == 1 && now.tx == 0 && now.ty == 0) {
			((void (*)(id, SEL, affine_t))objc_msgSend)(item, set, ours);
		}
	}
	return true;
}

/* The leading region of a status bar that has just laid out: its content view moved by the board's points. */
static void
move_leading(id bar)
{
	static int said;
	char names[256] = "";
	bool found = false;
	id regions = send(bar, "regions"), all;
	SEL count = sel_registerName("count"), at = sel_registerName("objectAtIndex:");

	if (regions == nil) {
		return;
	}
	all = class_respondsToSelector(object_getClass(regions), sel_registerName("allValues")) ? send(regions, "allValues") :
	    regions;
	if (all == nil || !class_respondsToSelector(object_getClass(all), at)) {
		return;
	}
	for (unsigned long i = 0, n = ((unsigned long (*)(id, SEL))objc_msgSend)(all, count); i < n; i++) {
		id region = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, at, i);
		id identifier = send(region, "identifier");
		const char *name = identifier ? ((const char *(*)(id, SEL))objc_msgSend)(identifier, sel_registerName("UTF8String")) :
		    NULL;

		if (name == NULL) {
			continue;
		}
		if (!said && strlen(names) + strlen(name) + 2 < sizeof(names)) {
			strcat(names, " ");
			strcat(names, name);
		}
		if (strcmp(name, LEADING_REGION) == 0) {
			found = move_items(region);
		}
	}
	if (!said) {
		said = 1;
		say_console("hakios: statusbar %s[%d]: regions%s; %s\n", names, found ? "the leading one moved" :
		    "no \"" LEADING_REGION "\" region: nothing moved");
	}
}

static void
layout_bar0(id self, SEL sel)
{
	((void (*)(id, SEL))original_layout[0])(self, sel);
	move_leading(self);
}

static void
layout_bar1(id self, SEL sel)
{
	((void (*)(id, SEL))original_layout[1])(self, sel);
	move_leading(self);
}

/* The points this board's clock is moved by: its row of the generated table, by the name the loader put in
 * /chosen/darwin-board. 0 for a board that is not there or asks for none. */
static void
leading_shift(void)
{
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
					shift_x = hakios_user_boards[i].statusbar_leading_shift;
					drop_y = hakios_user_boards[i].statusbar_leading_drop;
				}
			}
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
}

__attribute__((constructor))
static void
statusbar26_init(void)
{
	IMP replacements[2] = { (IMP)layout_bar0, (IMP)layout_bar1 };
	SEL layout = sel_registerName("layoutSubviews");

	leading_shift();
	if (shift_x == 0 && drop_y == 0) {
		return;
	}
	for (int i = 0; i < 2; i++) {
		Class cls = objc_getClass(bar_classes[i]);
		Method method = cls ? class_getInstanceMethod(cls, layout) : NULL;

		if (method == NULL) {
			continue;
		}
		/* (its own layoutSubviews, so that UIView's is not replaced for every view) */
		if (class_addMethod(cls, layout, replacements[i], method_getTypeEncoding(method))) {
			original_layout[i] = method_getImplementation(method);
		} else {
			original_layout[i] = method_setImplementation(method, replacements[i]);
		}
	}
}
