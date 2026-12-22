/*
 * hakios-install: an application installed as iOS installs one -- through installd -- so that it is a user
 * application of its own container (/private/var/containers/Bundle/Application/UUID) that LaunchServices keeps.
 *
 *   hakios-install install DIR/NAME.app     installd takes the bundle (it is moved, not copied)
 *   hakios-install system DIR/NAME.app      the same for one of Apple's own removable applications (package type System, as
 *                                           Apple's data migration installs them from /private/var/staged_system_apps)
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
#include <stdio.h>
#include <string.h>

/* where LaunchServices has the application now, or nil */
static NSString *
registered_at(NSString *bundle_id)
{
	NSError *error = nil;
	id record = ((id (*)(id, SEL, NSString *, BOOL, NSError **))objc_msgSend)([objc_getClass("LSApplicationRecord") alloc],
	    sel_registerName("initWithBundleIdentifier:allowPlaceholder:error:"), bundle_id, NO, &error);

	return record != nil ? [((id (*)(id, SEL))objc_msgSend)(record, sel_registerName("URL")) path] : nil;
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
		if (argc != 3 || (!install && strcmp(argv[1], "uninstall") != 0)) {
			fprintf(stderr, "usage: hakios-install install|system DIR/NAME.app | uninstall BUNDLE-ID\n");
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
