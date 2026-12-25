/*
 * The 3.5 mm jack of the Pixel 4a: a WCD937x codec on two SoundWire buses of the audio subsystem ("LPASS").
 *
 *   the TX bus (master 0x62ed0000, behind the TX macro 0x62ec0000)   the codec's registers, its plug detector ("MBHC")
 *   the RX bus (master 0x62ef0000, behind the RX macro 0x62ee0000)   the samples for the headphones
 *
 * Where the numbers are from: the phone's live device tree (tx-macro, rx-macro, wcd937x-codec, lpi_pinctrl) and the vendor's open
 * kernel, techpack/audio (soc/swr-mstr-ctrl.c, asoc/codecs/bolero/tx-macro.c, asoc/codecs/wcd937x, asoc/codecs/wcd-mbhc-*.c,
 * asoc/sm6150.c). The order of the steps, the read ids and the flush after an unanswered read follow HakiOS's mic.c with
 * davinci's WCD937x part (enesuzun2002, github.com/enesuzun2002/hakios), which has the same codec.
 *
 * The blocks answer only with LPASS's vote for its macros (AFE block 3; block 2, which the I2S ports use, is the AV timer: the
 * RX macro read with that one alone was an SError on 2026-11-27) and their own clocks: hakios_lpass_macros() in sm7150_adsp.c
 * asks the DSP for them, and nothing here is touched unless it said yes.
 *
 * boot-arg jack=1 (the default; 0 off): from when the sound runs until the end the detector is watched, and while a plug is in the
 * sound goes to it (level 5, below); jack_check=0 ends that until the next start or jack_check=5. Darwin is told of the plug (HAKIOS_AUDIO_WAIT_JACK)
 * once the headphones play, and before they stop. jack_darwin=0: Darwin is never told, and only its sound moves. The volume here is jack_volume, the most there is; while
 * Darwin's route is the headphones theirs is under that, else its speaker's (which only the speaker's amplifiers have) is.
 *
 * By hand (with jack=0, or after jack_check=0): sysctl kern.hakios.jack_check=N
 *   1   the TX bus up, the codec out of reset, its ID read; all undone
 *   2   ... and the plug detector watched for kern.hakios.jack_secs (60): kern.hakios.jack is 0 empty, 1 headphones, 2 headset
 *   3   the RX macro's registers read and the RX bus up, the codec's second device looked for; all undone. No sound.
 *   4   as 2, and while a plug is in, the sound goes to it instead of the speaker: first two seconds of a tone, left then right, then
 *       Darwin's. kern.hakios.jack_volume is the headphones' digital volume in dB (-14; Android's is -10).
 *   6   the bus's clock stopped with the plug's interrupt armed, four times for up to 3 s: doze_check()
 *   5   the automatic one again, after jack_check=0 (for Darwin the two are a plug pulled and put back)
 * What a run found: kern.hakios.jack_log.
 *
 * The way of the samples: the DSP's stream -> AFE port 0xb030 (RX_CDC_DMA_RX_0) -> the RX macro's inputs RX0 and RX1 -> its two
 * interpolators (volume, compander, class H) -> the RX bus's ports 1 (samples), 2 (class H) and 3 (compander) -> the codec's two
 * DACs and amplifiers. Everything as Android's mixer path "headphones" sets it (CLS_H_LOHIFI, both companders on). At 48 kHz the RX
 * macro runs on the TX macro's clock (bolero_mclk_mux_tbl); its own 22.5792 MHz one is for 44.1 kHz and is not used.
 */
#include <sys/param.h>
#include <stdarg.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/audio.h>
#include "board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t);

SYSCTL_DECL(_kern_hakios);

/* sm7150_adsp.c: bit 0 the TX macro's clocks, bit 1 the RX macro's own, bit 2 Darwin's stream to the headphones' port; 0 all given back */
extern bool hakios_lpass_macros(uint32_t which);
extern volatile uint32_t hakios_jack_tone;      /* sm7150_adsp.c: periods (10 ms) of the test tone still to play, the first half left */
extern int hakios_rpmh_vreg_set(const char *res, unsigned mv);  /* sm7150_rpmh.c */
extern int hakios_rpmh_vreg_off(const char *res);

#define TX_MACRO_PA     0x62ec0000ul
#define TX_SWR_PA       0x62ed0000ul
#define RX_MACRO_PA     0x62ee0000ul
#define RX_SWR_PA       0x62ef0000ul
#define LPI_PINS_PA     0x62b40000ul    /* gpio n at + 0x1000 * n: configuration, + 4 direction */
#define SLEW_PA         0x62b6f000ul

#define PIN_RESET       24
#define TX_ID           0x01170223u
#define RX_ID           0x01170224u

static char jack_log[8192];
static uint32_t jack_log_used;
static uint32_t jack_secs = 60;
static int jack_state = -1;
static uint32_t jack_running;           /* one run at a time */
/*
 * Set by ear with the user on 2026-12-24. VirtualAudio takes up to 32 dB off here, the rest of its curve (3.7 dB a step below 45 %)
 * off the samples. With -20 and all of the 32, 20 % was silent.
 */
static int jack_volume = -14;
static int jack_slope = 50;             /* percent: how much of what Darwin takes off the loudest is taken off here */
static volatile bool jack_stop;
static bool lax;                        /* the headphones' steps: what does not read back is said, not a stop */
static bool broken;                     /* something did not read back: no more steps, only the way back */

static void __printflike(1, 2)
say(const char *format, ...)
{
	char line[200];
	va_list args;
	uint32_t length;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	printf("jack: %s\n", line);
	length = (uint32_t)strlen(line);
	if (jack_log_used + length + 2 > sizeof(jack_log)) {
		jack_log_used = 0;                      /* full: from the beginning again */
	}
	if (jack_log_used + length + 2 <= sizeof(jack_log)) {
		memcpy(jack_log + jack_log_used, line, length);
		jack_log[jack_log_used + length] = '\n';
		jack_log_used += length + 1;
		jack_log[jack_log_used] = 0;
	}
}

static void
wait_us(uint32_t us)
{
	if (us < 1000) {
		delay(us);
	} else {
		assert_wait_timeout((event_t)&jack_running, THREAD_UNINT, us, NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static uint32_t
rd(vm_offset_t at)
{
	uint32_t value = *(volatile uint32_t *)at;

	__asm__ volatile ("dsb sy" ::: "memory");
	return value;
}

static void
wr(vm_offset_t at, uint32_t value)
{
	*(volatile uint32_t *)at = value;
	__asm__ volatile ("dsb sy" ::: "memory");
}

/* `mask' of a register set to `value'; what does not read back is said and ends the steps */
static bool
bits(vm_offset_t at, uint32_t mask, uint32_t value, const char *what)
{
	uint32_t before, after;

	if (broken) {
		return false;
	}
	before = rd(at);
	wr(at, (before & ~mask) | (value & mask));
	after = rd(at);
	if ((after & mask) != (value & mask)) {
		say("%s: %#x written over %#x, but it reads %#x: %s", what, value, before, after, lax ? "going on" : "stopping");
		broken = !lax;
	}
	return !broken;
}

/* ---- the pins ---- */

struct pin { uint8_t gpio, function; };
static const struct pin tx_pins[] = { { 18, 2 }, { 19, 3 }, { 20, 2 } };        /* clock, data 1, data 2 */
static const struct pin rx_pins[] = { { 21, 2 }, { 22, 2 }, { 23, 2 } };        /* clock, data 1 and 2 */
static vm_offset_t lpi, slew;
static struct { uint32_t cfg, dir; bool taken; } pin_before[32];

#define PIN_CFG(pull, function, ma)     ((uint32_t)(pull) | (uint32_t)(function) << 2 | ((uint32_t)(ma) / 2 - 1) << 6)
#define PIN_MASK        0x3ffu
#define PIN_HIGH        0x200u
#define PIN_OUTPUT      0x2u
#define BUS_HOLD        2

static void
pin_take(uint32_t gpio)
{
	vm_offset_t at = lpi + 0x1000ul * gpio;

	if (!pin_before[gpio].taken) {
		pin_before[gpio].cfg = rd(at);
		pin_before[gpio].dir = rd(at + 4);
		pin_before[gpio].taken = true;
	}
}

static bool
pins_up(const struct pin *pins, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		vm_offset_t at = lpi + 0x1000ul * pins[i].gpio;

		pin_take(pins[i].gpio);
		say("LPASS gpio%u was %#x, direction %#x", pins[i].gpio, pin_before[pins[i].gpio].cfg, pin_before[pins[i].gpio].dir);
		if (!bits(at, PIN_MASK, PIN_CFG(BUS_HOLD, pins[i].function, 8), "a SoundWire pin") ||
		    !bits(at + 4, PIN_OUTPUT, 0, "a SoundWire pin's direction")) {
			return false;
		}
	}
	return true;
}

static void
pins_back(void)
{
	/* the codec into reset first, whatever its pin was: it is not left half set up */
	if (pin_before[PIN_RESET].taken) {
		vm_offset_t at = lpi + 0x1000ul * PIN_RESET;

		wr(at, rd(at) & ~PIN_HIGH);
		wait_us(30);
	}
	for (uint32_t gpio = 0; gpio < 32; gpio++) {
		if (pin_before[gpio].taken) {
			wr(lpi + 0x1000ul * gpio, pin_before[gpio].cfg);
			wr(lpi + 0x1000ul * gpio + 4, pin_before[gpio].dir);
			pin_before[gpio].taken = false;
		}
	}
}

/* low for 20 us, then high (wcd937x_reset()); the level goes in before the pin becomes an output */
static bool
codec_out_of_reset(void)
{
	vm_offset_t at = lpi + 0x1000ul * PIN_RESET;
	uint32_t cfg = PIN_CFG(0, 2, 16);

	pin_take(PIN_RESET);
	say("the codec's reset (LPASS gpio24) was %#x, direction %#x", pin_before[PIN_RESET].cfg, pin_before[PIN_RESET].dir);
	if (!bits(at, PIN_MASK, cfg, "the codec's reset, low") || !bits(at + 4, PIN_OUTPUT, PIN_OUTPUT, "the codec's reset, an output")) {
		return false;
	}
	wait_us(30);
	if (!bits(at, PIN_MASK, cfg | PIN_HIGH, "the codec's reset, high")) {
		return false;
	}
	wait_us(30);
	return true;
}

/* ---- a SoundWire master behind its macro ---- */

struct bus {
	const char *name;
	uint64_t macro_pa, swr_pa;
	uint32_t clocks;                /* the macro's MCLK_CONTROL; + 4 FS_CNT_CONTROL, + 8 SWR_CONTROL */
	uint32_t id;                    /* the codec's device on it */
	vm_offset_t macro, swr;
	bool up;
	uint8_t device, read_id, write_id;
};

static struct bus tx_bus = { .name = "TX", .macro_pa = TX_MACRO_PA, .swr_pa = TX_SWR_PA, .clocks = 0x000, .id = TX_ID };
static struct bus rx_bus = { .name = "RX", .macro_pa = RX_MACRO_PA, .swr_pa = RX_SWR_PA, .clocks = 0x100, .id = RX_ID };

#define SWR_VERSION     0x0000
#define SWR_CFG         0x0004
#define SWR_RESET       0x0008
#define SWR_STATUS      0x0014
#define SWR_INT_STATUS  0x0200
#define SWR_INT_EN      0x0204
#define SWR_INT_CLEAR   0x0208
#define SWR_INT_EN_CPU1 0x0210
#define SWR_WR_CMD      0x0300
#define SWR_RD_CMD      0x0304
#define SWR_FIFO_CMD    0x0308
#define SWR_FIFO_STATUS 0x030c
#define SWR_FIFO_CFG    0x0314
#define SWR_RD_FIFO     0x0318
#define SWR_ENUM_CFG    0x0500
#define SWR_DEV_ID_1(m) (0x0530 + 8 * (m))
#define SWR_DEV_ID_2(m) (0x0534 + 8 * (m))
#define SWR_FRAME       0x101c
#define SWR_BUS_CTRL    0x1044
#define SWR_MCP_CFG     0x1048
#define SWR_SLAVES      0x1090
#define SWR_INT_MASK    0x1fdfdu

static bool
bus_up(struct bus *b)
{
	vm_offset_t clk;
	uint32_t status = 0, ssp = 9600000 * 2 / (50 * 2 * 4000);

	if (b->macro == 0) {
		b->macro = ml_io_map(b->macro_pa, 0x1000);
		b->swr = ml_io_map(b->swr_pa, 0x2000);
	}
	if (b->macro == 0 || b->swr == 0) {
		say("the %s bus could not be mapped", b->name);
		return false;
	}
	clk = b->macro + b->clocks;
	b->up = true;
	/* the macro's own clocks, then the bus's with its first reset (tx_macro_mclk_enable(), tx_macro_swrm_clock(); the RX ones alike) */
	if (b == &tx_bus) {
		wr(b->macro + 0x90, 1);         /* FREQ_MCLK: 9.6 MHz (reads 0 whatever is written) */
	} else {
		say("the RX macro reads: MCLK_CONTROL %#x, FS_CNT_CONTROL %#x, SWR_CONTROL %#x", rd(clk), rd(clk + 4), rd(clk + 8));
	}
	if (!bits(clk, 1, 1, "the macro's MCLK_CONTROL") || (b == &rx_bus && !bits(clk, 2, 2, "the RX macro's MCLK_CONTROL, second bit")) || !bits(clk + 4, 1, 1, "the macro's FS_CNT_CONTROL") ||
	    !bits(clk + 8, 2, 2, "the macro's SWR_CONTROL, reset") || !bits(clk + 8, 1, 1, "the macro's SWR_CONTROL, clock") ||
	    !bits(clk + 8, 2, 0, "the macro's SWR_CONTROL, reset over")) {
		return false;
	}
	if (!(b == &tx_bus ? pins_up(tx_pins, 3) : pins_up(rx_pins, 3))) {
		return false;
	}
	say("the %s SoundWire master's version is %#x", b->name, rd(b->swr + SWR_VERSION));
	/* swrm_runtime_resume(), swrm_master_init() */
	wr(b->swr + SWR_RESET, 1);
	wr(b->swr + SWR_RESET, 1);
	wr(b->swr + SWR_BUS_CTRL, 1);
	wr(b->swr + SWR_FRAME, 1u << 3 | (ssp - 1) << 16);      /* 50 rows, 2 columns */
	wr(b->swr + SWR_ENUM_CFG, 1);
	wr(b->swr + SWR_MCP_CFG, (rd(b->swr + SWR_MCP_CFG) & ~0x3e0000u) | 0x1fu << 17);
	wr(b->swr + SWR_FIFO_CFG, 3);
	wr(b->swr + SWR_BUS_CTRL, 2);
	wr(b->swr + SWR_CFG, 2);
	wr(b->swr + SWR_INT_CLEAR, 0xffffffffu);
	wr(b->swr + SWR_INT_CLEAR, 0);
	/* (its interrupt lines are not used: everything is polled) */
	wr(b->swr + SWR_INT_EN, 0);
	wr(b->swr + SWR_INT_EN_CPU1, 0);
	wr(b->swr + SWR_CFG, 3);
	for (int i = 0; i < 100 && !((status = rd(b->swr + SWR_STATUS)) & 1); i++) {
		wait_us(500);
	}
	say("the %s bus %s (status %#x)", b->name, status & 1 ? "IS UP" : "did not come up", status);
	if (!(status & 1)) {
		return false;
	}
	if (rd(b->swr + SWR_VERSION) >= 0x01050001u) {
		wr(b->swr + SWR_FIFO_CFG, rd(b->swr + SWR_FIFO_CFG) | 0x80000000u);     /* go on after a command nobody took */
	}
	return true;
}

static void
bus_down(struct bus *b)
{
	vm_offset_t clk = b->macro + b->clocks;

	if (!b->up) {
		return;
	}
	wr(b->swr + SWR_CFG, 0);
	wr(b->swr + SWR_RESET, 1);
	wr(clk + 8, rd(clk + 8) & ~1u);
	wr(clk + 4, rd(clk + 4) & ~1u);
	wr(clk, rd(clk) & ~1u);
	b->up = false;
	b->device = 0;
}

/* the codec's device on the bus: its number there, 0 if it does not show up in 200 ms */
static bool
bus_find(struct bus *b)
{
	for (int waited = 0; waited < 200; waited++) {
		uint32_t slaves = rd(b->swr + SWR_SLAVES);

		for (uint8_t d = 1; d <= 11; d++) {
			uint32_t low = rd(b->swr + SWR_DEV_ID_1(d)), state = slaves >> (2 * d) & 3;

			if (low == b->id && (state == 1 || state == 2)) {
				say("THE CODEC IS ON THE %s BUS: device %u, ID %#x %#x, after %d ms", b->name, d,
				    rd(b->swr + SWR_DEV_ID_2(d)) & 0xffff, low, waited);
				b->device = d;
				return true;
			}
		}
		wait_us(1000);
	}
	say("the codec does not show up on the %s bus: slaves %#x, device 1 is %#x %#x, interrupts %#x", b->name, rd(b->swr + SWR_SLAVES),
	    rd(b->swr + SWR_DEV_ID_2(1)), rd(b->swr + SWR_DEV_ID_1(1)), rd(b->swr + SWR_INT_STATUS));
	return false;
}

static void
bus_flush(struct bus *b)
{
	uint32_t status = rd(b->swr + SWR_INT_STATUS);

	wr(b->swr + SWR_FIFO_CMD, 1);
	wr(b->swr + SWR_INT_CLEAR, status & SWR_INT_MASK);
	wr(b->swr + SWR_INT_CLEAR, 0);
}

/* a register of the codec's read; ids run 1 to 14, so that an empty FIFO's 0 is no answer */
static bool
bus_read(struct bus *b, uint16_t reg, uint8_t *value)
{
	uint32_t command, answer = 0;

	b->read_id = b->read_id < 14 ? b->read_id + 1 : 1;
	command = reg | (uint32_t)b->read_id << 16 | (uint32_t)b->device << 20 | 1u << 24;
	wr(b->swr + SWR_RD_CMD, command);
	delay(250);
	for (int tries = 0; tries < 6; tries++) {
		answer = rd(b->swr + SWR_RD_FIFO);
		if ((answer >> 8 & 0xf) == b->read_id) {
			*value = (uint8_t)answer;
			return true;
		}
		wait_us(500);
		if (tries == 3) {
			bus_flush(b);
			wr(b->swr + SWR_RD_CMD, command);
			delay(250);
		}
	}
	say("register %#x was not answered (last %#x, FIFO %#x, interrupts %#x, slaves %#x)", reg, answer, rd(b->swr + SWR_FIFO_STATUS),
	    rd(b->swr + SWR_INT_STATUS), rd(b->swr + SWR_SLAVES));
	bus_flush(b);
	return false;
}

static void
bus_write(struct bus *b, uint16_t reg, uint8_t value)
{
	for (int i = 0; i < 20 && (rd(b->swr + SWR_FIFO_STATUS) >> 8 & 0x1f) >= 16; i++) {
		wait_us(500);
	}
	b->write_id = b->write_id < 14 ? b->write_id + 1 : 0;
	wr(b->swr + SWR_WR_CMD, reg | (uint32_t)b->write_id << 16 | (uint32_t)b->device << 20 | (uint32_t)value << 24);
	delay(155);
}

/* ---- the codec ---- */

static bool
codec_bits(uint16_t reg, uint8_t mask, uint8_t value)
{
	uint8_t before = 0, after = 0;

	if (broken || !bus_read(&tx_bus, reg, &before)) {
		broken = true;
		return false;
	}
	if ((before & mask) == (value & mask)) {
		return true;
	}
	bus_write(&tx_bus, reg, (uint8_t)((before & ~mask) | (value & mask)));
	if (!bus_read(&tx_bus, reg, &after)) {
		broken = true;
	} else if ((after & mask) != (value & mask)) {
		say("the codec's %#x: %#x written over %#x, but it reads %#x: %s", reg, value, before, after, lax ? "going on" : "stopping");
		broken = !lax;
	}
	return !broken;
}

struct set { uint16_t reg; uint8_t mask, value; uint8_t ms; };

static bool
codec_sets(const struct set *sets, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (!codec_bits(sets[i].reg, sets[i].mask, sets[i].value)) {
			return false;
		}
		if (sets[i].ms != 0) {
			wait_us(sets[i].ms * 1000u);
		}
	}
	return true;
}

/* wcd937x_bind(), wcd937x_set_micbias_data(), wcd937x_init_reg() */
static const struct set codec_init[] = {
	{ 0x3474, 0xff, 0x00 }, { 0x3475, 0xff, 0x00 }, { 0x3476, 0xff, 0x00 }, /* interrupts as edges */
	{ 0x3022, 0x3f, 16 }, { 0x3023, 0x3f, 34 }, { 0x3025, 0x3f, 16 },       /* the microphone supplies: 1.8 V, 2.7 V (the jack's), 1.8 V */
	{ 0x3103, 0x0e, 0x0e }, { 0x3103, 0x80, 0x80, 1 }, { 0x3103, 0x40, 0x40, 1 },
	{ 0x312a, 0x10, 0x00 }, { 0x3029, 0xf0, 0x80 }, { 0x3001, 0x80, 0x80 }, { 0x3001, 0x40, 0x40, 10 }, { 0x3001, 0x40, 0x00 },
	{ 0x30ce, 0xff, 0x3a }, { 0x30b6, 0x0f, 0x02 }, { 0x30e2, 0xff, 0xd9 },
	{ 0x306b, 0xff, 0xfa }, { 0x306e, 0xff, 0xfa }, { 0x3071, 0xff, 0xfa },
};

/* ---- the plug detector ---- */

#define MBHC_MECH       0x3014
#define MBHC_ELECT      0x3015
#define MBHC_RESULT     0x3019
#define MBHC_CTL_1      0x3120
#define MBHC_CTL_2      0x3121
#define MBHC_DEBOUNCE   0x3122
#define MBHC_ADC        0x3126
#define MICB2           0x3023
#define MICB2_RAMP      0x3024

/* wcd_mbhc_initialise() with this board's settings: hphl-swh and gnd-swh 1, no USB-C, 1.7 V headset limit */
static const struct set mbhc_init[] = {
	{ 0x31b1, 0x1f, 0x08 },                                 /* pull-up on the switch: 2 uA */
	{ MBHC_MECH, 0x10, 0x10 }, { MBHC_MECH, 0x08, 0x08 }, { MBHC_MECH, 0x01, 0x01 }, { MBHC_MECH, 0x04, 0x04 },
	{ MBHC_MECH, 0x80, 0x80 },                              /* detection on */
	{ MBHC_DEBOUNCE, 0x0f, 0x0a }, { MBHC_CTL_1, 0x03, 0x02 },
	{ MICB2_RAMP, 0x1c, 0x0c }, { MICB2_RAMP, 0x80, 0x80 },
	{ MBHC_ELECT, 0x01, 0x01 }, { MBHC_CTL_1, 0x80, 0x80 }, { MBHC_CTL_2, 0x03, 0x03 },
};

/* the voltage on the plug's microphone ring with the jack's microphone supply on (wcd_measure_adc_continuous()), mV; -1 on a failure */
static int
mbhc_measure(void)
{
	static const struct set on[] = {
		{ 0x3409, 0xe0, 0xe0 }, { 0x3408, 0x10, 0x10 }, { 0x306f, 0x01, 0x01 }, { MICB2, 0xc0, 0x40, 20 },
		{ MBHC_ELECT, 0x06, 0x00 }, { MBHC_CTL_1, 0x10, 0x10 }, { MBHC_CTL_1, 0x08, 0x00 }, { MBHC_ELECT, 0x80, 0x00 },
		{ MBHC_CTL_2, 0x70, 0x10 }, { MBHC_ELECT, 0x80, 0x80 }, { MBHC_CTL_1, 0x08, 0x08, 10 },
	};
	static const struct set off[] = { { MBHC_CTL_1, 0x08, 0x00 }, { MBHC_ELECT, 0x80, 0x00 }, { MICB2, 0xc0, 0x00 } };
	uint8_t adc = 0;
	bool read = codec_sets(on, sizeof(on) / sizeof(on[0])) && bus_read(&tx_bus, MBHC_ADC, &adc);

	(void)codec_sets(off, sizeof(off) / sizeof(off[0]));
	return read ? (int)((uint32_t)adc * 125u * 2700u / 18000u) : -1;
}

/* ---- the sound: the RX macro, the RX bus's ports, the codec's amplifiers ---- */

struct port { uint8_t channels, interval, offset1, offset2, hstart, hstop, word, pack, lane; };
#define NONE    0xff
/* the master's port n + 1 and the codec's port n; swrm_port_config.h rx_frame_params, the tree's port mappings */
static const struct port rx_ports[3] = {
	{ 3, 3, 0, 0, NONE, NONE, 1, NONE, 1 },         /* the samples: left, right */
	{ 1, 31, 0, 0, 3, 6, 7, 0, 0 },                 /* class H */
	{ 3, 31, 11, 11, NONE, NONE, 4, 1, 0 },         /* the companders' gains: left, right */
};

/* swrm_copy_data_port_config() */
static void
ports_write(uint8_t bank, bool on)
{
	struct bus *b = &rx_bus;

	for (uint32_t n = 0; n < 3; n++) {
		const struct port *p = &rx_ports[n];
		uint16_t codec = (uint16_t)(0x100 * n + 0x10 * bank);
		vm_offset_t master = b->swr + 0x100 * n + 0x40 * bank;
		uint8_t channels = on ? p->channels : 0;

		bus_write(b, codec + 0x120, channels);
		if (on) {
			bus_write(b, codec + 0x122, p->interval);
			bus_write(b, codec + 0x124, p->offset1);
			bus_write(b, codec + 0x125, p->offset2);
			if (p->hstart != NONE) {
				bus_write(b, codec + 0x126, (uint8_t)(p->hstart << 4 | p->hstop));
			}
			bus_write(b, (uint16_t)(0x100 * n + 0x103), p->word);
			if (p->pack != NONE) {
				bus_write(b, codec + 0x127, p->pack);
			}
			bus_write(b, codec + 0x128, p->lane);
		}
		wr(master + 0x1124, (uint32_t)channels << 24 | (uint32_t)p->offset2 << 16 | (uint32_t)p->offset1 << 8 | p->interval);
		if (on) {
			wr(master + 0x1128, p->lane);
			wr(b->swr + 0x100 * n + 0x112c, p->word);
			wr(master + 0x1134, p->hstart != NONE ? (uint32_t)p->hstop << 4 | p->hstart : 0xf0);
			if (p->pack != NONE) {
				wr(master + 0x1138, p->pack);
			}
		}
	}
}

/* swrm_slvdev_datapath_control(): the ports into the bank not in use, its frame, the switch to it, the ports into the other */
static bool
ports_switch(bool on)
{
	struct bus *b = &rx_bus;
	uint8_t bank = rd(b->swr + 0x104c) & 1 ? 0 : 1, columns = on ? 7 : 0;
	uint32_t ssp = 9600000 * 2 / (50 * (on ? 16 : 2) * 4000), device = b->device;
	uint32_t frame = (rd(b->swr + SWR_FRAME + 0x40 * bank) & ~0xff00ffu) | 1u << 3 | columns | (ssp - 1) << 16;
	bool switched;

	b->device = 15;                                 /* to all on the bus: their clock halved in that bank */
	if (on) {
		bus_write(b, (uint16_t)(0xe0 + 0x10 * bank), 1);
	}
	b->device = (uint8_t)device;
	ports_write(bank, on);
	wr(b->swr + SWR_FRAME + 0x40 * bank, frame);
	/* (the switch is the broadcast with id 15) */
	wr(b->swr + SWR_WR_CMD, (0x60u + 0x10u * bank) | 15u << 16 | 15u << 20 | (uint32_t)(1u << 3 | columns) << 24);
	wait_us(2000);
	switched = (rd(b->swr + 0x104c) & 1) == bank;
	say("the RX bus %s bank %u (frame %#x, interrupts %#x)", switched ? "is in" : "DID NOT SWITCH to", bank, frame, rd(b->swr + SWR_INT_STATUS));
	ports_write(bank ? 0 : 1, on);
	return switched;
}

#define RX(n)   (rx_bus.macro + 0x400 + 0x80 * (n))     /* interpolator n: 0 left, 1 right */
static int volume_now;

/* what the headphones' digital volume should be now, in dB */
static int
volume_wanted(void)
{
	uint32_t below = 0, generation = 0;
	bool muted = false;

	if (hakios_audio_headphones()) {
		hakios_audio_headphones_volume(&below, &muted);
	} else {
		(void)hakios_audio_volume(&below, &muted, &generation);
	}
	return muted ? -84 : MIN(MAX(jack_volume - (int)below * MIN(MAX(jack_slope, 0), 100) / 800, -84), 0);
}

static void
volume_set(int db)
{
	volume_now = MIN(MAX(db, -84), 0);
	for (uint32_t n = 0; n < 2; n++) {
		wr(RX(n) + 0x14, (uint8_t)(int8_t)volume_now);
	}
}

/* rx_macro_init(), the mixer path's routes, rx_macro_enable_interp_clk(): muted */
static bool
macro_sound_on(void)
{
	vm_offset_t m = rx_bus.macro;

	for (uint32_t n = 0; n < 2; n++) {
		vm_offset_t path = RX(n), comp = m + 0x800 + 0x40 * n;

		if (!bits(path + 0x34, 0x07, 0x02, "SEC7") || !bits(path + 0x10, 0x03, 0x02, "CFG3") ||
		    !bits(m + 0x180 + 8 * n, 0xff, 5 + n, "the interpolator's input: RX0, RX1") ||
		    !bits(path + 0x08, 0x01, 0x01, "class H's output") || !bits(path + 0x04, 0x08, 0x08, "its look-ahead") ||
		    !bits(path, 0x1f, 0x14, "48 kHz, muted") || !bits(path + 0x40, 0x01, 0x01, "DSM_CTL") ||
		    !bits(path + 0x0c, 0x03, 0x03, "CFG2") || !bits(m + (n ? 0x3c : 0x28), 0x80, 0x80, "the compander's table passed by") ||
		    !bits(comp + 0x1c, 0x20, 0x00, "the compander's CTL7") || !bits(comp, 0x01, 0x01, "the compander's clock") ||
		    !bits(comp, 0x02, 0x02, "the compander's reset") || !bits(comp, 0x02, 0x00, "the compander's reset over") ||
		    !bits(path + 0x04, 0x02, 0x02, "the compander on")) {
			return false;
		}
	}
	/* rx_macro_config_classh(): for 16 ohm */
	if (!bits(m + 0x200, 0x01, 0x01, "class H") || !bits(m + 0x220, 0xff, 0xc0, "K1_LSB") || !bits(m + 0x21c, 0x0f, 0x00, "K1_MSB") ||
	    !bits(m + 0x20c, 0x3f, 0x1c, "HPH_V_PA") || !bits(m + 0x208, 0x07, 0x00, "DECAY_CTRL") ||
	    !bits(RX(0) + 0x04, 0x40, 0x40, "class H, left") || !bits(RX(1) + 0x04, 0x40, 0x40, "class H, right")) {
		return false;
	}
	volume_set(volume_wanted());
	return true;
}

static void
macro_sound_off(void)
{
	vm_offset_t m = rx_bus.macro;

	for (uint32_t n = 0; n < 2; n++) {
		vm_offset_t path = RX(n), comp = m + 0x800 + 0x40 * n;

		wr(path + 0x40, rd(path + 0x40) & ~1u);
		wr(path, rd(path) & ~0x20u);
		wr(path, rd(path) | 0x40);
		wr(path, rd(path) & ~0x40u);
		wr(comp, rd(comp) | 0x04);
		wr(path + 0x04, rd(path + 0x04) & ~0x02u);
		wr(comp, rd(comp) & ~0x05u);
		wr(m + 0x180 + 8 * n, 0);
	}
	wr(m + 0x200, rd(m + 0x200) & ~1u);
}

/* wcd937x_rx_clk_enable(), _hphl_dac_event(), _hphr_dac_event() */
static const struct set dac_on[] = {
	{ 0x3409, 0x08, 0x08 }, { 0x3408, 0x01, 0x01 }, { 0x3008, 0x01, 0x01 }, { 0x340d, 0x40, 0x00 }, { 0x340e, 0x40, 0x00 },
	{ 0x340f, 0x40, 0x00 }, { 0x3408, 0x02, 0x02 }, { 0x3409, 0x03, 0x03 }, { 0x344e, 0x0c, 0x0c }, { 0x30d9, 0x80, 0x00 },
	{ 0x3133, 0x0f, 0x06 }, { 0x3136, 0x0f, 0x06 }, { 0x3414, 0x03, 0x03 }, { 0x30d3, 0x20, 0x00 }, { 0x30d6, 0x20, 0x00, 6 },
	{ 0x313a, 0x02, 0x00 },
};
/* wcd_clsh_state_hph_l() for CLS_H_LOHIFI: the amplifiers' own supplies, then the DACs and the amplifiers */
static const struct set amp_on[] = {
	{ 0x3008, 0x02, 0x00 }, { 0x3008, 0x04, 0x04 }, { 0x30a8, 0xf0, 0x80 }, { 0x30af, 0xe0, 0xa0, 1 }, { 0x3099, 0x02, 0x02 },
	{ 0x3098, 0xff, 0x1c }, { 0x3138, 0x20, 0x20 }, { 0x30bf, 0xf0, 0xc0 }, { 0x30d1, 0x0e, 0x02 },
	{ 0x30a5, 0xe0, 0xe0 }, { 0x3008, 0x40, 0x40, 1 }, { 0x30af, 0xe0, 0xe0, 1 }, { 0x30c7, 0x0f, 0x0a }, { 0x30c7, 0xf0, 0xa0, 1 },
	{ 0x3008, 0x08, 0x08 }, { 0x3008, 0x80, 0x80, 1 }, { 0x3099, 0x02, 0x00 }, { 0x3098, 0xff, 0x3a, 1 }, { 0x3009, 0x0c, 0x04 },
	{ 0x3009, 0x30, 0x30, 1 }, { 0x3009, 0xc0, 0xc0, 20 }, { 0x313a, 0x02, 0x02 }, { 0x30d4, 0x01, 0x01 }, { 0x30d7, 0x01, 0x01 },
};
static const struct set amp_off[] = {
	{ 0x30d4, 0x01, 0x00 }, { 0x30d7, 0x01, 0x00 }, { 0x3009, 0xc0, 0x00, 20 }, { 0x3465, 0x17, 0x00 }, { 0x3466, 0x17, 0x00 },
	{ 0x3009, 0x30, 0x00 }, { 0x3009, 0x0c, 0x00 }, { 0x3008, 0x40, 0x00, 1 }, { 0x30af, 0xe0, 0xe0, 1 }, { 0x3008, 0x80, 0x00, 1 },
	{ 0x3098, 0xff, 0x3a, 1 }, { 0x3138, 0x20, 0x00 }, { 0x30bf, 0xf0, 0x80 }, { 0x30d1, 0x0e, 0x06 }, { 0x3008, 0x04, 0x00 },
	{ 0x30a8, 0xf0, 0x70 }, { 0x3008, 0x08, 0x00 }, { 0x3133, 0x0f, 0x01 }, { 0x3136, 0x0f, 0x01 }, { 0x3008, 0x01, 0x00 },
	{ 0x3408, 0x03, 0x00 }, { 0x3409, 0x0b, 0x00 },
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static bool sound_on, buck_on;

static void
sound_down(void)
{
	bool was = broken;

	hakios_jack_tone = 0;
	if (sound_on) {
		broken = false;
		for (uint32_t n = 0; n < 2; n++) {
			wr(RX(n), rd(RX(n)) | 0x10);
		}
		(void)codec_sets(amp_off, COUNT(amp_off));
		if (rx_bus.device != 0) {
			(void)ports_switch(false);
		}
		macro_sound_off();
		bus_down(&rx_bus);
		say("the headphones are off%s", broken ? " (not all of the codec's steps were taken)" : "");
	}
	(void)hakios_lpass_macros(1);                   /* Darwin's sound back to the speaker */
	if (buck_on) {
		(void)hakios_rpmh_vreg_off("ldoa15");
		buck_on = false;
	}
	sound_on = false;
	lax = false;
	broken = was || broken;
}

static bool
sound_up(bool tone)
{
	bool up;

	lax = true;
	buck_on = true;
	if (hakios_rpmh_vreg_set("ldoa15", 1800) != 0) {
		say("the amplifier's supply (L15A) was not given");
		sound_down();
		return false;
	}
	wait_us(1000);
	sound_on = true;
	up = bus_up(&rx_bus) && bus_find(&rx_bus) && macro_sound_on();
	up = up && hakios_lpass_macros(1 | 4);
	if (!up) {
		say("the way to the headphones did not come up");
		sound_down();
		return false;
	}
	for (uint32_t n = 0; n < 2; n++) {
		wr(RX(n), rd(RX(n)) | 0x20);            /* the interpolator's clock */
	}
	if (!codec_sets(dac_on, COUNT(dac_on)) || !ports_switch(true) || !codec_sets(amp_on, COUNT(amp_on))) {
		say("the codec's sound did not come up");
		sound_down();
		return false;
	}
	volume_set(volume_wanted());
	for (uint32_t n = 0; n < 2; n++) {
		wr(RX(n), rd(RX(n)) & ~0x10u);          /* and heard */
	}
	hakios_jack_tone = tone ? 200 : 0;
	say("THE HEADPHONES ARE ON at %d dB%s", volume_now, tone ? ": a tone left, then right, then the phone's sound" : "");
	return true;
}

static void
sound_look(void)
{
	uint8_t hph = 0, supplies = 0, status = 0, channels[3] = { 0 };

	(void)bus_read(&tx_bus, 0x3009, &hph);
	(void)bus_read(&tx_bus, 0x3008, &supplies);
	(void)bus_read(&tx_bus, 0x346e, &status);
	for (uint16_t n = 0; n < 3; n++) {
		(void)bus_read(&rx_bus, (uint16_t)(0x120 + 0x100 * n + 0x10 * (rd(rx_bus.swr + 0x104c) & 1)), &channels[n]);
	}
	say("the codec: ANA_HPH %#x, RX_SUPPLIES %#x, INTR_STATUS_0 %#x, its ports' channels %u %u %u; the macro: left %#x, right %#x; "
	    "the RX bus's interrupts %#x", hph, supplies, status, channels[0], channels[1], channels[2], rd(RX(0)), rd(RX(1)),
	    rd(rx_bus.swr + SWR_INT_STATUS));
}

/*
 * ---- the bus asleep ----
 * Android's sleep of the bus (swr-mstr-ctrl.c, swrm_runtime_suspend() and _resume(), tx_macro_swrm_clock()): the codec is told that its
 * clock stops, then the macro's clocks are off, and the DSP's vote for them may be given back. The codec watches the plug by itself
 * and, on an interrupt of its own that is not masked, pulls a data line up: SPI 500 ("swr_wake_irq"), as long as the clock is off.
 */
#define WAKE_INTID      532u            /* SPI 500, level */
#define SCP_INT_CLEAR_1 0x40
#define SCP_INT_MASK_1  0x41            /* a device's own (bit 2: the codec's interrupts) */
#define SCP_CONTROL     0x44
#define INTR_MASK_0     0x346b          /* 1: masked; then _1 and _2 */
#define INTR_STATUS_0   0x346e
#define INTR_CLEAR_0    0x3471
#define MECH_TYPE       0x20            /* of MBHC_MECH: calls for a plug going in; clear: for one coming out */
#define INTR_PLUG       0x10
#define DOZE_LEAST_MS   20

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

static volatile bool woken;
static bool voted;                      /* the DSP keeps the macros' clocks for us: without it nothing of LPASS's may be touched */

static void
wake_interrupt(__unused void *context, uint32_t intid)
{
	gic_v3_spi_mask(intid);         /* (it stays up until the clock runs again) */
	woken = true;
	thread_wakeup((event_t)&woken);
}

static void
pins_drive(const struct pin *pins, uint32_t count, uint32_t ma)
{
	for (uint32_t i = 0; i < count; i++) {
		vm_offset_t at = lpi + 0x1000ul * pins[i].gpio;

		wr(at, (rd(at) & ~PIN_MASK) | PIN_CFG(BUS_HOLD, pins[i].function, ma));
	}
}

/* the plug's interrupt only, and none waiting */
static bool
wake_arm(void)
{
	if (!codec_bits(INTR_MASK_0, 0xff, (uint8_t)~INTR_PLUG) || !codec_bits(INTR_MASK_0 + 1, 0xff, 0xff) ||
	    !codec_bits(INTR_MASK_0 + 2, 0x0f, 0x0f)) {
		return false;
	}
	for (uint16_t n = 0; n < 3; n++) {
		bus_write(&tx_bus, INTR_CLEAR_0 + n, 0xff);
		bus_write(&tx_bus, INTR_CLEAR_0 + n, 0);
	}
	bus_write(&tx_bus, SCP_INT_CLEAR_1, 4);
	bus_write(&tx_bus, SCP_INT_CLEAR_1, 0);
	bus_write(&tx_bus, SCP_INT_MASK_1, 4);
	return true;
}

static uint32_t lost_count;

/*
 * The clocks were away and the bus's master lost what it was set to (seen once in seven sleeps, asked for again 3 ms after they were
 * given back): it is set up anew. The codec was not reset: its registers are as they were, and are looked over.
 */
static bool
bus_again(uint32_t status)
{
	const uint32_t slaves = rd(tx_bus.swr + SWR_SLAVES);
	const bool was_lax = lax;
	bool up;

	bus_down(&tx_bus);
	wait_us(1000);
	up = bus_up(&tx_bus) && bus_find(&tx_bus) && codec_sets(codec_init, sizeof(codec_init) / sizeof(codec_init[0])) &&
	    codec_sets(mbhc_init, sizeof(mbhc_init) / sizeof(mbhc_init[0]));
	lax = was_lax;
	if (lost_count++ < 5 || !up) {
		say("the bus had not come back (status %#x, slaves %#x): set up anew: %s", status, slaves, up ? "it runs" : "IT DOES NOT RUN");
	}
	broken |= !up;
	return up;
}

/* the clock stopped until the codec calls or `ms' are over; true if it runs again (`*called': by the codec) */
static bool
doze(uint32_t ms, bool give_back, bool *called)
{
	struct bus *b = &tx_bus;
	static bool attached;
	uint32_t status = 0;
	uint64_t off, away;

	*called = false;
	if (broken) {
		return false;
	}
	wr(b->swr + SWR_WR_CMD, SCP_CONTROL | 0xfu << 16 | 0xfu << 20 | 2u << 24);      /* to every device: the clock stops */
	delay(200);
	wr(b->macro + 8, rd(b->macro + 8) & ~1u);
	pins_drive(tx_pins, COUNT(tx_pins), 2);
	wr(b->macro + 4, rd(b->macro + 4) & ~1u);
	wr(b->macro, rd(b->macro) & ~1u);
	if (give_back) {
		voted = false;
		(void)hakios_lpass_macros(0);
	}
	off = mach_absolute_time();
	woken = false;
	if (!attached) {
		attached = gic_v3_spi_attach(WAKE_INTID, false, wake_interrupt, NULL) == KERN_SUCCESS;
		if (!attached) {
			say("the wake interrupt could not be attached");
		}
	} else {
		gic_v3_spi_unmask(WAKE_INTID);
	}
	assert_wait_timeout((event_t)&woken, THREAD_UNINT, ms, NSEC_PER_MSEC);
	if (woken || jack_stop) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
	gic_v3_spi_mask(WAKE_INTID);
	*called = woken;
	if (give_back) {
		/* (called at once: the clocks are let go all the way first) */
		absolutetime_to_nanoseconds(mach_absolute_time() - off, &away);
		if (away < DOZE_LEAST_MS * NSEC_PER_MSEC) {
			wait_us(DOZE_LEAST_MS * 1000);
		}
		voted = hakios_lpass_macros(1);
		if (!voted) {
			say("the clocks were not given again: nothing more is touched");
			b->up = false;
			broken = true;
			return false;
		}
	}
	wr(b->macro + 0x90, 1);
	wr(b->macro, rd(b->macro) | 1);
	wr(b->macro + 4, rd(b->macro + 4) | 1);
	wr(b->macro + 8, rd(b->macro + 8) | 1);
	pins_drive(tx_pins, COUNT(tx_pins), 8);
	wr(b->swr + SWR_BUS_CTRL, 2);
	delay(150);
	for (int i = 0; i < 20 && !((status = rd(b->swr + SWR_STATUS)) & 1); i++) {
		wait_us(500);
	}
	return (status & 1) != 0 || bus_again(status);
}

/*
 * Level 6, with nothing plugged in: nothing may wake it while the detector is asked for a plug going in (MECH_TYPE set), and asked for
 * one coming out it has to call.
 */
static void
doze_check(void)
{
	uint8_t status = 0;

	if (!codec_sets(mbhc_init, COUNT(mbhc_init))) {
		say("the plug detector could not be set up");
		return;
	}
	lax = true;                     /* (a register that keeps some bits to itself is said, and no reason to stop) */
	(void)codec_bits(MBHC_MECH, MECH_TYPE, MECH_TYPE);
	wait_us(600000);
	(void)wake_arm();
	(void)codec_bits(MBHC_MECH, MECH_TYPE, 0);
	for (int i = 0; i < 10 && !broken; i++) {
		wait_us(100000);
		(void)bus_read(&tx_bus, INTR_STATUS_0, &status);
		if (status != 0) {
			say("with the clock running: INTR_STATUS_0 %#x after %d ms, the master's %#x, slaves %#x", status, (i + 1) * 100,
			    rd(tx_bus.swr + SWR_INT_STATUS), rd(tx_bus.swr + SWR_SLAVES));
			break;
		}
	}
	if (status == 0) {
		say("with the clock running: the codec raised nothing in a second");
	}
	for (uint32_t round = 0; round < 4 && !broken && !jack_stop; round++) {
		const bool give_back = round >= 2, out = round & 1;
		uint8_t after = 0, plug = 0, id = 0;
		uint64_t start, took;
		bool called;

		(void)codec_bits(MBHC_MECH, MECH_TYPE, MECH_TYPE);
		wait_us(600000);
		if (!wake_arm()) {
			break;
		}
		if (out) {
			(void)codec_bits(MBHC_MECH, MECH_TYPE, 0);
		}
		start = mach_absolute_time();
		(void)doze(3000, give_back, &called);
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &took);
		if (!broken) {
			(void)bus_read(&tx_bus, 0x3401, &id);
			(void)bus_read(&tx_bus, INTR_STATUS_0, &after);
			(void)bus_read(&tx_bus, MBHC_RESULT, &plug);
		}
		say("round %u (%s, asked for a plug %s): %s after %llu ms; INTR_STATUS_0 %#x; ID0 %#x, plug %#x", round,
		    give_back ? "the clocks given back" : "the clocks kept", out ? "coming out" : "going in",
		    called ? "THE CODEC CALLED" : "no call", took / NSEC_PER_MSEC, after, id, plug);
	}
}

/*
 * With the jack empty the bus sleeps and the codec calls for a plug: nothing of LPASS's is held for it. jack_doze=MS (10000): how long
 * at most until the detector is looked at anyway; 0: looked at every 100 ms, as with a plug in.
 */
static uint32_t doze_ms = 10000;
static uint32_t doze_count, doze_calls;
static uint32_t calls_for_nothing;
#define FOR_NOTHING_MOST 10

/* the jack was seen empty: how long the bus slept, 0 when it may not */
static uint32_t
mbhc_doze(void)
{
	uint64_t start = mach_absolute_time(), took;
	bool called, runs;

	if (doze_ms == 0 || calls_for_nothing >= FOR_NOTHING_MOST ||
	    !codec_bits(MBHC_MECH, MECH_TYPE, MECH_TYPE) || !wake_arm()) {
		return 0;
	}
	/* (a plug that went in since it was looked at: the detector calls for what is, not for the change) */
	runs = doze(MIN(MAX(doze_ms, 1000), 3600000), true, &called);
	doze_count++;
	doze_calls += called ? 1 : 0;
	if (!runs) {
		return 0;               /* (broken: jack_thread() begins again, without) */
	}
	if (called) {
		uint8_t now = 0;

		calls_for_nothing = bus_read(&tx_bus, MBHC_RESULT, &now) && (now & 0x10) != 0 ? calls_for_nothing + 1 : 0;
		if (calls_for_nothing == FOR_NOTHING_MOST) {
			say("the codec called %u times with the jack empty: looked at every 100 ms from now on", FOR_NOTHING_MOST);
		}
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &took);
	return (uint32_t)(took / NSEC_PER_MSEC);
}

static void
mbhc_watch(uint32_t level)
{
	const bool with_sound = level >= 4, automatic = level == 5;
	uint8_t last = 0;
	bool first = true;
	uint32_t looked = 0;

	if (!codec_sets(mbhc_init, sizeof(mbhc_init) / sizeof(mbhc_init[0]))) {
		say("the plug detector could not be set up");
		return;
	}
	say("the plug detector is on; watching %s", automatic ? "from now on" : "for kern.hakios.jack_secs");
	for (uint32_t ms = 0; (automatic || ms < jack_secs * 1000) && !broken && !jack_stop; ms += 100) {
		uint8_t now = 0;

		if (!bus_read(&tx_bus, MBHC_RESULT, &now)) {
			break;
		}
		if (first || ((now ^ last) & 0x10) != 0) {
			if (now & 0x10) {
				jack_state = 0;
				say("%u.%u s: the jack is EMPTY (%#x)", ms / 1000, ms / 100 % 10, now);
				hakios_audio_set_jack(0);       /* (Darwin first: it stops the music before the speaker has it) */
				if (sound_on) {
					sound_down();
				}
			} else {
				int mv;

				wait_us(300000);
				mv = mbhc_measure();
				/* Android's limits (75 and 1767 mV at 1.8 V, for 2.7 V): below, the ring lies on ground; above, nothing is connected to it */
				jack_state = mv >= 113 && mv <= 2650 ? 2 : 1;
				say("%u.%u s: A PLUG IS IN (%#x), %d mV on its microphone ring: %s", ms / 1000, ms / 100 % 10, now, mv,
				    jack_state == 2 ? "a headset" : "headphones");
				if (with_sound && !broken && sound_up(!automatic)) {
					looked = ms + 500;
					hakios_audio_set_jack((uint32_t)jack_state);
				}
			}
			first = false;
		}
		last = now;
		if (sound_on && volume_now != volume_wanted()) {
			volume_set(volume_wanted());
		}
		if (sound_on && looked != 0 && ms >= looked) {
			looked = 0;
			sound_look();
		}
		if (automatic && (now & 0x10) != 0 && !sound_on) {
			uint32_t slept = mbhc_doze();

			if (slept != 0) {
				ms += slept;
				continue;
			}
		}
		wait_us(100000);
	}
	hakios_audio_set_jack(0);
	if (sound_on) {
		sound_down();
	}
	jack_state = -1;
	say("the plug detector is no longer watched");
}

/* ---- a run ---- */

static void
jack_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t level = (uint32_t)(uintptr_t)parameter;
	bool slept = doze_ms != 0;      /* (a run without sleep that fails is not begun again) */
	static const struct { uint16_t reg; const char *name; } ids[] = {
		{ 0x3401, "CHIP_ID0" }, { 0x3402, "CHIP_ID1" }, { 0x3403, "CHIP_ID2" }, { 0x3404, "CHIP_ID3" }, { 0x34b0, "EFUSE_REG_0" },
	};

	jack_stop = false;
	calls_for_nothing = 0;
again:
	broken = lax = false;
	say("run %u: the DSP is asked for the macros' clocks", level);
	if (!hakios_lpass_macros(level == 3 ? 3 : 1)) {
		say("the clocks were not given: nothing is touched");
		goto over;
	}
	voted = true;
	wait_us(10000);
	if (lpi == 0) {
		lpi = ml_io_map(LPI_PINS_PA, 0x20000);
		slew = ml_io_map(SLEW_PA, 0x1000);
	}
	if (lpi == 0 || slew == 0) {
		say("the pins could not be mapped");
		goto back;
	}
	say("the pins' slew was %#x %#x", rd(slew), rd(slew + 4));
	wr(slew, 0x3333);
	wr(slew + 4, 0xf);
	/* (the codec out of reset before the bus: it answers the bus's enumeration then) */
	if (!codec_out_of_reset() || !bus_up(&tx_bus) || !bus_find(&tx_bus)) {
		goto back;
	}
	for (uint32_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		uint8_t value = 0;

		if (bus_read(&tx_bus, ids[i].reg, &value)) {
			say("the codec's %s is %#x", ids[i].name, value);
		}
	}
	if (level >= 2 && !codec_sets(codec_init, sizeof(codec_init) / sizeof(codec_init[0]))) {
		goto back;
	}
	if (level == 6) {
		doze_check();
	} else if (level == 2 || level >= 4) {
		mbhc_watch(level);
	} else if (level == 3 && bus_up(&rx_bus)) {
		(void)bus_find(&rx_bus);
	}
back:
	bus_down(&rx_bus);
	if (lpi != 0 && voted) {
		pins_back();
	}
	bus_down(&tx_bus);
	(void)hakios_lpass_macros(0);
	say("run %u is over%s", level, broken ? ": STOPPED AT AN ERROR" : "");
	if (level == 5 && broken && slept && !jack_stop) {
		slept = false;
		doze_ms = 0;
		say("once more, the bus kept awake");
		goto again;
	}
over:
	__atomic_store_n(&jack_running, 0, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

bool
hakios_jack_here(void)
{
	uint32_t on = 1, told = 1;

	PE_parse_boot_argn("jack", &on, sizeof(on));
	PE_parse_boot_argn("jack_darwin", &told, sizeof(told));
	return on != 0 && told != 0 && hakios_board_has(HAKIOS_HAS_WIFI_WCN3990);
}

/* sm7150_adsp.c: Darwin's sound runs */
void hakios_jack_start(void);
void
hakios_jack_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	PE_parse_boot_argn("jack", &on, sizeof(on));
	PE_parse_boot_argn("jack_doze", &doze_ms, sizeof(doze_ms));
	if (on == 0 || __atomic_exchange_n(&jack_running, 1, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	if (kernel_thread_start(jack_thread, (void *)5, &thread) != KERN_SUCCESS) {
		__atomic_store_n(&jack_running, 0, __ATOMIC_RELEASE);
		return;
	}
	thread_deallocate(thread);
}

static int
sysctl_jack_check SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint32_t value = jack_running;
	thread_t thread;
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (!hakios_board_has(HAKIOS_HAS_WIFI_WCN3990)) {
		return ENODEV;          /* (the Pixel 4a's parts, as in sm7150_adsp.c) */
	}
	if (value > 6) {
		return EINVAL;
	}
	if (value == 0) {
		jack_stop = true;
		thread_wakeup((event_t)&woken);
		return 0;
	}
	if (__atomic_exchange_n(&jack_running, 1, __ATOMIC_ACQUIRE) != 0) {
		return EBUSY;
	}
	jack_log_used = 0;
	jack_log[0] = 0;
	if (kernel_thread_start(jack_thread, (void *)(uintptr_t)value, &thread) != KERN_SUCCESS) {
		__atomic_store_n(&jack_running, 0, __ATOMIC_RELEASE);
		return ENOMEM;
	}
	thread_deallocate(thread);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, jack_check, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_jack_check, "I",
    "the headphone jack by hand: 0 what runs is ended, 1 the codec's ID, 2 its plug detector watched, 3 a look at the headphones' bus, 4 the sound too, 6 the bus asleep until the codec calls");
SYSCTL_INT(_kern_hakios, OID_AUTO, jack_volume, CTLFLAG_RW | CTLFLAG_LOCKED, &jack_volume, 0, "jack_check=4: the headphones' volume, -84 to 0 dB (Android's: -10)");
SYSCTL_INT(_kern_hakios, OID_AUTO, jack_slope, CTLFLAG_RW | CTLFLAG_LOCKED, &jack_slope, 0, "percent of Darwin's steps under the loudest that the headphones take (0 to 100)");
SYSCTL_INT(_kern_hakios, OID_AUTO, jack_volume_now, CTLFLAG_RD | CTLFLAG_LOCKED, &volume_now, 0, "the headphones' digital volume now, dB");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_doze, CTLFLAG_RW | CTLFLAG_LOCKED, &doze_ms, 0, "the jack empty: ms the bus sleeps at most until the codec calls; 0 awake");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_dozes, CTLFLAG_RD | CTLFLAG_LOCKED, &doze_count, 0, "how often the bus slept");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_calls, CTLFLAG_RD | CTLFLAG_LOCKED, &doze_calls, 0, "how often the codec called");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_lost, CTLFLAG_RD | CTLFLAG_LOCKED, &lost_count, 0, "how often the bus had to be set up anew after that");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_secs, CTLFLAG_RW | CTLFLAG_LOCKED, &jack_secs, 0, "jack_check=2: how long the detector is watched");
SYSCTL_INT(_kern_hakios, OID_AUTO, jack, CTLFLAG_RD | CTLFLAG_LOCKED, &jack_state, 0, "-1 not watched, 0 empty, 1 headphones, 2 a headset");
SYSCTL_STRING(_kern_hakios, OID_AUTO, jack_log, CTLFLAG_RD | CTLFLAG_LOCKED, jack_log, 0, "what the last jack_check found");
