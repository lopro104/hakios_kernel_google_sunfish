/*
 * trail: a trail for freezes. Every INTERVAL seconds (default 60) the kernel's message buffer is saved to
 * /private/var/hakios/trail/kmsg.log, flushed to the flash (F_FULLFSYNC) and only then renamed over the last copy, and
 * one line -- uptime, battery, hottest sensor of the buffer's last thermal line -- is added to summary.log. At start the
 * previous boot's files become kmsg.prev / summary.prev, so a freeze leaves its last minute on the data volume for the
 * next boot to read (over SSH), with nothing written outside the Darwin data partition.
 *
 * usage: trail [INTERVAL]
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define DIR             "/private/var/hakios/trail"
#define KMSG            DIR "/kmsg.log"
#define KMSG_NEW        DIR "/kmsg.new"
#define SUMMARY         DIR "/summary.log"
#define SUMMARY_MAX     (256 * 1024)
#define BUF_MAX         (4 * 1024 * 1024)

extern int proc_kmsgbuf(void *buffer, uint32_t buffersize);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	if (sysctlbyname(name, &value, &size, NULL, 0) != 0) {
		return -1;
	}
	return value;
}

/* seconds since boot, on the monotonic clock (the wall clock is set after the boot: kern.boottime moves with it) */
static long
uptime_seconds(void)
{
	return (long)(clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000000ull);
}

static int
write_all(int fd, const char *bytes, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, bytes, n);

		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		bytes += w;
		n -= (size_t)w;
	}
	return 0;
}

/* the last "thermal: hottest sensor X C" of the buffer, as text ("?" without one) */
static void
hottest(const char *buf, size_t n, char *out, size_t outsize)
{
	const char *key = "thermal: hottest sensor ", *last = NULL;

	for (const char *at = buf; at != NULL && at < buf + n; at++) {
		at = memmem(at, (size_t)(buf + n - at), key, strlen(key));
		if (at == NULL) {
			break;
		}
		last = at;
	}
	if (last == NULL) {
		snprintf(out, outsize, "?");
		return;
	}
	last += strlen(key);
	size_t len = strcspn(last, " \n");
	snprintf(out, outsize, "%.*s", (int)(len < 16 ? len : 16), last);
}

static void
save(char *buf)
{
	int n = proc_kmsgbuf(buf, BUF_MAX);
	char line[256], temp[24];
	time_t now = time(NULL);
	struct tm tm;
	int fd;

	if (n <= 0) {
		return;
	}
	while (n > 0 && buf[n - 1] == 0) {
		n--;
	}
	fd = open(KMSG_NEW, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		if (write_all(fd, buf, (size_t)n) == 0 && fcntl(fd, F_FULLFSYNC) != -1) {
			close(fd);
			rename(KMSG_NEW, KMSG);
		} else {
			close(fd);
		}
	}
	hottest(buf, (size_t)n, temp, sizeof(temp));
	localtime_r(&now, &tm);
	int len = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d up %ld s battery %d%% charging %d hottest %s C kmsg %d bytes\n",
	    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, uptime_seconds(),
	    sysctl_int("kern.hakios.battery_soc"), sysctl_int("kern.hakios.battery_charging"), temp, n);
	struct stat st;
	if (stat(SUMMARY, &st) == 0 && st.st_size > SUMMARY_MAX) {
		rename(SUMMARY, DIR "/summary.old");
	}
	fd = open(SUMMARY, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		write_all(fd, line, (size_t)len);
		fcntl(fd, F_FULLFSYNC);
		close(fd);
	}
}

int
main(int argc, char **argv)
{
	int interval = argc > 1 ? atoi(argv[1]) : 60;
	char *buf = malloc(BUF_MAX);

	if (buf == NULL) {
		return 1;
	}
	if (interval < 10) {
		interval = 10;
	}
	mkdir("/private/var/hakios", 0755);
	mkdir(DIR, 0755);
	rename(KMSG, DIR "/kmsg.prev");
	rename(SUMMARY, DIR "/summary.prev");
	printf("trail: the kernel's messages to %s every %d s\n", KMSG, interval);
	fflush(stdout);
	for (;;) {
		save(buf);
		sleep((unsigned)interval);
	}
}
