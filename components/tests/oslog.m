/*
 * hakios-oslog: Darwin's unified log as it happens, on the phone (there is no `log` command on iOS).
 *
 *   hakios-oslog [-t SECONDS] [-p PROCESS] [-g TEXT] [-d]
 *
 *   -t  stop after so many seconds (default: run until killed)
 *   -p  only messages of processes whose name contains PROCESS
 *   -g  only messages that contain TEXT
 *   -d  info and debug messages too
 *
 * One line a message: "HH:MM:SS.mmm process[pid] <subsystem:category> message".
 *
 * Through LoggingSupport's Objective-C stream (what macOS's `log stream` uses): OSLogEventLiveStore's liveLocalStore,
 * prepared into an OSLogEventLiveSource, an OSLogEventLiveStream on it, and each event an OSLogEventProxy read by its
 * properties (composedMessage, process, processIdentifier, subsystem, category, date). The older C interface
 * (os_activity_stream_for_pid, the 16.5 port's sweet-oslog) hands out structures whose layout iOS 27 changed: that tool
 * crashes there. Classes are looked up by name, so this builds against an SDK that does not declare them.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* OSLogEventStreamBase's flags (macOS's log stream: 0x1 info, 0x2 debug) */
#define STREAM_INFO     0x1ull
#define STREAM_DEBUG    0x2ull

static const char *want_process, *want_text;

static NSString *
text_of(id event, NSString *key)
{
	id value = nil;

	@try {
		value = [event valueForKey:key];
	} @catch (NSException *e) {
		value = nil;
	}
	return [value isKindOfClass:[NSString class]] ? value : nil;
}

static void
print_event(id event)
{
	NSString *message = text_of(event, @"composedMessage"), *process = text_of(event, @"process");
	NSString *subsystem = text_of(event, @"subsystem"), *category = text_of(event, @"category");
	const char *proc = process ? process.UTF8String : "?", *text = message ? message.UTF8String : "";
	NSDate *date = nil;
	int pid = 0;
	char when[32] = "?";

	if (want_process && !strstr(proc, want_process)) {
		return;
	}
	if (want_text && !strstr(text, want_text)) {
		return;
	}
	@try {
		pid = [[event valueForKey:@"processIdentifier"] intValue];
		date = [event valueForKey:@"date"];
	} @catch (NSException *e) {
	}
	if ([date isKindOfClass:[NSDate class]]) {
		double t = date.timeIntervalSince1970;
		time_t seconds = (time_t)t;
		struct tm tm;

		localtime_r(&seconds, &tm);
		snprintf(when, sizeof(when), "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, (int)((t - seconds) * 1000));
	}
	printf("%s %s[%d] <%s:%s> %s\n", when, proc, pid, subsystem ? subsystem.UTF8String : "",
	    category ? category.UTF8String : "", text);
	fflush(stdout);
}

int
main(int argc, char **argv)
{
	int c, seconds = 0;
	unsigned long long flags = 0;

	while ((c = getopt(argc, argv, "t:p:g:d")) != -1) {
		switch (c) {
		case 't': seconds = atoi(optarg); break;
		case 'p': want_process = optarg; break;
		case 'g': want_text = optarg; break;
		case 'd': flags |= STREAM_INFO | STREAM_DEBUG; break;
		default:
			fprintf(stderr, "usage: hakios-oslog [-t SECONDS] [-p PROCESS] [-g TEXT] [-d]\n");
			return 2;
		}
	}
	@autoreleasepool {
		if (dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW) == NULL) {
			fprintf(stderr, "hakios-oslog: LoggingSupport: %s\n", dlerror());
			return 1;
		}
		Class Store = NSClassFromString(@"OSLogEventLiveStore"), Stream = NSClassFromString(@"OSLogEventLiveStream");

		if (Store == Nil || Stream == Nil) {
			fprintf(stderr, "hakios-oslog: LoggingSupport has no OSLogEventLiveStore or OSLogEventLiveStream\n");
			return 1;
		}
		id store = ((id (*)(id, SEL))objc_msgSend)((id)Store, NSSelectorFromString(@"liveLocalStore"));
		static id stream;       /* (kept: the stream lives as long as this) */

		((void (*)(id, SEL, id))objc_msgSend)(store, NSSelectorFromString(@"prepareWithCompletionHandler:"), ^(id source, NSError *error) {
			if (source == nil) {
				fprintf(stderr, "hakios-oslog: the live store did not prepare: %s\n",
				    error ? error.description.UTF8String : "no reason given");
				exit(1);
			}
			stream = ((id (*)(id, SEL, id))objc_msgSend)([Stream alloc], NSSelectorFromString(@"initWithLiveSource:"), source);
			((void (*)(id, SEL, unsigned long long))objc_msgSend)(stream, NSSelectorFromString(@"setFlags:"), flags);
			((void (*)(id, SEL, id))objc_msgSend)(stream, NSSelectorFromString(@"setEventHandler:"), ^(id event) {
				print_event(event);
			});
			((void (*)(id, SEL, id))objc_msgSend)(stream, NSSelectorFromString(@"setInvalidationHandler:"), ^(int reason, id info) {
				fprintf(stderr, "hakios-oslog: the stream ended (%d)\n", reason);
				exit(1);
			});
			((void (*)(id, SEL))objc_msgSend)(stream, NSSelectorFromString(@"activate"));
		});
		if (seconds > 0) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				fflush(stdout);
				exit(0);
			});
		}
		dispatch_main();
	}
	return 0;
}
