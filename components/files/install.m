/*
 * hakios-install: an application installed as iOS installs one -- through installd -- so that it is a user
 * application of its own container (/private/var/containers/Bundle/Application/UUID) that LaunchServices keeps.
 *
 *   hakios-install install DIR/NAME.app     installd takes the bundle (it is moved, not copied)
 *   hakios-install system DIR/NAME.app      the same for one of Apple's own removable applications (package type System, as
 *                                           Apple's data migration installs them from /private/var/staged_system_apps)
 *   hakios-install --boot                   after an update: Apple's own applications that are only placeholders filled in
 *   hakios-install uninstall BUNDLE-ID      the application and its data container go
 *
 * The bundle must be signed as a whole (ad hoc is enough: installd says "Code signing enforcement is disabled", as
 * AMFI answers here, but still wants every executable signed and the resources sealed) and must not list only other
 * iPhones in UISupportedDevices; ios27/install-ipa.sh in the device repository prepares an IPA so on the computer.
 * Applications registered from /private/var/jb/Applications instead (hakios-lsapps) are system applications of the
 * union mount, which LaunchServices drops at every boot.
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* where LaunchServices has the application now, or nil */
static NSString *
registered_at(NSString *bundle_id)
{
	NSError *error = nil;
	id record = ((id (*)(id, SEL, NSString *, BOOL, NSError **))objc_msgSend)([objc_getClass("LSApplicationRecord") alloc],
	    sel_registerName("initWithBundleIdentifier:allowPlaceholder:error:"), bundle_id, NO, &error);

	return record != nil ? [((id (*)(id, SEL))objc_msgSend)(record, sel_registerName("URL")) path] : nil;
}

/*
 * --boot: Apple's data migration installs the removable applications (Safari, Messages, Camera ...) from the data
 * volume's /private/var/staged_system_apps. Here they are on the system volume, in /Applications, so it makes
 * placeholders and has them downloaded one by one, long after the lock screen; a restart meanwhile leaves the
 * placeholders for good. Each one that the system volume has whole is installed from there, by this program again
 * ("system"), once the migration has written this build into its preferences. Nothing to do costs one look.
 */
#define BUNDLES  @"/private/var/containers/Bundle/Application"
#define FILL_DIR @"/private/var/tmp/hakios-fill"

static NSArray<NSString *> *
placeholders(void)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSMutableArray<NSString *> *found = [NSMutableArray array];

	for (NSString *container in [fm contentsOfDirectoryAtPath:BUNDLES error:NULL]) {
		NSString *dir = [BUNDLES stringByAppendingPathComponent:container];

		for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL]) {
			NSString *whole = [@"/Applications" stringByAppendingPathComponent:name];

			if ([name hasSuffix:@".app"] &&
			    [fm fileExistsAtPath:[[dir stringByAppendingPathComponent:name] stringByAppendingPathComponent:@"PlaceholderEntitlements.plist"]] &&
			    [fm fileExistsAtPath:[whole stringByAppendingPathComponent:@"Info.plist"]]) {
				[found addObject:name];
			}
		}
	}
	return found;
}

static BOOL
migrated(void)
{
	NSString *build = [NSDictionary dictionaryWithContentsOfFile:@"/System/Library/CoreServices/SystemVersion.plist"][@"ProductBuildVersion"];
	NSString *last = [NSDictionary dictionaryWithContentsOfFile:@"/private/var/mobile/Library/Preferences/com.apple.migration.plist"][@"LastSystemVersion"];

	return build != nil && [last isEqual:build];
}

static int
fill(const char *self)
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray<NSString *> *names;
	int filled = 0, failed = 0;

	for (int i = 0; !migrated(); i++) {             /* (an update's first start: up to an hour) */
		if (i == 240) {
			printf("hakios-install: the data migration has not finished in an hour: nothing filled in\n");
			return 1;
		}
		sleep(15);
	}
	sleep(30);                                      /* (installd and LaunchServices up) */
	names = placeholders();
	for (NSString *name in names) {
		NSString *copy = [FILL_DIR stringByAppendingPathComponent:name];
		pid_t pid;
		int status = -1;

		[fm removeItemAtPath:FILL_DIR error:NULL];
		if (![fm createDirectoryAtPath:FILL_DIR withIntermediateDirectories:YES attributes:nil error:NULL] ||
		    ![fm copyItemAtPath:[@"/Applications" stringByAppendingPathComponent:name] toPath:copy error:NULL]) {
			failed++;
			continue;
		}
		if (posix_spawn(&pid, self, NULL, NULL, (char *[]){ (char *)self, "system", (char *)[copy fileSystemRepresentation], NULL }, environ) == 0) {
			waitpid(pid, &status, 0);
		}
		status == 0 ? filled++ : failed++;
	}
	[fm removeItemAtPath:FILL_DIR error:NULL];
	if (names.count != 0) {
		printf("hakios-install: %lu placeholders of Apple's applications: %d filled in, %d failed\n", (unsigned long)names.count, filled, failed);
	}
	return failed != 0;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		NSString *bundle_id;
		id identity, client;
		BOOL system = argc == 3 && strcmp(argv[1], "system") == 0, install = system || (argc == 3 && strcmp(argv[1], "install") == 0);

		setbuf(stdout, NULL);
		if (argc == 2 && strcmp(argv[1], "--boot") == 0) {
			return fill("/hakios/bin/hakios-install");
		}
		if (argc != 3 || (!install && strcmp(argv[1], "uninstall") != 0)) {
			fprintf(stderr, "usage: hakios-install install|system DIR/NAME.app | uninstall BUNDLE-ID | --boot\n");
			return 2;
		}
		dlopen("/System/Library/PrivateFrameworks/InstalledContentLibrary.framework/InstalledContentLibrary", RTLD_NOW);
		dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation", RTLD_NOW);
		client = ((id (*)(id, SEL, id))objc_msgSend)(objc_getClass("MIInstallerClient"), sel_registerName("installerWithProgressBlock:"),
		    ^(NSDictionary *progress) {
			if (progress[@"Status"] != nil) {
				printf("hakios-install: %s\n", [[progress[@"Status"] description] UTF8String]);
			}
		});
		if (install) {
			NSString *app = [NSString stringWithUTF8String:argv[2]];
			id options;

			bundle_id = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
			if (bundle_id == nil) {
				fprintf(stderr, "hakios-install: no CFBundleIdentifier in %s/Info.plist\n", argv[2]);
				return 1;
			}
			identity = ((id (*)(id, SEL, NSString *))objc_msgSend)([objc_getClass("MIAppIdentity") alloc], sel_registerName("initWithBundleID:"), bundle_id);
			/* (a developer install; installd also wants the identifier among the options) */
			options = ((id (*)(id, SEL, NSDictionary *))objc_msgSend)([objc_getClass("MIInstallOptions") alloc],
			    sel_registerName("initWithLegacyOptionsDictionary:"), @{ @"PackageType": system ? @"System" : @"Developer", @"CFBundleIdentifier": bundle_id });
			/* (domain 1: MIInstallationDomainDefault) */
			((void (*)(id, SEL, NSURL *, id, unsigned long long, id, BOOL, id))objc_msgSend)(client,
			    sel_registerName("installURL:identity:targetingDomain:withOptions:returningResultInfo:completion:"),
			    [NSURL fileURLWithPath:app], identity, 1, options, NO, ^{
				dispatch_semaphore_signal(done);        /* (its arguments are not relied on: LaunchServices is asked below) */
			});
		} else {
			bundle_id = [NSString stringWithUTF8String:argv[2]];
			identity = ((id (*)(id, SEL, NSString *))objc_msgSend)([objc_getClass("MIAppIdentity") alloc], sel_registerName("initWithBundleID:"), bundle_id);
			((void (*)(id, SEL, id, id, id))objc_msgSend)(client, sel_registerName("uninstallIdentity:withOptions:completion:"),
			    identity, nil, ^{
				dispatch_semaphore_signal(done);
			});
		}
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_SEC)) != 0) {
			fprintf(stderr, "hakios-install: installd did not answer in 10 minutes\n");
			return 1;
		}
		/* (what LaunchServices has now says how it went; installd's own reasons are in its log) */
		NSString *at = registered_at(bundle_id);
		if (install) {
			printf("hakios-install: %s %s%s\n", [bundle_id UTF8String], at != nil ? "installed at " : "NOT installed (installd's log says why)",
			    at != nil ? [at UTF8String] : "");
			return at != nil && [at hasPrefix:@"/private/var/containers/"] ? 0 : 1;
		}
		printf("hakios-install: %s %s\n", [bundle_id UTF8String], at == nil ? "uninstalled" : "still registered");
		return at == nil ? 0 : 1;
	}
}
