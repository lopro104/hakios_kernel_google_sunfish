/*
 * hakios-sensors: the Pixel 4a's sensors read from the audio DSP (SEE, QMI service 400) on HakiOS. The client is
 * Yofuness/ios-sunfish's phone/sensors (MIT, LICENSE.ios-sunfish; ios-redfin's sensor.c under it, LICENSE.redfin), run as
 * their adspboot runs it; this file gives it the kernel's /dev/hakios-qrtr (boot-arg sns=2): one QMI message per write
 * and per read, from and to client ports 0x40-0x47. The sensors' DSP process must be attached and served first
 * (hakios-fastrpc, boot-arg fastrpc=1).
 *
 *   hakios-sensors --sns-list
 *   hakios-sensors --sns-stream accel [--sns-rate HZ] [--sns-secs N]
 *   (the rest of sns_run.h's options; --sns-delay S, default 10, waits after the service is found)
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include "sns_run.h"
#include "sns_link.h"

struct hakios_qrtr_hdr {
	uint32_t lport, node, port, length;
};
struct hakios_qrtr_lookup {
	uint32_t service, instance, node, port;
};
#define HAKIOS_QRTR_LOOKUP      _IOWR('Q', 1, struct hakios_qrtr_lookup)

static int fd = -1;
static uint8_t buf[sizeof(struct hakios_qrtr_hdr) + RQRTR_MAX];

static int q_send(uint32_t lport, uint32_t node, uint32_t port, const void *data, size_t len)
{
	struct hakios_qrtr_hdr h = { lport, node, port, (uint32_t)len };

	if (len > 1024)
		return -1;
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), data, len);
	for (int tries = 0; tries < 500; tries++) {
		if (write(fd, buf, sizeof(h) + len) == (ssize_t)(sizeof(h) + len))
			return 0;
		if (errno != EAGAIN)
			break;
		usleep(1000);
	}
	return -1;
}

static int q_pump(void)
{
	ssize_t n = read(fd, buf, sizeof(buf));
	struct hakios_qrtr_hdr h;

	if (n < (ssize_t)sizeof(h))
		return n < 0 && errno != EAGAIN && errno != EINTR ? -1 : 0;
	memcpy(&h, buf, sizeof(h));
	sns_link_push(h.lport, h.node, h.port, buf + sizeof(h), h.length);
	return 1;
}

static const struct sns_link_ops ops = { q_send, q_pump };

/*
 * The main loop's wait: a read that blocks until the DSP's next message (or the driver's one second without any, then
 * EAGAIN), instead of a 2 ms sleep between non-blocking reads -- 500 wakeups a second whatever came in, 6 % of a core
 * with the phone at rest (ptop, 12-08), where the streams themselves are 15-100 messages a second. Nothing in
 * sns_tick() needs a finer clock than its messages or half a second (orient_repost, add_missing). The request/answer
 * exchanges (sns_link's pump) keep the descriptor non-blocking: only this one read is made blocking.
 */
static int q_pump_wait(void)
{
	const int flags = fcntl(fd, F_GETFL);
	int r;

	if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
		if (flags >= 0)
			(void)fcntl(fd, F_SETFL, flags);	/* XNU keeps a refused flag: put it back, or every read blocks */
		usleep(2000);
		return 0;
	}
	r = q_pump();
	fcntl(fd, F_SETFL, flags);
	return r;
}

/* One run of the client: 0 when this boot has no sensors (no /dev/hakios-qrtr: sns=2 not given), 1 when it ended. */
static int run(void)
{
	struct hakios_qrtr_lookup l = { 400, 0, 0, 0 };
	time_t start;

	for (int i = 0; i < 120; i++) {	/* the device is made once the DSP is up, after a boot job may start */
		fd = open("/dev/hakios-qrtr", O_RDWR | O_NONBLOCK);
		if (fd >= 0 || errno != ENOENT)
			break;
		sleep(1);
	}
	if (fd < 0) {
		printf("hakios-sensors: /dev/hakios-qrtr: %s (boot-arg sns=2?)\n", strerror(errno));
		return errno == ENOENT ? 0 : 1;       /* 0: not on in this boot */
	}
	/* the sensors' DSP process comes up when hakios-fastrpc has attached it: minutes into a boot, never a reason to stop */
	for (int i = 0; ioctl(fd, HAKIOS_QRTR_LOOKUP, &l); i++) {
		if (i == 60)
			printf("hakios-sensors: the DSP has not announced service 400 in 60 s: still waiting\n");
		sleep(i < 60 ? 1 : 5);
	}
	printf("hakios-sensors: service 400 at %u:%u\n", l.node, l.port);
	sns_service(l.node, l.port);
	start = time(NULL);
	while (sns_wanted() && !sns_done()) {
		const int r = q_pump();

		if (r == 0)
			q_pump_wait();
		else if (r < 0)
			usleep(2000);
		sns_tick(&ops);
		if (time(NULL) - start > 3600)
			break;
	}
	sns_summary();
	return 1;		/* given up or the run over: started again (main) */
}

/*
 * The motion mode (--hakios-orient) is what iOS's orientation and CoreMotion stand on for the whole boot, and nothing
 * else starts it again: rc.jobs runs it once, in the background. So this process stays as the run's parent, starts
 * the run again whenever it ends, and says once each time how it ended (the run itself stops after an hour, and a
 * signal leaves no line of its own). The kernel keeps hw.sensors.hid at 1 across the gap, so backboardd's services stay.
 * The other modes (--sns-list, --sns-stream) are one run.
 */
int main(int argc, char **argv)
{
	int motion = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--hakios-orient"))
			motion = 1;
		if (sns_opt(argc, argv, &i) != 1) {
			fprintf(stderr, "hakios-sensors: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (!motion)
		return run();
	for (unsigned runs = 1;; runs++) {
		int status = 0;
		pid_t pid = fork();

		if (pid == 0)
			_exit(run());
		if (pid < 0) {
			printf("hakios-sensors: fork: %s\n", strerror(errno));
			sleep(10);
			continue;
		}
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
			return 0;               /* no sensors in this boot */
		if (WIFSIGNALED(status))
			printf("hakios-sensors: run %u killed by signal %d: started again in 5 s\n", runs, WTERMSIG(status));
		else
			printf("hakios-sensors: run %u ended (%d): started again in 5 s\n", runs, WEXITSTATUS(status));
		sleep(5);
	}
}
