/*
 * A vibration motor driven by a Texas Instruments DRV2624 (compatible "ti,drv2624", Google's
 * drivers/input/misc/drv2624.c): the Pixel 4a's. The feature "haptic-drv2624"; board/haptic.c hands
 * over to this file when the board lists it, with the same boot-arg haptic=N. Which pins the chip is
 * on is the board's haptic { } (the 4a: 46 data, 47 clock, 11 reset, all three in the SM7150 TLMM's
 * north tile, which is the SoC file's pins { }); the chip's registers and Android's values for them
 * are this driver's, from Android's live device tree and that driver's source:
 *
 *   I2C        address 0x5a, by hand (board/i2c_gpio.h), the two pins taken for each transaction and
 *              given back as they were found
 *   reset      high = running (the pin's default is output low; Android's driver: low 1 ms, then high)
 *   the motor  an LRA: rated voltage 0x6d, overdrive clamp 0xa1, 172 Hz (drive time), open-loop period
 *              for 155 Hz, sine shape, "smart loop" (the open-loop bit set), BEMF factor 0x96, voltage
 *              compensation 0x12, blanking 2, idiss 2
 *
 *   haptic=1   a look, reading only: the pins
 *   haptic=2   ... and the reset released, the chip's ID and registers read. Nothing is written to the chip.
 *   haptic=3   ... and Android's configuration written (every write read back). Nothing moves.
 *   haptic=4   ... and one pulse played (haptic_ms=N, default 40)
 *   haptic=5   ... configured as for 3, and the motor for Darwin until the run ends: what Darwin plays on
 *              its "Actuator" device (components/audio/audio_plugin.c) is written to /dev/hakios-haptic as
 *              samples of one channel; a waveform of Darwin's becomes a tap (haptic_tap_ms, default 16),
 *              one that goes on a vibration (until it ends, or HAPTIC_MAX_MS), and the strength follows
 *              how loud Darwin's waveform is, scaled by haptic_gain (percent of the chip's real-time
 *              playback range, default 45: full scale rattled the case).
 *
 * Limits, whatever asks: no pulse longer than HAPTIC_MAX_MS, the RTP amplitude never above 0x7f, and any
 * fault the chip reports (over-current, over-temperature, under-voltage), a write that does not read back
 * or a byte nobody acknowledges: the chip is put into reset and nothing more is done for the rest of the
 * run. At the run's end the chip goes back into reset.
 *
 * The 16.5 port's driver (devices/sunfish drivers/haptic/hakios.haptic_drv2624.c, run on the phone
 * 2026-11-09/10: chip ID 0x03, pulses and Darwin's taps felt), ported to this tree's board data.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

extern void HakiosHapticsReady(void);             /* iokit/Kernel/BoardHaptics.cpp */
extern void HakiosHapticsGone(void);

static vm_offset_t tlmm;
static uint32_t level;
static bool broken, released, leaving, serving;

HAKIOS_DEFINE_SAY(!leaving && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), leaving)   /* (spun on the way out) */

/* ---- pins ------------------------------------------------------------------------------------------ */

#define HAKIOS_TLMM             tlmm
#include "tlmm.h"

#define PIN_SDA                 (hakios_board()->haptic.sda)
#define PIN_SCL                 (hakios_board()->haptic.scl)
#define PIN_RESET               (hakios_board()->haptic.reset)

static void
show_pins(void)
{
	const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { PIN_SDA, "I2C data" }, { PIN_SCL, "I2C clock" }, { PIN_RESET, "reset" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		say("haptic: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pins[i].pin, pins[i].what, (cfg >> 2) & 15,
		    cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
	}
}

static void
reset_pin(bool high)
{
	wr(GPIO_IO(PIN_RESET), high ? 2 : 0);
	wr(GPIO_CFG(PIN_RESET), CFG_OUTPUT);
	released = high;
}

#include "i2c_gpio.h"

static struct i2c_gpio i2c_bus;

/*
 * The bus is shared with the speaker amplifiers (board/cs35l41.c: two CS35L41 at 0x40 and 0x41 on these same two pins, as
 * the 16.5 port found them): one transfer at a time, for this driver and for hakios_sunfish_i2c().
 */
static LCK_GRP_DECLARE(bus_lock_group, "hakios-sunfish-i2c");
static LCK_MTX_DECLARE(bus_lock, &bus_lock_group);

static bool bus_take(void);

/* One transfer on the motor's bus for another driver: tx written to address, then (with nr) nr bytes read back after a
 * repeated start. False when the bus is not at rest or the address does not answer. */
bool hakios_sunfish_i2c(uint8_t address, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
bool
hakios_sunfish_i2c(uint8_t address, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr)
{
	bool answered;

	lck_mtx_lock(&bus_lock);
	if (tlmm == 0) {
		tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);    /* (the motor's driver may not have run: haptic=0) */
	}
	if (i2c_bus.sda == 0 && i2c_bus.scl == 0) {
		i2c_bus.sda = PIN_SDA;
		i2c_bus.scl = PIN_SCL;
	}
	if (!bus_take()) {
		lck_mtx_unlock(&bus_lock);
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, (uint8_t)(address << 1));
	for (unsigned i = 0; answered && i < nt; i++) {
		answered = i2c_gpio_write(&i2c_bus, tx[i]);
	}
	if (answered && nr > 0) {
		i2c_gpio_start(&i2c_bus);
		answered = i2c_gpio_write(&i2c_bus, (uint8_t)(address << 1 | 1));
		for (unsigned i = 0; answered && i < nr; i++) {
			rx[i] = i2c_gpio_read(&i2c_bus, i + 1 < nr);
		}
	}
	i2c_gpio_stop(&i2c_bus);
	i2c_gpio_give_back(&i2c_bus);
	lck_mtx_unlock(&bus_lock);
	return answered;
}

static bool
bus_take(void)
{
	if (i2c_gpio_take(&i2c_bus)) {
		return true;
	}
	say("haptic: the I2C bus is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", PIN_SDA,
	    i2c_gpio_level(PIN_SDA), PIN_SCL, i2c_gpio_level(PIN_SCL));
	return false;
}

#define DRV_ADDRESS             0x5a

static bool
regs_read(uint8_t reg, uint8_t *values, unsigned count)
{
	bool answered;

	lck_mtx_lock(&bus_lock);
	if (!bus_take()) {
		lck_mtx_unlock(&bus_lock);
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, DRV_ADDRESS << 1) && i2c_gpio_write(&i2c_bus, reg);
	if (answered) {
		i2c_gpio_start(&i2c_bus);
		answered = i2c_gpio_write(&i2c_bus, DRV_ADDRESS << 1 | 1);
	}
	for (unsigned i = 0; answered && i < count; i++) {
		values[i] = i2c_gpio_read(&i2c_bus, i + 1 < count);
	}
	i2c_gpio_stop(&i2c_bus);
	i2c_gpio_give_back(&i2c_bus);
	lck_mtx_unlock(&bus_lock);
	return answered;
}

static bool
regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
	bool answered;

	lck_mtx_lock(&bus_lock);
	if (!bus_take()) {
		lck_mtx_unlock(&bus_lock);
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	answered = i2c_gpio_write(&i2c_bus, DRV_ADDRESS << 1) && i2c_gpio_write(&i2c_bus, reg);
	for (unsigned i = 0; answered && i < count; i++) {
		answered = i2c_gpio_write(&i2c_bus, values[i]);
	}
	i2c_gpio_stop(&i2c_bus);
	i2c_gpio_give_back(&i2c_bus);
	lck_mtx_unlock(&bus_lock);
	return answered;
}

/* ---- the chip -------------------------------------------------------------------------------------- */

#define R_ID            0x00
#define R_STATUS        0x01            /* [0] over-current, [1] over-temperature, [2] under-voltage, [3] done, [4] program error */
#define R_INT_ENABLE    0x02
#define R_MODE          0x07            /* [3:2] pin function (2: interrupt), [1:0] the mode (0: real-time playback) */
#define R_CONTROL1      0x08            /* [7] 1 = LRA, [6] 1 = open loop, [4] automatic braking */
#define R_GO            0x0c
#define R_CONTROL2      0x0d            /* [7] library (0: LRA), [5] interval (1: 1 ms) */
#define R_RTP_INPUT     0x0e            /* the amplitude of real-time playback */
#define R_RATED_VOLTAGE 0x1f
#define R_OD_CLAMP      0x20
#define R_CAL_COMP      0x21
#define R_CAL_BEMF      0x22
#define R_LOOP_CONTROL  0x23
#define R_DRIVE_TIME    0x27
#define R_BLK_IDISS     0x28
#define R_ZC_OD_TIME    0x29
#define R_LRA_OL_CTRL   0x2c
#define R_OL_PERIOD_H   0x2e
#define R_OL_PERIOD_L   0x2f

#define STATUS_FAULTS   0x07
#define HAPTIC_MAX_MS   1000
#define RTP_MAX         0x7f

static uint32_t haptic_gain = 45;       /* percent of RTP_MAX (1..100) */
static uint32_t haptic_tap_ms = 16;     /* a tap's length (5..50 ms) */

static void
give_up(const char *why)
{
	broken = true;
	say("haptic: %s: THE CHIP IS PUT INTO RESET (gpio%u low) and nothing more is done\n", why, PIN_RESET);
	if (tlmm != 0) {
		reset_pin(false);
	}
}

static bool
get(uint8_t reg, uint8_t *value)
{
	if (!regs_read(reg, value, 1)) {
		say("haptic: 0x%02x NOT READ\n", reg);
		return false;
	}
	return true;
}

static bool
put_masked(uint8_t reg, uint8_t value, uint8_t mask)
{
	uint8_t after = 0;

	if (broken) {
		return false;
	}
	if (!regs_write(reg, &value, 1)) {
		say("haptic: 0x%02x <- 0x%02x NOT ACKNOWLEDGED\n", reg, value);
		give_up("a write was not acknowledged");
		return false;
	}
	if (!regs_read(reg, &after, 1)) {
		give_up("a register could not be read back");
		return false;
	}
	say("haptic: 0x%02x <- 0x%02x, reads 0x%02x%s\n", reg, value, after, (after & mask) == (value & mask) ? "" : ": NOT AS WRITTEN");
	if ((after & mask) != (value & mask)) {
		give_up("a register did not read back as written");
		return false;
	}
	return true;
}

static bool
put(uint8_t reg, uint8_t value)
{
	return put_masked(reg, value, 0xff);
}

static bool
put_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t now = 0;

	if (!get(reg, &now)) {
		give_up("a register could not be read");
		return false;
	}
	return put_masked(reg, (uint8_t)((now & ~mask) | (value & mask)), mask);
}

/* the status flags (reading clears them): false, and the chip given up on, if one is a fault */
static bool
healthy(const char *when)
{
	uint8_t flags = 0;

	if (!get(R_STATUS, &flags)) {
		give_up("the status could not be read");
		return false;
	}
	if (flags & STATUS_FAULTS) {
		say("haptic: %s: the chip reports 0x%02x:%s%s%s\n", when, flags, flags & 0x01 ? " OVER-CURRENT" : "",
		    flags & 0x02 ? " OVER-TEMPERATURE" : "", flags & 0x04 ? " UNDER-VOLTAGE" : "");
		give_up("a fault");
		return false;
	}
	return true;
}

static void
show_registers(void)
{
	for (unsigned reg = 0; reg <= 0x30; reg++) {
		uint8_t value = 0;

		if (!regs_read((uint8_t)reg, &value, 1)) {
			say("haptic: 0x%02x NOT READ\n", reg);
			return;
		}
		say("haptic: 0x%02x = 0x%02x\n", reg, value);
	}
}

static bool
chip_answers(void)
{
	uint8_t id = 0xff;

	if (!regs_read(R_ID, &id, 1)) {
		return false;
	}
	say("haptic: the DRV2624 answers at 0x%02x: ID register 0x%02x\n", DRV_ADDRESS, id);
	return true;
}

/*
 * Google's dev_init_platform_data() with this phone's numbers: LRA, open loop ("smart loop"), automatic braking, rated voltage
 * 0x6d, overdrive clamp 0xa1, drive time for 172 Hz (5 * (1000 - 172) / 172 = 24), open-loop period for 155 Hz
 * (1e9 / (24615 * 155) = 262 = 0x106), sine shape, voltage compensation 0x12, BEMF factor 0x96, BEMF gain 0, brake factor 0,
 * blanking 2, idiss 2, zero-crossing time 0, a 1 ms interval.
 */
static bool
configure(void)
{
	return put_bits(R_MODE, 0x0f, 0x08) &&                  /* real-time playback, the pin as the interrupt */
	       put_bits(R_CONTROL1, 0xd0, 0xd0) &&              /* LRA, open loop, automatic braking */
	       put_bits(R_CONTROL2, 0xa0, 0x20) &&              /* the LRA library, a 1 ms interval */
	       put(R_RATED_VOLTAGE, 0x6d) && put(R_OD_CLAMP, 0xa1) &&
	       put_bits(R_DRIVE_TIME, 0x9f, 24) &&
	       put_bits(R_OL_PERIOD_H, 0x03, 0x01) && put(R_OL_PERIOD_L, 0x06) &&
	       put_bits(R_LRA_OL_CTRL, 0x01, 0x01) &&
	       put(R_CAL_COMP, 0x12) && put(R_CAL_BEMF, 0x96) &&
	       put_bits(R_LOOP_CONTROL, 0x73, 0x00) &&
	       put_bits(R_BLK_IDISS, 0xff, 0x22) &&
	       put_bits(R_ZC_OD_TIME, 0x03, 0x00) &&
	       put(R_INT_ENABLE, 0x00);
}

/* ---- playing: real-time playback ------------------------------------------------------------------- */

static bool
motor_on(uint8_t amplitude)
{
	uint8_t go = 0x01;

	if (amplitude > RTP_MAX) {
		amplitude = RTP_MAX;
	}
	if (!regs_write(R_RTP_INPUT, &amplitude, 1) || !regs_write(R_GO, &go, 1)) {
		give_up("the start was not acknowledged");
		return false;
	}
	return true;
}

static bool
motor_off(void)
{
	uint8_t zero = 0;

	/* the amplitude to zero first (a stop with automatic braking can ring on), then GO */
	if (!regs_write(R_RTP_INPUT, &zero, 1) || !regs_write(R_GO, &zero, 1)) {
		give_up("it does not stop");
		return false;
	}
	return true;
}

static bool
play_pulse(unsigned ms)
{
	uint8_t amp = (uint8_t)((RTP_MAX * haptic_gain) / 100);

	if (amp == 0) {
		amp = 1;
	}
	if (ms < 5 || ms > HAPTIC_MAX_MS) {
		ms = 40;
	}
	say("haptic: a pulse of %u ms at amplitude 0x%02x\n", ms, amp);
	if (!motor_on(amp)) {
		return false;
	}
	wait_ms(ms);
	if (!motor_off()) {
		return false;
	}
	wait_ms(20);
	return healthy("after the pulse");
}

/* ---- haptic=5: the motor for Darwin ------------------------------------------------------------------- */

#define ACTIVE_US               30000           /* a write that was not silence counts for this long */
#define SILENT_BELOW            256             /* of 32768: samples no larger are silence */
#define TAP_US                  60000           /* longer than this, and it is a vibration, not a tap */
#define SETTLE_US               8000            /* how long Darwin's waveform is listened to before a tap: its loudness */
#define FOLLOW_US               20000           /* how often a vibration's strength follows Darwin's */
#define TOLD_EVENTS             24              /* the first so many taps and vibrations are each said */

static volatile uint64_t heard_us;              /* when the last write that was not silence came */
static volatile uint64_t quiet_us;              /* when the last write that was silence came */
static volatile uint64_t onset_us;              /* when Darwin's last waveform began */
static volatile uint32_t heard_peak;            /* the largest sample of that waveform, or since the service last looked */
static uint64_t written_frames;
static unsigned taps, loops, capped;

/* From the audio server's I/O thread: never waits. */
static int
haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);
		uint32_t peak = 0;

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
		}
		written_frames += (uint64_t)bytes / 2;
		if (peak > SILENT_BELOW) {
			uint64_t now = now_us();

			if (heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US) {
				onset_us = now;
				heard_peak = 0;
			}
			heard_us = now;
			if (peak > heard_peak) {
				heard_peak = peak;
			}
		} else {
			quiet_us = now_us();
		}
	}
	return error;
}

static int
haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw haptic_cdevsw = {
	.d_open = haptic_open, .d_close = haptic_open, .d_read = eno_rdwrt, .d_write = haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* how strong to play what Darwin plays: from 3/8 of haptic_gain for the softest to all of it from a third of full scale */
static uint8_t
amplitude_for(uint32_t peak)
{
	uint32_t top = (RTP_MAX * haptic_gain) / 100, low, third = 32767 / 3;

	top = top == 0 ? 1 : top;
	low = top * 3 / 8;
	low = low == 0 ? 1 : low;
	return (uint8_t)(peak >= third ? top : low + (top - low) * peak / third);
}

#define TAP_PLAY_US     ((uint64_t)haptic_tap_ms * 1000)

static void
serve(void)
{
	enum { IDLE, TAP, LOOP, REST } state = IDLE;
	uint64_t since = 0, rest_until = 0, last_look = 0, tap_onset = 0, followed = 0;
	uint8_t playing = 0;
	int major = cdevsw_add(-1, &haptic_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-haptic") == NULL) {
		say("haptic: /dev/hakios-haptic cannot be made\n");
		return;
	}
	say("haptic: THE MOTOR PLAYS WHAT DARWIN PLAYS ON ITS ACTUATOR (/dev/hakios-haptic) from here on, until the run ends\n");
	serving = true;
	HakiosHapticsReady();           /* the service Darwin's haptic server waits for (iokit/Kernel/BoardHaptics.cpp) */
	while (!broken) {
		uint64_t now = now_us();
		bool active = heard_us != 0 && now - heard_us < ACTIVE_US;
		uint32_t peak = heard_peak;
		uint8_t amp = amplitude_for(peak);

		switch (state) {
		case IDLE:
			if (active && onset_us != tap_onset && now - onset_us >= SETTLE_US) {
				if (!motor_on(amp)) {
					break;
				}
				state = TAP;
				since = now;
				tap_onset = onset_us;
				playing = amp;
				taps++;
				if (taps + loops <= TOLD_EVENTS) {
					say("haptic: tap %u at %llu us (Darwin's waveform began at %llu): peaks at %u of 32768: amplitude 0x%02x\n",
					    taps, now, onset_us, peak, amp);
				}
			}
			break;
		case TAP:
			if (active && quiet_us < tap_onset && now - since > TAP_US) {
				/* Darwin goes on playing: a vibration */
				state = LOOP;
				since = followed = now;
				heard_peak = 0;
				loops++;
				if (taps + loops <= TOLD_EVENTS) {
					say("haptic: vibration %u: Darwin goes on playing (peak %u): the motor goes on, %u ms at most\n", loops,
					    peak, HAPTIC_MAX_MS);
				}
			} else if (now - since >= TAP_PLAY_US && !(active && quiet_us < tap_onset)) {
				if (motor_off()) {
					state = IDLE;
				}
			}
			break;
		case LOOP:
			if (active && now - followed >= FOLLOW_US) {
				followed = now;
				heard_peak = 0;
				if (peak != 0 && (amp > playing + 8 || amp + 8 < playing)) {
					if (!motor_on(amp)) {
						break;
					}
					playing = amp;
				}
			}
			if (!active || now - since > HAPTIC_MAX_MS * 1000ull) {
				bool cut = now - since > HAPTIC_MAX_MS * 1000ull;

				if (cut) {
					capped++;
					rest_until = now + HAPTIC_MAX_MS * 1000ull;
				}
				if (motor_off()) {
					state = rest_until > now ? REST : IDLE;
					if (taps + loops <= TOLD_EVENTS + 1) {
						say("haptic: vibration %u: %s after %llu ms\n", loops,
						    cut ? "CUT at the limit" : "Darwin stopped, and so does the motor", (now - since) / 1000);
					}
				}
			}
			break;
		case REST:
			if (now >= rest_until) {
				state = IDLE;
			}
			break;
		}
		if (state != IDLE && state != REST && now - last_look > 50000) {
			last_look = now;
			if (!healthy("while playing")) {
				break;
			}
		}
		wait_ms(4);
	}
	HakiosHapticsGone();
	say("haptic: the motor is given up on (%u taps and %u vibrations played, %u cut at %u ms)\n", taps, loops, capped,
	    HAPTIC_MAX_MS);
}

static void
haptic_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool configured;

	if (tlmm == 0) {
		tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
	}
	say("haptic: DRV2624, level %u: %s\n", level, level == 1 ? "a look, reading only" : level == 2 ? "the reset released, "
	    "registers read" : level == 3 ? "the chip configured, nothing played" : level == 4 ? "one pulse played" :
	    "the motor for Darwin");
	show_pins();
	if (level >= 2 && !((rd(GPIO_CFG(PIN_RESET)) & CFG_OUTPUT) && (rd(GPIO_IO(PIN_RESET)) & 2))) {
		/* (Android's driver: the pin low 1 ms, then high, and the chip ready for I2C 1 ms later) */
		say("haptic: the reset is released: gpio%u low for 2 ms, then high\n", PIN_RESET);
		reset_pin(false);
		wait_ms(2);
		reset_pin(true);
		wait_ms(5);
	} else if (level >= 2) {
		released = true;
	}
	if (level >= 2 && !chip_answers()) {
		give_up("the chip does not answer");
	} else if (level >= 2) {
		show_registers();
		configured = level >= 3 && configure() && healthy("configured");
		if (configured && level == 4) {
			uint32_t ms = 40;

			PE_parse_boot_argn("haptic_ms", &ms, sizeof(ms));
			(void)play_pulse(ms);
		} else if (configured && level == 5) {
			serve();
		} else if (level >= 3 && !broken) {
			give_up("the chip is not configured");
		}
	}
	say("haptic: done\n");
	thread_terminate(current_thread());
}

/* board/haptic.c, for a board that lists "haptic-drv2624": LEVEL is haptic=N (1..5), the board's pins checked there */
void hakios_haptic_drv2624_init(uint32_t level_asked);
void
hakios_haptic_drv2624_init(uint32_t level_asked)
{
	thread_t thread;

	level = level_asked > 5 ? 5 : level_asked;
	i2c_bus.sda = PIN_SDA;
	i2c_bus.scl = PIN_SCL;
	(void)PE_parse_boot_argn("haptic_gain", &haptic_gain, sizeof(haptic_gain));
	haptic_gain = haptic_gain == 0 ? 1 : haptic_gain > 100 ? 100 : haptic_gain;
	(void)PE_parse_boot_argn("haptic_tap_ms", &haptic_tap_ms, sizeof(haptic_tap_ms));
	haptic_tap_ms = haptic_tap_ms < 5 ? 5 : haptic_tap_ms > 50 ? 50 : haptic_tap_ms;
	if (kernel_thread_start(haptic_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out: the chip back into reset, if it was let out. */
void hakios_haptic_drv2624_quiesce(void);
void
hakios_haptic_drv2624_quiesce(void)
{
	if (released && tlmm != 0) {
		leaving = true;
		reset_pin(false);
		if (serving) {
			say("haptic: at the run's end: %u taps and %u vibrations played (%u cut at %u ms), from %llu frames Darwin "
			    "wrote; the chip is held in reset\n", taps, loops, capped, HAPTIC_MAX_MS, written_frames);
		}
	}
}
