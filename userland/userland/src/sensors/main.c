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
#include <sys/ioctl.h>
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
		return n < 0 && errno != EAGAIN ? -1 : 0;
	memcpy(&h, buf, sizeof(h));
	sns_link_push(h.lport, h.node, h.port, buf + sizeof(h), h.length);
	return 1;
}

static const struct sns_link_ops ops = { q_send, q_pump };

int main(int argc, char **argv)
{
	struct hakios_qrtr_lookup l = { 400, 0, 0, 0 };
	time_t start;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++)
		if (sns_opt(argc, argv, &i) != 1) {
			fprintf(stderr, "hakios-sensors: unknown option %s\n", argv[i]);
			return 2;
		}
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
	for (int i = 0; ioctl(fd, HAKIOS_QRTR_LOOKUP, &l); i++) {
		if (i == 60) {
			printf("hakios-sensors: the DSP never announced service 400\n");
			return 1;
		}
		sleep(1);
	}
	printf("hakios-sensors: service 400 at %u:%u\n", l.node, l.port);
	sns_service(l.node, l.port);
	start = time(NULL);
	while (sns_wanted() && !sns_done()) {
		if (q_pump() <= 0)
			usleep(2000);
		sns_tick(&ops);
		if (time(NULL) - start > 3600)
			break;
	}
	sns_summary();
	return 1;		/* given up or the run over: launchd starts it again */
}
