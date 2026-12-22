/*
 * The compass (magnetometer), the barometer and the proximity sensor, given to Darwin as an iPhone's motion processor
 * gives them: a HID service each, beside the accelerometer's and the gyroscope's (hid_motion.h, hid_gyro.h).
 *
 *   the compass    Apple's usage page 0xff00, usage 0x0a; events of type 21, the field in microtesla on the device's axes
 *                  (+x right, +y up, +z out of the screen: Android's are the same)
 *   the barometer  the sensor page 0x20, usage 0x31 (atmospheric pressure); events of type 31, in kilopascal
 *
 *   the proximity  Apple's page, usage 0x08; events of type 14, near or far, while a client has set its "DetectionMode" (a
 *                  call: the screen goes out at the ear; the pocket detection). Made last, after the accelerometer's:
 *                  CoreMotion's orientation code starts with it in SpringBoard, and with no orientation service (this
 *                  board has none, hid_orientation.h) called a NULL there: coremotion_fix.h. Boot-arg prox_hid=0: not made.
 *
 * For a board whose samples come from userland (hw.sensors.fed 1: the Pixel 4a's audio DSP, read by hakios-sensors):
 * the samples are read from /dev/hakios-motion as they come, and what each service is asked for goes back through it
 * (motion_want_tell), so the DSP runs them only while somebody wants them. The usages and events are those of
 * IOHIDFamily's published headers, as the 16.5 port of this phone used them (Yofuness/ios-sunfish).
 *
 * Included after hid_gyro.h, whose waits and helpers it uses.
 */
#ifndef HAKIOS_HID_ENVIRONMENT_H
#define HAKIOS_HID_ENVIRONMENT_H

#define HID_USAGE_PRESSURE              0x31

/* hakios-sensors' sample (sensors/motion.h) */
struct environment_sample {
	uint32_t type, flags;
	uint64_t time;                  /* mach time */
	float v[4];
};
#define ENVIRONMENT_COMPASS             21
#define ENVIRONMENT_PRESSURE            31
#define ENVIRONMENT_PROXIMITY           14
#define ENVIRONMENT_SERVICES            3

typedef IOHIDEventRef (*pressure_event_fn)(CFAllocatorRef allocator, uint64_t time, double level, uint32_t sequence,
    uint32_t options);

static struct environment_service {
	const char *name;
	uint32_t type;                  /* the samples' */
	int page, usage, want;          /* want: the index in sensors/motion.h */
	IOHIDServiceClientRef service;
	struct service *kept;
	struct motion_feed feed;
	unsigned sent;
} environment[ENVIRONMENT_SERVICES] = {
	{ .name = "HakiOS compass", .type = ENVIRONMENT_COMPASS, .page = HID_PAGE_APPLE_VENDOR, .usage = HID_USAGE_COMPASS, .want = 4 },
	{ .name = "HakiOS barometer", .type = ENVIRONMENT_PRESSURE, .page = HID_PAGE_SENSOR, .usage = HID_USAGE_PRESSURE, .want = 5 },
	{ .name = "HakiOS proximity sensor", .type = ENVIRONMENT_PROXIMITY, .page = HID_PAGE_APPLE_VENDOR, .usage = HID_USAGE_PROXIMITY,
	    .want = 3 },
};
static pressure_event_fn pressure_event_create;

/* Whether a sample read at TIME_US goes to a service last asked ASKED: hakios-sensors paces the DSP by it already. */
static inline bool
environment_take(struct motion_feed *f, uint64_t time_us, long long asked)
{
	long long interval = motion_interval(asked);

	if (interval <= 0 || (f->sent && time_us - f->sent_us < (uint64_t)interval * 3 / 4)) {
		return false;
	}
	f->sent = true;
	f->sent_us = time_us;
	return true;
}

static void
environment_send(struct environment_service *s, const struct environment_sample *m)
{
	uint64_t now = mach_absolute_time(), time = m->time <= now ? m->time : now;
	IOHIDEventRef event;

	if (!environment_take(&s->feed, micros(time), s->kept->report_interval)) {
		return;
	}
	event = s->type == ENVIRONMENT_COMPASS ? IOHIDEventCreateCompassEvent(NULL, time, m->v[0], m->v[1], m->v[2], 0) :
	    pressure_event_create(NULL, time, m->v[0], s->sent, 0);
	if (event == NULL) {
		return;
	}
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(s->service, event);
	CFRelease(event);
	if (s->sent++ == 0) {
		say("hakios: %s: the first sample sent: %d %d %d (thousandths)\n", s->name, (int)(m->v[0] * 1000),
		    (int)(m->v[1] * 1000), (int)(m->v[2] * 1000));
	}
}

/* Near or far, when it changes and when a client switches the detection on (it wants the state at once: far until said). */
static pthread_mutex_t proximity_lock = PTHREAD_MUTEX_INITIALIZER;

static void
proximity_send(struct environment_service *s, int near, bool again)
{
	static int last = -1;
	IOHIDEventRef event;

	pthread_mutex_lock(&proximity_lock);
	near = near < 0 ? (last > 0) : near;
	if (s->kept->detection_mode > 0 && (again || near != last)) {
		if (near != last && s->sent++ < 40) {
			say("hakios: %s: %s\n", s->name, near ? "near" : "far");
		}
		last = near;
		event = IOHIDEventCreateProximtyEvent(NULL, mach_absolute_time(), near ? PROXIMITY_NEAR : 0, 0);
		if (event != NULL) {
			IOHIDVirtualServiceClientDispatchEvent(s->service, event);
			keep_last(s->kept, event);
		}
	}
	pthread_mutex_unlock(&proximity_lock);
}

/* What the services are asked for, told to hakios-sensors when it changes. */
static void *
environment_want_thread(__unused void *unused)
{
	long long said[ENVIRONMENT_SERVICES] = { -2, -2, -2 };
	int modes = 0;

	pthread_setname_np("hakios sensors asked");
	for (;;) {
		for (int i = 0; i < ENVIRONMENT_SERVICES; i++) {
			struct environment_service *s = &environment[i];
			long long asked;

			if (s->service == NULL) {
				continue;
			}
			asked = s->type != ENVIRONMENT_PROXIMITY ? s->kept->report_interval : s->kept->detection_mode > 0 ? 100000 : 0;
			if (s->type == ENVIRONMENT_PROXIMITY && s->kept->modes != modes) {
				modes = s->kept->modes;
				proximity_send(s, -1, true);
			}
			if (asked != said[i]) {
				motion_want_tell(environment[i].want, asked);
				say("hakios: %s: asked for a sample every %lld us\n", environment[i].name, asked);
				said[i] = asked;
			}
		}
		usleep(250000);
	}
	return NULL;
}

static void *
environment_thread(void *client)
{
	unsigned char b[104];
	const void *key = CFSTR("Placement"), *top = number(1);       /* the proximity's: at the top of the display */
	CFDictionaryRef placement = CFDictionaryCreate(NULL, &key, &top, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	pthread_t thread;
	int fd, waited = 0;

	pthread_setname_np("hakios environment");
	while (orientation_kernel_number("hw.sensors.hid") != 1 || orientation_kernel_number("hw.sensors.fed") != 1) {
		if (++waited > ORIENTATION_WAIT_S) {
			return NULL;            /* (no sensors, or a chip the kernel reads itself: neither of the two there) */
		}
		sleep(1);
	}
	pressure_event_create = (pressure_event_fn)dlsym(RTLD_DEFAULT, "IOHIDEventCreateAtmosphericPressureEvent");
	if (pressure_event_create == NULL ||
	    (fd = open(MOTION_WANT_DEVICE, O_RDONLY | O_CLOEXEC)) < 0) {
		say("hakios: compass and barometer: this Darwin's IOKit cannot make the barometer's events, or no %s: no services\n",
		    MOTION_WANT_DEVICE);
		return NULL;
	}
	(void)sysctlbyname("kern.bootargs", arguments, &size, NULL, 0);
	for (int i = 0; i < ENVIRONMENT_SERVICES; i++) {
		struct environment_service *s = &environment[i];
		bool proximity = s->type == ENVIRONMENT_PROXIMITY;

		if (proximity && strstr(arguments, "prox_hid=0") != NULL) {
			continue;
		}
		for (int tenths = 0; proximity && !motion_service_there; tenths++) {
			if (tenths == 600) {
				say("hakios: %s: no accelerometer service: not made\n", s->name);
				break;
			}
			usleep(100000);
		}
		if (proximity && !motion_service_there) {
			continue;
		}
		s->service = make_service_ours((IOHIDEventSystemClientRef)client, s->name, s->page, s->usage, false,
		    proximity ? placement : NULL, &s->kept);
		say("hakios: %s: service %p (page %#x, usage %#x)\n", s->name, (void *)s->service, s->page, s->usage);
	}
	if (pthread_create(&thread, NULL, environment_want_thread, NULL) == 0) {
		pthread_detach(thread);
	}
	for (;;) {
		struct environment_sample m;
		ssize_t n = read(fd, b, sizeof(b));     /* (waits up to a second for one) */

		if (n < 0 && errno != EAGAIN && errno != EINTR) {
			say("hakios: compass and barometer: %s: %s: over\n", MOTION_WANT_DEVICE, strerror(errno));
			close(fd);
			return NULL;
		}
		if (n != (ssize_t)sizeof(m)) {
			continue;
		}
		memcpy(&m, b, sizeof(m));
		for (int i = 0; i < ENVIRONMENT_SERVICES; i++) {
			if (environment[i].type != m.type || environment[i].service == NULL) {
				continue;
			}
			if (m.type == ENVIRONMENT_PROXIMITY) {
				proximity_send(&environment[i], m.v[0] != 0, false);
			} else {
				environment_send(&environment[i], &m);
			}
		}
	}
}

/* From the input thread, beside gyro_start(). */
static void
environment_start(IOHIDEventSystemClientRef client)
{
	pthread_t thread;

	if (orientation_kernel_number("hw.sensors.fed") >= 0 &&
	    pthread_create(&thread, NULL, environment_thread, (void *)client) == 0) {
		pthread_detach(thread);
	}
}

#endif /* HAKIOS_HID_ENVIRONMENT_H */
