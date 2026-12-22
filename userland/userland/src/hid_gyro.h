/*
 * The gyroscope's rates, given to Darwin's motion stack the way an iPhone's motion processor gives them.
 *
 * The kernel reads the phone's gyroscope with its accelerometer (drivers/board/imu.c, sensors=2) and says the rates in
 * the same sample as the accelerometer's milli-g: hw.sensors.sample is "NUMBER TIME X Y Z GX GY GZ" for a read that has
 * them, the last three in milli-rad/s on Darwin's axes, and the five of before for one that has not; hw.sensors.gyro
 * says 1 while the samples carry them. On an iPhone the rates come from the motion processor as events of a HID service
 * of its own, beside its accelerometer's: Apple's usage page 0xff00, usage 0x09 (gyroscope), built in. locationd's
 * gyroscope client opens that service, tells it how often it wants rates ("ReportInterval", microseconds, as the
 * accelerometer's) and takes from it events of type 20 (gyroscope) whose x, y and z are degrees per second.
 *
 * So backboardd's library (src/inject26.c; src/inject.c on the main Darwin 26/27 image) makes that service as a third
 * one beside the orientation's and the accelerometer's (hid_orientation.h, hid_motion.h) and sends each sample's rates
 * through it:
 *
 *   the event      of type 20, made by IOHIDEventCreateGyroEvent, x y z in degrees per second (GYRO_DEGREES, from the
 *                  milli-rad/s) on the axes the kernel already gives them on, Darwin's motion APIs' own: +x right, +y up,
 *                  +z out of the screen, a turn counter-clockwise about an axis, seen from its + end, positive (the
 *                  right-hand rule: a phone flat on a table, turned to the left, reads +z). Its motion type left at 0,
 *                  a plain sample. Built in.
 *   its time       the time the kernel read the chip, the accelerometer's sample's own
 *   when, how often  as the accelerometer's samples (hid_motion.h: motion_feed_take()), by what this service was last
 *                  asked: each sample once, at least the interval asked between two, none while 0, every one while
 *                  nobody has asked -- and never more than the kernel reads, about 10 a second. A sample without
 *                  rates is not sent: there is nothing in it to send.
 *
 * The numbers -- the usage and the event -- are those the OnePlus Nord 2 port of iOS read out of locationd of iOS 16.7;
 * the axes are what that port gave its sensor hub's gyroscope to iOS in: Android's, with Android's signs, which for a
 * rate are Darwin's (only the accelerometer's sign differs between the two). The unit is not: that port sent radians, and
 * so did we until 12-22. iOS 27.3's CoreMotion gave an app CMGyroData 1/57 of the turn that the compass's field and
 * gravity made on the same phone (fit over a minute of turning by hand: factor 53 to 58, axes the same): it takes the
 * event for degrees. The fusion then all but ignored the gyroscope, and the Compass's dial crept after the magnetometer.
 * After the idea of the OnePlus Nord 2 port's piece 0760 (frxncyyy/ios-denniz); nothing of its code is here.
 *
 * The service is made only once the kernel says it follows the sensor for Darwin, gives the samples to the motion
 * stack and they carry the gyroscope's rates (hw.sensors.hid, hw.sensors.motion and hw.sensors.gyro 1: sensors=2, none
 * of orientation_hid=0, motion_hid=0, gyro_hid=0, and a gyroscope the kernel has seen answer). A gyroscope that never
 * answers -- not there, powered down, reading zeros or the same rates each time -- gets no service: hw.sensors.gyro is
 * waited for as hw.sensors.hid is (ORIENTATION_WAIT_S) and then given up. Once any of the three says 0 (the gyroscope
 * held stuck, the chip lost, the run's end) the looking stops and the service falls silent. The call that makes the
 * events is looked up by name, not linked: a Darwin without IOHIDEventCreateGyroEvent gets no gyroscope service and a
 * line that says so.
 *
 * Included right after hid_motion.h, whose feed, kernel numbers and service declarations it uses, and compiled with the
 * input part by workbench/backboard_input_test.c and backboard_input16_test.c.
 */
#ifndef HAKIOS_HID_GYRO_H
#define HAKIOS_HID_GYRO_H

#define HID_USAGE_GYRO                  0x09
#define HID_EVENT_GYRO                  20      /* kIOHIDEventTypeGyro */

typedef IOHIDEventRef (*gyro_event_fn)(CFAllocatorRef allocator, uint64_t time, double x, double y, double z, uint32_t options);

static gyro_event_fn gyro_event_create;

/* One sample's rates as the kernel says them (hw.sensors.sample). */
struct gyro_sample {
	uint32_t number;                /* the sample's number */
	uint64_t time;                  /* mach_absolute_time when it was read */
	int mrad[3];                    /* x y z, milli-rad/s on Darwin's axes */
};

/* The kernel's latest sample, if it carries the gyroscope's rates. False: it could not be read, or has no rates. */
static bool
gyro_kernel_sample(struct gyro_sample *s)
{
	char text[128];
	size_t size = sizeof(text) - 1;
	unsigned long long time;
	int mg[3];

	if (sysctlbyname("hw.sensors.sample", text, &size, NULL, 0) != 0) {
		return false;
	}
	text[size < sizeof(text) ? size : sizeof(text) - 1] = '\0';
	if (sscanf(text, "%u %llu %d %d %d %d %d %d", &s->number, &time, &mg[0], &mg[1], &mg[2], &s->mrad[0], &s->mrad[1],
	    &s->mrad[2]) != 8) {
		return false;
	}
	s->time = time;
	return true;
}

#define GYRO_DEGREES(mrad)      ((mrad) * (180.0 / 3.14159265358979323846 / 1000.0))    /* degrees per second */

/* A sample's rates sent through SERVICE as a gyroscope event, dated when they were read. False: no event could be made. */
static bool
gyro_send(IOHIDServiceClientRef service, const struct gyro_sample *s)
{
	IOHIDEventRef event = gyro_event_create(NULL, s->time, GYRO_DEGREES(s->mrad[0]), GYRO_DEGREES(s->mrad[1]),
	    GYRO_DEGREES(s->mrad[2]), 0);

	if (event == NULL) {
		return false;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	CFRelease(event);
	return true;
}

/* Whether the kernel still gives the gyroscope's rates to Darwin's motion stack (hw.sensors.hid, .motion and .gyro). */
static bool
gyro_for_darwin(void)
{
	return motion_for_darwin() && orientation_kernel_number("hw.sensors.gyro") == 1;
}

/*
 * The gyroscope's own thread: waits for the kernel to say it follows the sensor for Darwin and gives the motion stack
 * the gyroscope's rates, makes the service, then sends each sample's rates it is asked for, looking every
 * MOTION_LOOK_MS until the kernel says no more.
 */
static void *
gyro_thread(void *client)
{
	static mach_timebase_info_data_t base;
	struct motion_feed feed = { 0 };
	struct gyro_sample sample;
	struct service *kept = NULL;
	IOHIDServiceClientRef service;
	long long said = -2;            /* the "ReportInterval" last said in the log */
	unsigned sent = 0;
	bool failed = false;
	int waited = 0;

	pthread_setname_np("hakios gyro");
	mach_timebase_info(&base);
	while (orientation_kernel_number("hw.sensors.hid") != 1) {
		if (++waited > ORIENTATION_WAIT_S) {
			say("hakios: gyro: the kernel does not follow the sensor for Darwin (hw.sensors.hid; sensors=2): no gyroscope "
			    "service\n");
			return NULL;
		}
		sleep(1);
	}
	if (orientation_kernel_number("hw.sensors.motion") != 1) {
		say("hakios: gyro: the samples are not for Darwin's motion stack (hw.sensors.motion; motion_hid=0): no gyroscope "
		    "service\n");
		return NULL;
	}
	/*
	 * (a board fed from userland streams its gyroscope only once a client asks for it -- through this very service,
	 * hid_motion.h's motion_want_tell() -- so its rates are not waited for: the service is made now)
	 */
	for (waited = 0; orientation_kernel_number("hw.sensors.fed") != 1 && orientation_kernel_number("hw.sensors.gyro") != 1;
	    sleep(1)) {
		if (++waited > ORIENTATION_WAIT_S || !motion_for_darwin()) {
			say("hakios: gyro: the kernel gives no gyroscope's rates (hw.sensors.gyro; gyro_hid=0, or a gyroscope that does "
			    "not answer): no gyroscope service\n");
			return NULL;
		}
	}
	gyro_event_create = (gyro_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateGyroEvent");
	if (gyro_event_create == NULL) {
		say("hakios: gyro: this Darwin's IOKit has no IOHIDEventCreateGyroEvent: no gyroscope service\n");
		return NULL;
	}
	service = make_service_kept((IOHIDEventSystemClientRef)client, "HakiOS gyroscope", HID_PAGE_APPLE_VENDOR, HID_USAGE_GYRO,
	    false, &kept);
	say("hakios: gyro: service %p (page %#x, usage %#x), at most every %d ms\n", (void *)service, HID_PAGE_APPLE_VENDOR,
	    HID_USAGE_GYRO, MOTION_KERNEL_MS);
	if (service == NULL) {
		return NULL;
	}
	motion_route_set(MOTION_WANT_GYRO, service, kept);
	motion_want_tell(MOTION_WANT_GYRO, kept->report_interval);
	while (gyro_for_darwin() || (motion_for_darwin() && orientation_kernel_number("hw.sensors.fed") == 1)) {
		long long asked = kept->report_interval;

		if (asked != said) {
			motion_want_tell(MOTION_WANT_GYRO, asked);
			say("hakios: gyro: asked for rates every %lld us (%s)\n", asked, motion_interval(asked) == 0 ? "none" :
			    motion_interval(asked) < 0 ? "not configured: every sample read" :
			    motion_interval(asked) <= MOTION_KERNEL_MS * 1000 ? "every sample read: the kernel reads no more often" :
			    "one at least that long after the last");
			said = asked;
		}
		if (!motion_ring_on && motion_interval(asked) != 0 && gyro_kernel_sample(&sample) &&
		    motion_feed_take(&feed, sample.number, sample.time * base.numer / base.denom / 1000, asked)) {
			if (gyro_send(service, &sample)) {
				if (sent++ == 0) {
					say("hakios: gyro: the first rates sent: %d %d %d milli-rad/s\n", sample.mrad[0], sample.mrad[1],
					    sample.mrad[2]);
				}
			} else if (!failed) {
				say("hakios: gyro: no event could be made for a sample's rates\n");
				failed = true;
			}
		}
		look_rest(MOTION_LOOK_MS, !motion_ring_on && motion_interval(asked) != 0);
	}
	say("hakios: gyro: the kernel no longer gives the gyroscope's rates (%u sent): the service falls silent\n", sent);
	return NULL;
}

/* ---- every sample, from a board fed from userland ---------------------------------------------------- */

/* hakios-sensors' sample (sensors/motion.h): Android's frame and units, the DSP's time (its QTimer: mach time here) */
struct motion_ring_sample {
	uint32_t type, flags;
	uint64_t ts_mach;
	float v[4];
};
#define MOTION_RING_ACCEL       13      /* m/s^2, +g on z face up */
#define MOTION_RING_GYRO        20      /* rad/s */
#define MOTION_RING_COMPASS     21      /* uT */
#define MOTION_RING_PRESSURE    31      /* hPa */

/* What takes the other samples, once its services are made (hid_environment.h: one reader for all of them) */
static void (*volatile motion_ring_other)(const struct motion_ring_sample *m);

/*
 * Whether a sample at TIME_US goes to a service last asked ASKED: none while nothing is wanted, every one while
 * nobody has said, else not one sooner than three quarters of the interval after the last sent (the source is
 * already paced to the fastest client: this only thins it for a slower one).
 */
static inline bool
motion_ring_take(struct motion_feed *f, uint64_t time_us, long long asked)
{
	long long interval = motion_interval(asked);

	if (interval == 0) {
		return false;
	}
	if (interval > 0 && f->sent && time_us - f->sent_us < (uint64_t)(interval * 3 / 4)) {
		return false;
	}
	f->sent = true;
	f->sent_us = time_us;
	return true;
}

/*
 * A sample's time is the DSP's, made mach time by hakios-sensors (sensors/sns_run.c qtimer_to_mach; before that it was
 * a fifth of the uptime behind, and CoreMotion dropped every event). Any start the two clocks do not share is taken
 * out here as well: each time is moved by the smallest difference seen between when a sample was read and its own
 * time, so the DSP's spacing is kept and no event is stamped later than it was read.
 *
 * Each sensor has its own, and it may grow by 1/64 of the time passed: the Pixel 4a's compass (LIS2MDL) gets its times
 * from a period the DSP measures, and once that measurement stops (20.400 ms on, 20.45 to 20.62 ms in fact) they fall
 * 0.3 to 1.1 % behind for good, seconds within minutes.
 */
struct motion_ring_clock {
	bool have;
	int64_t offset;
	uint64_t ts, sent;              /* the last sample's own time, and the one it was given */
};
#define MOTION_RING_CLOCK_SLIP  64

static uint64_t
motion_ring_time(struct motion_ring_clock *c, uint64_t ts, uint64_t now)
{
	int64_t d = (int64_t)(now - ts);
	uint64_t t;

	if (c->have && ts > c->ts) {
		c->offset += (int64_t)((ts - c->ts) / MOTION_RING_CLOCK_SLIP);
	}
	if (!c->have || d < c->offset) {
		c->offset = d;
	}
	t = ts + (uint64_t)c->offset;
	if (c->have && t <= c->sent) {
		t = c->sent + 1;        /* (a sensor's times never go back) */
	}
	c->have = true;
	c->ts = ts;
	c->sent = t;
	return t;
}

/* One sample read from the device to its service, converted as the kernel's feed is (sensors/sns_run.c feed_kernel). */
static void
motion_ring_route(const struct motion_ring_sample *m, const mach_timebase_info_data_t *base)
{
	int index = m->type == MOTION_RING_ACCEL ? MOTION_WANT_ACCEL : m->type == MOTION_RING_GYRO ? MOTION_WANT_GYRO : -1;
	struct motion_route *r = index < 0 ? NULL : &motion_routes[index];
	IOHIDServiceClientRef service = r == NULL ? NULL : __atomic_load_n(&r->service, __ATOMIC_ACQUIRE);

	if (service == NULL ||
	    !motion_ring_take(&r->feed, m->ts_mach * base->numer / base->denom / 1000, r->kept->report_interval)) {
		return;
	}
	if (index == MOTION_WANT_ACCEL) {
		struct motion_sample a = { .number = 1, .time = m->ts_mach };

		for (int i = 0; i < 3; i++) {
			a.mg[i] = (int)(-m->v[i] * 1000.0f / 9.80665f);
		}
		(void)motion_send(service, &a);
	} else {
		struct gyro_sample g = { .number = 1, .time = m->ts_mach };

		for (int i = 0; i < 3; i++) {
			g.mrad[i] = (int)(m->v[i] * 1000.0f);
		}
		(void)gyro_send(service, &g);
	}
}

/*
 * One sample read at NOW, its time put right before it goes to its service, whichever sensor it is from: iOS turns the
 * compass's field by the gyroscope's motion between their times, and with the compass's times as they came (0.9 to 3.1 s
 * behind the gyroscope's) it took the difference for the gyroscope's zero error, up to 14 degrees/s.
 */
static void
motion_ring_sample_take(struct motion_ring_sample *m, uint64_t now, const mach_timebase_info_data_t *base)
{
	static struct motion_ring_clock clocks[4];
	static int said_offset;
	static uint64_t first_now;
	bool inertial = m->type == MOTION_RING_ACCEL || m->type == MOTION_RING_GYRO;

	if (inertial || m->type == MOTION_RING_COMPASS || m->type == MOTION_RING_PRESSURE) {
		uint64_t dsp = m->ts_mach;

		m->ts_mach = motion_ring_time(&clocks[m->type == MOTION_RING_ACCEL ? 0 : m->type == MOTION_RING_GYRO ? 1 :
		    m->type == MOTION_RING_COMPASS ? 2 : 3], dsp, now);
		if (said_offset < 2 && (said_offset == 0 || now - first_now > 10ULL * 1000000000ULL * base->denom /
		    base->numer)) {
			say("hakios: motion: %s: the DSP's time %lld us behind, a sample %lld us late\n",
			    said_offset == 0 ? "first sample" : "after 10 s", (long long)(m->ts_mach - dsp) *
			    (long long)base->numer / base->denom / 1000, (long long)(now - m->ts_mach) *
			    (long long)base->numer / base->denom / 1000);
			first_now = said_offset++ == 0 ? now : first_now;
		}
	}
	if (inertial) {
		motion_ring_route(m, base);
	} else if (motion_ring_other != NULL) {
		motion_ring_other(m);
	}
}

/*
 * The reader: on a board fed from userland (hw.sensors.fed 1, once hakios-sensors has started), the device's samples
 * as they come -- a read waits up to a second for one -- to the accelerometer's and gyroscope's services. What came
 * before it started is dropped first; reports of another length (SNS_DEVMOTION's) are not ours.
 */
static void *
motion_ring_thread(void *unused)
{
	static mach_timebase_info_data_t base;
	unsigned char b[104];
	int fd, flags, waited = 0;

	(void)unused;
	pthread_setname_np("hakios motion ring");
	mach_timebase_info(&base);
	while (orientation_kernel_number("hw.sensors.fed") != 1) {
		if (++waited > 600) {
			return NULL;            /* (a board whose samples the kernel reads itself: the threads look, as ever) */
		}
		sleep(1);
	}
	fd = open(MOTION_WANT_DEVICE, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		say("hakios: motion: %s: %s: the samples are looked at every %d ms\n", MOTION_WANT_DEVICE, strerror(errno),
		    MOTION_LOOK_MS);
		return NULL;
	}
	while (read(fd, b, sizeof(b)) > 0) {
		;                       /* (what nobody was reading) */
	}
	flags = fcntl(fd, F_GETFL);
	if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
		say("hakios: motion: %s: no blocking reads (%s): the samples are looked at every %d ms\n", MOTION_WANT_DEVICE,
		    strerror(errno), MOTION_LOOK_MS);
		close(fd);
		return NULL;
	}
	motion_ring_on = true;
	say("hakios: motion: every sample from %s, as it comes\n", MOTION_WANT_DEVICE);
	for (;;) {
		ssize_t n = read(fd, b, sizeof(b));
		struct motion_ring_sample m;

		if (n == (ssize_t)sizeof(m)) {
			memcpy(&m, b, sizeof(m));
			motion_ring_sample_take(&m, mach_absolute_time(), &base);
		} else if (n < 0 && errno != EAGAIN && errno != EINTR) {
			sleep(1);
		}
	}
	return NULL;
}

/* From the input thread, beside motion_start(): the gyroscope's thread, if this kernel can say anything to it. */
static void
gyro_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (orientation_kernel_number("hw.sensors.gyro") < 0) {
		return;                 /* (a kernel without the motion sensor's driver, or from before it said this) */
	}
	if (pthread_create(&thread, NULL, gyro_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, motion_ring_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

#endif /* HAKIOS_HID_GYRO_H */
