/*
 * oslog [PREDICATE]: the system's log as it is written, every process's, from logd's live stream -- what `log stream`
 * is on a Mac (LoggingSupport's OSLogEventLiveStore / OSLogEventLiveStream). The processes whose standard error goes
 * nowhere -- XPC services, application extensions -- can be heard only this way: OS_ACTIVITY_DT_MODE puts a
 * program's log on its stderr, and a service's stderr is /dev/null.
 *
 * PREDICATE is an NSPredicate over the events, as `log stream --predicate` takes it:
 *   oslog 'process == "PhotosReliveWidget"'
 *   oslog 'eventMessage CONTAINS "exception"'
 * One line per event: time, process[pid], type, subsystem:category, message.
 *
 * oslog --last SECONDS [PREDICATE]: what logd has kept of the last SECONDS (/private/var/db/diagnostics, what `log show`
 * reads; info and debug are mostly not kept), oldest first, then ends. It outlives a restart: a day and more of it.
 *
 * oslog --boot: from the start of the run (a line of rc.jobs), for what happens once, as the system comes up, and is
 * gone by the time anyone can log in: with boot-arg oslog=NAME[,NAME...] the events of the processes whose name
 * contains one of the NAMEs go to /private/var/tmp/oslog-boot.txt; without the boot-arg it does nothing.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <sys/sysctl.h>

/* (the private framework is opened at run time: the SDK has nothing to link it with) */
@protocol OSLogEventLiveStore
+ (id)liveLocalStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol OSLogEventStore
+ (id)localStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol OSLogEventProxy
@property (readonly) NSString *composedMessage;
@property (readonly) NSString *process;
@property (readonly) int processIdentifier;
@property (readonly) NSString *subsystem;
@property (readonly) NSString *category;
@property (readonly) NSDate *date;
@property (readonly) unsigned char logType;
@end
@protocol OSLogEventLiveStream
- (instancetype)initWithLiveSource:(id)source;
- (void)setEventHandler:(void (^)(id<OSLogEventProxy> event))handler;
- (void)setInvalidationHandler:(void (^)(int reason, id info))handler;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setFlags:(unsigned long long)flags;
- (instancetype)initWithSource:(id)source;
- (void)activateStreamFromDate:(NSDate *)date;
- (void)activate;
@end

static const char *
type_name(unsigned char t)
{
	switch (t) {
	case 0x00: return "default";
	case 0x01: return "info";
	case 0x02: return "debug";
	case 0x10: return "error";
	case 0x11: return "fault";
	default: return "-";
	}
}

/* --boot: the predicate the boot-arg oslog=NAME[,NAME...] asks for, or nil (no boot-arg) */
static NSPredicate *
boot_predicate(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	NSMutableArray *terms = [NSMutableArray array];

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return nil;
	}
	for (NSString *word in [@(args) componentsSeparatedByString:@" "]) {
		if ([word hasPrefix:@"oslog="]) {
			for (NSString *name in [[word substringFromIndex:6] componentsSeparatedByString:@","]) {
				if (name.length != 0) {
					[terms addObject:[NSPredicate predicateWithFormat:@"process CONTAINS %@", name]];
				}
			}
		}
	}
	return terms.count != 0 ? [NSCompoundPredicate orPredicateWithSubpredicates:terms] : nil;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		NSPredicate *predicate = nil;
		NSDateFormatter *clock = [NSDateFormatter new];
		double last = 0;

		if (argc > 2 && strcmp(argv[1], "--last") == 0) {
			last = strtod(argv[2], NULL);
			if (!(last > 0)) {
				fprintf(stderr, "oslog: --last wants a number of seconds\n");
				return 2;
			}
			argv += 2;
			argc -= 2;
		}
		if (argc > 1 && strcmp(argv[1], "--boot") == 0) {
			predicate = boot_predicate();
			if (predicate == nil) {
				return 0;
			}
			/* boot-arg oslog_console=1: to the console instead (the kernel's log, read over USB), for a boot whose
			 * network never comes up -- Wi-Fi's own failures, say */
			char args[1024] = "";
			size_t size = sizeof(args) - 1;
			const bool console = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
			    strstr(args, "oslog_console=1") != NULL;

			if (freopen(console ? "/dev/console" : "/private/var/tmp/oslog-boot.txt", "a", stdout) == NULL) {
				return 1;
			}
		} else if (argc > 1) {
			@try {
				predicate = [NSPredicate predicateWithFormat:@(argv[1])];
			} @catch (NSException *e) {
				fprintf(stderr, "oslog: not a predicate: %s\n", e.reason.UTF8String);
				return 2;
			}
		}
		if (dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW) == NULL) {
			fprintf(stderr, "oslog: %s\n", dlerror());
			return 1;
		}
		clock.dateFormat = last > 86000 ? @"MM-dd HH:mm:ss.SSS" : @"HH:mm:ss.SSS";
		setvbuf(stdout, NULL, last > 0 ? _IOFBF : _IOLBF, 0);
		id<OSLogEventStore> store = last > 0 ? [(Class<OSLogEventStore>)NSClassFromString(@"OSLogEventStore") localStore] :
		    [(Class<OSLogEventLiveStore>)NSClassFromString(@"OSLogEventLiveStore") liveLocalStore];
		[store prepareWithCompletionHandler:^(id source, NSError *error) {
			if (source == nil) {
				fprintf(stderr, "oslog: no %s: %s\n", last > 0 ? "kept log" : "live source", error.description.UTF8String);
				exit(1);
			}
			id<OSLogEventLiveStream> stream = last > 0 ? [[NSClassFromString(@"OSLogEventStream") alloc] initWithSource:source] :
			    [[NSClassFromString(@"OSLogEventLiveStream") alloc] initWithLiveSource:source];

			/* (info and debug too: 0x1 | 0x2, as `log stream --level debug`) */
			[stream setFlags:0x3];
			if (predicate != nil) {
				[stream setFilterPredicate:predicate];
			}
			[stream setEventHandler:^(id<OSLogEventProxy> e) {
				printf("%s %s[%d] %s %s:%s %s\n", [clock stringFromDate:e.date].UTF8String, e.process.UTF8String ?: "?",
				    e.processIdentifier, type_name(e.logType), e.subsystem.UTF8String ?: "", e.category.UTF8String ?: "",
				    e.composedMessage.UTF8String ?: "");
			}];
			[stream setInvalidationHandler:^(int reason, id info) {
				if (last == 0) {
					fprintf(stderr, "oslog: the stream ended (%d)\n", reason);
				}
				exit(0);
			}];
			if (last > 0) {
				[stream activateStreamFromDate:[NSDate dateWithTimeIntervalSinceNow:-last]];
			} else {
				[stream activate];
			}
			(void)CFBridgingRetain(stream);
		}];
		dispatch_main();
	}
}
