/*
 * hakios-fastrpc: the ADSP's root and sensors processes attached and their file requests served, on HakiOS (the Pixel 4a).
 * The FastRPC itself is Yofuness/ios-sunfish's phone/wifi/fastrpc.c (MIT, LICENSE.ios-sunfish), run as their
 * `adspboot --rpc --root --sensors`; this file gives it the kernel's /dev/hakios-fastrpc (boot-arg fastrpc=1): one message
 * per write and per read, and the DMA buffer through ioctls.
 *
 *   hakios-fastrpc [--start-wait S] [--map-wait S] [SECONDS]   serve for SECONDS (default 120; 0: until killed);
 *       --start-wait: wait before anything, --map-wait: between the buffer's SMMU mapping and the attach (to tell
 *       which of the two disturbs something, as Wi-Fi on 2026-11-19); each step is said with the time of day
 *
 * Files: /var/local/fw/sensors (Android's /vendor/etc/sensors, read-only), /var/local/sensors-persist (the registry the
 * DSP writes), sensors-fw/dsp in the image and /var/local/fw/dsp (DSP libraries), /var/local/fw/soc0. None of them is in git.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include "fastrpc.h"
#include "pmem.h"

struct hakios_fastrpc_info {
	uint64_t dsp_address;
	uint32_t size, state;
};
struct hakios_fastrpc_copy {
	uint32_t offset, length;
	uint64_t address;
};
#define HAKIOS_FASTRPC_INFO     _IOR('F', 1, struct hakios_fastrpc_info)
#define HAKIOS_FASTRPC_WRITE    _IOW('F', 2, struct hakios_fastrpc_copy)
#define HAKIOS_FASTRPC_READ     _IOW('F', 3, struct hakios_fastrpc_copy)
struct hakios_fastrpc_heap { uint64_t address, size; };
#define HAKIOS_FASTRPC_HEAP     _IOR('F', 4, struct hakios_fastrpc_heap)

static int fd = -1;
static uint32_t buf_size;

/* SIGINFO: what the DSP has asked for so far, and what it did not get, into REPORT */
#define REPORT "/private/var/tmp/hakios-fastrpc.txt"
static volatile sig_atomic_t report_wanted;
static void want_report(int sig) { (void)sig; report_wanted = 1; }

static void report(void)
{
	int out = dup(STDOUT_FILENO), file = open(REPORT, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);

	report_wanted = 0;
	fflush(stdout);
	if (out >= 0 && file >= 0) {
		dup2(file, STDOUT_FILENO);
		fastrpc_summary();
		fflush(stdout);
		dup2(out, STDOUT_FILENO);
	}
	if (file >= 0)
		close(file);
	if (out >= 0)
		close(out);
}

/* The DSP's audio process too, where the kernel wants it (boot-arg or sysctl audiopd=2): asked once the other two are served, and at a SIGINFO. */
static void audio(void)
{
	struct hakios_fastrpc_info info;
	struct hakios_fastrpc_heap heap;
	static int done;

	if (done || ioctl(fd, HAKIOS_FASTRPC_INFO, &info) || !(info.state & 4) || info.size <= FASTRPC_DMA_SIZE)
		return;
	done = 1;
	if (ioctl(fd, HAKIOS_FASTRPC_HEAP, &heap)) {
		printf("hakios-fastrpc: no memory for the audio process: %s\n", strerror(errno));
		return;
	}
	fastrpc_audio(FASTRPC_DMA_SIZE, info.size - FASTRPC_DMA_SIZE, heap.address, heap.size);
}

static int copy(unsigned long cmd, uint64_t pa, const void *p, size_t len)
{
	struct hakios_fastrpc_copy c = { (uint32_t)(pa - HAKIOS_FASTRPC_BASE), (uint32_t)len, (uint64_t)(uintptr_t)p };

	if (pa < HAKIOS_FASTRPC_BASE || pa - HAKIOS_FASTRPC_BASE + len > buf_size)
		return -1;
	return ioctl(fd, cmd, &c) ? -1 : 0;
}

int pm_rd(uint64_t pa, void *p, size_t len) { return copy(HAKIOS_FASTRPC_READ, pa, p, len); }
int pm_wr(uint64_t pa, const void *p, size_t len) { return copy(HAKIOS_FASTRPC_WRITE, pa, p, len); }
uint64_t pm_alloc(size_t len, size_t align) { (void)len; (void)align; return 0; }

static void send_msg(const void *pkt, size_t n)
{
	for (int tries = 0; tries < 200; tries++) {
		if (write(fd, pkt, n) == (ssize_t)n)
			return;
		if (errno != EAGAIN)
			break;
		usleep(1000);
	}
	printf("rpc: send of %zu bytes failed: %s\n", n, strerror(errno));
}

static void stamp(const char *what)
{
	time_t t = time(NULL);
	struct tm tm;
	char b[16];

	localtime_r(&t, &tm);
	strftime(b, sizeof(b), "%H:%M:%S", &tm);
	printf("hakios-fastrpc: %s %s\n", b, what);
}

/*
 * The sensors' DSP asks for some 700 file operations one after the other before it has a sensor, in the middle of iOS's
 * start: with 100 threads wanting a processor each answer took 35 ms (12-22), 24 s in all. Each is well under a
 * millisecond of work, so this thread runs as an audio thread does, when it is woken; it sleeps for the rest of the boot.
 */
static void at_once(void)
{
	mach_timebase_info_data_t t;
	thread_time_constraint_policy_data_t p = { .preemptible = TRUE };
	kern_return_t kr;

	mach_timebase_info(&t);
	p.computation = (uint32_t)(5000000ull * t.denom / t.numer);
	p.constraint = (uint32_t)(10000000ull * t.denom / t.numer);
	kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p,
	    THREAD_TIME_CONSTRAINT_POLICY_COUNT);
	if (kr != KERN_SUCCESS)
		printf("hakios-fastrpc: priority: %s\n", mach_error_string(kr));
}

int main(int argc, char **argv)
{
	int secs = 120, start_wait = 0, map_wait = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--start-wait") && i + 1 < argc)
			start_wait = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--map-wait") && i + 1 < argc)
			map_wait = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--verbose"))
			fastrpc_verbose = 1;
		else
			secs = atoi(argv[i]);
	}
	struct hakios_fastrpc_info info;
	time_t start = time(NULL), last = start;
	uint8_t msg[256];

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (start_wait > 0) {
		stamp("waiting before anything");
		sleep((unsigned)start_wait);
	}
	signal(SIGINFO, want_report);
	at_once();
	fastrpc_preload();
	for (int i = 0; i < 1200; i++) {	/* the device is made once the DSP is up, after a boot job may start */
		fd = open("/dev/hakios-fastrpc", O_RDWR);
		if (fd >= 0 || errno != ENOENT)
			break;
		usleep(100000);
	}
	if (fd < 0) {
		printf("hakios-fastrpc: /dev/hakios-fastrpc: %s (boot-arg fastrpc=1, and the DSP up?)\n", strerror(errno));
		return errno == ENOENT ? 0 : 1;       /* 0: not on in this boot, and launchd leaves it at that */
	}
	for (int i = 0; i < 300; i++) {         /* the DSP opens its channel some seconds after it starts */
		if (ioctl(fd, HAKIOS_FASTRPC_INFO, &info)) {
			printf("hakios-fastrpc: no buffer: %s\n", strerror(errno));
			return 1;
		}
		if ((info.state & 3) == 3)
			break;
		usleep(100000);
	}
	printf("hakios-fastrpc: DSP address %llx, %u KiB, channel state %#x (%u intents of the DSP's)\n",
	       (unsigned long long)info.dsp_address, info.size >> 10, info.state & 0xff, info.state >> 8);
	if ((info.state & 3) != 3) {
		printf("hakios-fastrpc: the DSP's FastRPC channel is not open\n");
		return 1;
	}
	stamp("the buffer is mapped for the DSP");
	if (map_wait > 0) {
		sleep((unsigned)map_wait);
		stamp("attaching now");
	}
	buf_size = info.size;
	fastrpc_buffer(HAKIOS_FASTRPC_BASE, info.dsp_address);
	fastrpc_root(1);
	fastrpc_sensors(1);
	if (fastrpc_start(send_msg)) {
		printf("hakios-fastrpc: the attach could not be sent\n");
		return 1;
	}
	int asked = 0;
	while (secs == 0 || time(NULL) - start < secs) {
		if (!asked && fastrpc_serving()) {
			asked = 1;
			audio();
		}
		if (report_wanted) {
			audio();
			report();
		}
		ssize_t n = read(fd, msg, sizeof(msg));

		if (n > 0)
			fastrpc_rx(msg, (size_t)n);
		else if (n < 0 && errno != EAGAIN && errno != EINTR) {
			printf("hakios-fastrpc: read: %s\n", strerror(errno));
			break;
		}
		if (time(NULL) - last >= (time(NULL) - start < 60 ? 5 : 600)) {
			char b[256];

			last = time(NULL);
			fastrpc_status(b, sizeof(b));
			printf("hakios-fastrpc: %lds: %s\n", (long)(last - start), b);
		}
	}
	fastrpc_summary();
	return 1;		/* (only with a time limit, or the DSP gone: launchd starts it again) */
}
