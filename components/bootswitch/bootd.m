/*
 * hakios-bootd: the root half of the Boot Switch app. Restarting is root's, and where a restart goes is said with sysctl
 * kern.hakios.next_start; the app runs as mobile and asks here, over a socket:
 *
 *   one line, "restart", "off", "bootloader", "android" or "recovery"  ->  "ok" and the phone goes down, or "no: why"
 *
 * Only that app is listened to: the program at the other end (the kernel says which process it is, not the caller) has to
 * be the main program of the application installd put on the phone as com.hakios.bootswitch. installd keeps one application
 * of an identifier, and its directories are root's to write. The 16.5 port took a notification, which any app could post.
 */
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCKET_PATH     "/private/var/run/hakios-bootd.sock"
#define APP_ID          @"com.hakios.bootswitch"
#define APPS            @"/private/var/containers/Bundle/Application/"

extern int proc_pidpath(int pid, void *buffer, uint32_t size);
extern int reboot3(uint64_t how, ...);  /* libSystem (libxpc): launchd's own shutdown */

static const struct { const char *name; int next, how; } targets[] = {
	{ "restart", 0, 0 }, { "off", 0, 0x8 /* RB_HALT */ }, { "android", 3, 0 }, { "bootloader", 4, 0 }, { "recovery", 5, 0 },
};

static BOOL
is_boot_switch(int fd)
{
	char raw[4096];
	pid_t pid = 0;
	socklen_t length = sizeof(pid);

	if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) != 0 || proc_pidpath(pid, raw, sizeof(raw)) <= 0) {
		return NO;
	}
	NSString *path = @(raw), *bundle = path.stringByDeletingLastPathComponent;
	if ([path hasPrefix:@"/var/"]) {
		path = [@"/private" stringByAppendingString:path], bundle = path.stringByDeletingLastPathComponent;
	}
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
	/* .../Application/UUID/NAME.app/PROGRAM, and nothing deeper */
	BOOL ours = [path hasPrefix:APPS] && [path substringFromIndex:APPS.length].pathComponents.count == 3 &&
	    [info[@"CFBundleIdentifier"] isEqual:APP_ID] && [info[@"CFBundleExecutable"] isEqual:path.lastPathComponent];

	if (!ours) {
		fprintf(stderr, "hakios-bootd: %s (%d) is not Boot Switch: refused\n", raw, pid);
	}
	return ours;
}

static const char *
carry_out(const char *word)
{
	for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
		if (strcmp(word, targets[i].name) != 0) {
			continue;
		}
		int next = targets[i].next;

		if (sysctlbyname("kern.hakios.next_start", NULL, NULL, &next, sizeof(next)) != 0 && next != 0) {
			return "no: this kernel cannot start anything else";
		}
		fprintf(stderr, "hakios-bootd: %s\n", word);
		return NULL;
	}
	return "no: not known";
}

int
main(int argc, char **argv)
{
	struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = SOCKET_PATH };
	int server = socket(AF_UNIX, SOCK_STREAM, 0);

	/* hakios-bootd TARGET: from a root shell */
	if (argc == 2) {
		const char *no = carry_out(argv[1]);

		if (no != NULL) {
			fprintf(stderr, "%s\n", no);
			return 1;
		}
		sync();
		for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
			if (strcmp(argv[1], targets[i].name) == 0 && reboot3((uint64_t)targets[i].how) != 0) {
				perror("reboot3");
			}
		}
		return 1;
	}
	unlink(SOCKET_PATH);
	if (server < 0 || bind(server, (struct sockaddr *)&address, sizeof(address)) != 0 || chmod(SOCKET_PATH, 0666) != 0 ||
	    listen(server, 4) != 0) {
		perror("hakios-bootd: " SOCKET_PATH);
		return 1;
	}
	for (;;) @autoreleasepool {
		int fd = accept(server, NULL, NULL), one = 1, how = 0;
		struct timeval limit = { .tv_sec = 2 };
		char word[32];
		size_t n = 0;
		const char *no;

		if (fd < 0) {
			if (errno != EINTR && errno != ECONNABORTED) {
				sleep(1);
			}
			continue;
		}
		setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
		while (n < sizeof(word) - 1 && read(fd, word + n, 1) == 1 && word[n] != '\n') {
			n++;
		}
		word[n] = 0;
		no = is_boot_switch(fd) ? carry_out(word) : "no: only Boot Switch may ask";
		(void)write(fd, no != NULL ? no : "ok", strlen(no != NULL ? no : "ok"));
		close(fd);
		if (no != NULL) {
			continue;
		}
		for (size_t i = 0; i < sizeof(targets) / sizeof(targets[0]); i++) {
			how = strcmp(word, targets[i].name) == 0 ? targets[i].how : how;
		}
		sync();
		if (reboot3((uint64_t)how) != 0) {
			perror("hakios-bootd: reboot3");
		}
	}
}
