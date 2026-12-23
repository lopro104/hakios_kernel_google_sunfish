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
 * By hand so far, nothing at a start: sysctl kern.hakios.jack_check=N
 *   1   the TX bus up, the codec out of reset, its ID read; all undone
 *   2   ... and the plug detector watched for kern.hakios.jack_secs (60): kern.hakios.jack is 0 empty, 1 headphones, 2 headset
 *   3   the RX macro's registers read and the RX bus up, the codec's second device looked for; all undone. No sound.
 * What a run found: kern.hakios.jack_log.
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
#include "board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t);

SYSCTL_DECL(_kern_hakios);

extern bool hakios_lpass_macros(uint32_t which);        /* sm7150_adsp.c: bit 0 the TX macro's clocks, bit 1 the RX macro's; 0 all given back */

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
		say("%s: %#x written over %#x, but it reads %#x: stopping", what, value, before, after);
		broken = true;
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
	if (!bus_read(&tx_bus, reg, &after) || (after & mask) != (value & mask)) {
		say("the codec's %#x: %#x written over %#x, but it reads %#x: stopping", reg, value, before, after);
		broken = true;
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

static void
mbhc_watch(void)
{
	uint8_t last = 0;
	bool first = true;

	if (!codec_sets(mbhc_init, sizeof(mbhc_init) / sizeof(mbhc_init[0]))) {
		say("the plug detector could not be set up");
		return;
	}
	say("the plug detector is on; watching for %u s", jack_secs);
	for (uint32_t ms = 0; ms < jack_secs * 1000 && !broken; ms += 100) {
		uint8_t now = 0;

		if (!bus_read(&tx_bus, MBHC_RESULT, &now)) {
			break;
		}
		if (first || ((now ^ last) & 0x10) != 0) {
			if (now & 0x10) {
				jack_state = 0;
				say("%u.%u s: the jack is EMPTY (%#x)", ms / 1000, ms / 100 % 10, now);
			} else {
				int mv;

				wait_us(300000);
				mv = mbhc_measure();
				/* Android's limits (75 and 1767 mV at 1.8 V, for 2.7 V): below, the ring lies on ground; above, nothing is connected to it */
				jack_state = mv >= 113 && mv <= 2650 ? 2 : 1;
				say("%u.%u s: A PLUG IS IN (%#x), %d mV on its microphone ring: %s", ms / 1000, ms / 100 % 10, now, mv,
				    jack_state == 2 ? "a headset" : "headphones");
			}
			first = false;
		}
		last = now;
		wait_us(100000);
	}
	jack_state = -1;
	say("the plug detector is no longer watched");
}

/* ---- a run ---- */

static void
jack_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t level = (uint32_t)(uintptr_t)parameter;
	static const struct { uint16_t reg; const char *name; } ids[] = {
		{ 0x3401, "CHIP_ID0" }, { 0x3402, "CHIP_ID1" }, { 0x3403, "CHIP_ID2" }, { 0x3404, "CHIP_ID3" }, { 0x34b0, "EFUSE_REG_0" },
	};

	broken = false;
	say("run %u: the DSP is asked for the macros' clocks", level);
	if (!hakios_lpass_macros(level == 3 ? 3 : 1)) {
		say("the clocks were not given: nothing is touched");
		goto over;
	}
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
	if (level == 2) {
		mbhc_watch();
	} else if (level == 3 && bus_up(&rx_bus)) {
		(void)bus_find(&rx_bus);
	}
back:
	bus_down(&rx_bus);
	if (lpi != 0) {
		pins_back();
	}
	bus_down(&tx_bus);
	(void)hakios_lpass_macros(0);
	say("run %u is over%s", level, broken ? ": STOPPED AT AN ERROR" : "");
over:
	__atomic_store_n(&jack_running, 0, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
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
	if (value < 1 || value > 3) {
		return EINVAL;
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
    "the headphone jack by hand: 1 the codec's ID, 2 its plug detector watched, 3 a look at the headphones' bus");
SYSCTL_UINT(_kern_hakios, OID_AUTO, jack_secs, CTLFLAG_RW | CTLFLAG_LOCKED, &jack_secs, 0, "jack_check=2: how long the detector is watched");
SYSCTL_INT(_kern_hakios, OID_AUTO, jack, CTLFLAG_RD | CTLFLAG_LOCKED, &jack_state, 0, "-1 not watched, 0 empty, 1 headphones, 2 a headset");
SYSCTL_STRING(_kern_hakios, OID_AUTO, jack_log, CTLFLAG_RD | CTLFLAG_LOCKED, jack_log, 0, "what the last jack_check found");
