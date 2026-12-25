/*
 * (HakiOS common: started by drivers.c on a board that lists "battery-pm6150"; ported from the Darwin 16.5 port's
 * hakios.pm6150_battery.c, addresses still this one phone's.)
 *
 * The Pixel 4a's battery, read off the PM6150: SunFish has no DSP battery service and no firmware charger page to ask, so
 * this gives drivers/power/hakios.battery.c what those give on the reference phone. Only with boot-arg pm6150_battery=1.
 *
 * THIS DRIVER ONLY READS (but with bat_measure=, below: USB input suspended for a minute; and with battery_limit_mv=,
 * below: the charger's end voltage lowered). The one thing it writes is the command word that asks the arbiter for a read (as
 * drivers/power/hakios.pmic.c), and it writes nothing to a PMIC. It does not control charging: whether the phone charges
 * is up to the PMIC's hardware and what was set before it. It says what it sees.
 *
 *   BMS  0x4804 type (0x0d), 0x4805 subtype, 0x4808 bit 0 battery there, 0x48c0 voltage, 0x48c2 current
 *   USB  0x1310 bit 4 something on the port; 0x110b the battery's path; 0x1006, 0x1007, 0x100d the charger's state
 *
 * The percentage is an ESTIMATE, not a fuel gauge: Google's open-circuit curves for the ATL cell at 25 C
 * (msm-4.14 batterydata-qcom-s5-SWD-ATL.dtsi: pc-temp-v1 while charging, v2 while discharging, as Android's gauge
 * does) with the load's effect taken off (RESISTANCE_MOHM, RESISTANCE_CHARGE_MOHM), then the charge counted from the
 * current as Linux's qcom_qg.c does for this phone, moving 1% per 20 s at most. After a reboot it starts again from the
 * voltage, so a phone that has just been under load can be some percent off.
 *
 * The battery's temperature and the phone's (quiet_therm, by which Android judges how warm the phone is to the hand) are
 * conversions of the PM6150's ADC5, each reading: see adc_temperature(). sysctl kern.hakios.quiet_therm_tenths: the second.
 *
 * Where the numbers come from: iokit/Kernel/arm/SweetBattery.cpp of ios-sunfish, which ran on this phone (2026-10-25).
 * Status: RUN ON THE PHONE (2026-11-05, iOS 16.5, on USB, full): 4439 mV, 0 mA, charger state 5, 25 reads, 0 failed, and iOS
 * showed 100%. Not yet seen: on battery, discharging, or charging from low.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>        /* hakios_battery_report(), hakios_spmi_lock() */
#include <sys/sysctl.h>
#include <sys/systm.h>

#include "board.h"
#include "log.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t);

#define ARB_CORE_PA     0x0c440000UL
#define ARB_CFG_PA      0x0c40a000UL
#define ARB_OBS_PA      0x0e600000UL    /* EE 0, 0x80 for each channel */
#define OBS_COMMAND     0x00
#define OBS_STATUS      0x08
#define OBS_DATA0       0x18
#define STATUS_DONE     1u
#define STATUS_BAD      0x0eu           /* failure, denied, dropped */
#define COMMAND_READ    (1u << 27)
#define READ_TIMEOUT_US 2000
#define NO_CHANNEL      0xffffu
#define PERIOD_SECONDS  10
/*
 * The cable is looked for between two readings (one register; the buttons' two are read every 16 ms): iOS showed it up to 10 s
 * late. A change is told at once, and again each second for a while: the charger needs a few to start.
 */
#define PORT_LOOK_MS    500
#define PORT_SETTLE_S   6

#define CAPACITY_MAH    3140
/*
 * While discharging: steps of the load on 2026-12-22 (0.5 to 1.4 A, 35-39 C) moved the voltage 250-290 mV per A. With
 * the 150 there was before, a busy phone lost 9 % in 4 minutes where the current said 3. Not dangerous near empty: at
 * the 2.85 V where the power was once cut, this still says 0-1 % at any load the phone has.
 */
#define RESISTANCE_MOHM 250
/*
 * While charging the cell's voltage stands well above its rest voltage, more than its resistance alone gives: two boots
 * 17 minutes apart on 2026-12-10 (cable in both times, the battery near 12 %) said 3 % (3537 mV, discharging 598 mA:
 * the charger short) and 33 % (3888 mV, charging 473 mA); in the first, the charger taking over moved the voltage
 * 185 mV for 528 mA (about 350 mOhm). With 300 mOhm while charging both agree (12-15 %). Only while charging: there a
 * too small figure reads TOO HIGH (the dangerous way: the phone dies with no warning).
 */
#define RESISTANCE_CHARGE_MOHM 300

static const unsigned short sunfish_mv[] = {3000, 3377, 3499, 3578, 3636, 3679,
    3699, 3703, 3705, 3706, 3709, 3719, 3736, 3752, 3766, 3778, 3789, 3797,
    3802, 3806, 3811, 3815, 3820, 3826, 3833, 3840, 3848, 3858, 3868, 3878,
    3888, 3902, 3926, 3953, 3973, 3990, 4007, 4025, 4044, 4064, 4085, 4107,
    4129, 4152, 4176, 4200, 4224, 4249, 4274, 4299, 4323, 4346, 4368, 4390,
    4412, 4437};
static const unsigned char sunfish_soc[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
    12, 14, 16, 18, 20, 22, 24, 26, 28, 30, 32, 34, 36, 38, 40, 42, 44, 46,
    48, 50, 52, 54, 56, 58, 60, 62, 64, 66, 68, 70, 72, 74, 76, 78, 80, 82,
    84, 86, 88, 90, 92, 94, 96, 98, 100};
/* the same profile's discharge curve (pc-temp-v2, 25 C; 40 C is within 5 mV above 5 %), for the same percentages */
static const unsigned short sunfish_discharge_mv[] = {2790, 3340, 3466, 3548,
    3609, 3655, 3677, 3683, 3685, 3687, 3688, 3693, 3709, 3723, 3736, 3744,
    3753, 3762, 3770, 3777, 3784, 3790, 3797, 3804, 3811, 3819, 3828, 3838,
    3848, 3860, 3873, 3887, 3906, 3930, 3954, 3974, 3994, 4013, 4032, 4052,
    4073, 4095, 4117, 4140, 4164, 4188, 4212, 4236, 4261, 4285, 4309, 4332,
    4354, 4378, 4404, 4434};
#define CURVE_POINTS    (sizeof(sunfish_mv) / sizeof(sunfish_mv[0]))

static vm_offset_t arb_core, arb_cfg, arb_obs;
static unsigned arb_channels;
static thread_call_t poll_call;

/* what is counted */
static bool counting, after_sleep;
static int64_t charge_uah;
static uint64_t count_ms, shown_ms;
static int shown = -1;
static unsigned polls, failures;

static inline uint32_t
rd(vm_offset_t address)
{
	uint32_t value = *(volatile uint32_t *)address;

	__asm__ volatile("dmb oshld" ::: "memory");
	return value;
}

/* The channel of a block of SID 0; the one EE 0 owns if there are two. */
static unsigned
channel_of(unsigned block)
{
	unsigned found = NO_CHANNEL;

	for (unsigned i = 0; i < arb_channels; i++) {
		uint32_t map = rd(arb_core + 0x900u + 4u * i);

		if (map == 0 || ((map >> 8) & 0xfffu) != block) {
			continue;
		}
		if (found == NO_CHANNEL || (rd(arb_cfg + 0x700u + 4u * i) & 7u) == 0) {
			found = i;
		}
	}
	return found;
}

static bool
read_regs(unsigned address, uint8_t *bytes, unsigned count)
{
	static uint16_t channels[4096];        /* (slave << 8 | peripheral: slave 0 and others, pmic_dump) */
	static bool looked[4096];
	unsigned block = address >> 8;
	vm_offset_t ch;
	uint64_t start, interval;
	uint32_t status, data;

	if (!looked[block]) {
		channels[block] = (uint16_t)channel_of(block);
		looked[block] = true;
	}
	if (channels[block] == NO_CHANNEL) {
		return false;
	}
	ch = arb_obs + 0x80UL * channels[block];
	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	start = mach_absolute_time();
	hakios_spmi_lock();
	*(volatile uint32_t *)(ch + OBS_COMMAND) = COMMAND_READ | (address & 0xffu) << 4 | (count - 1);
	__asm__ volatile("dsb osh" ::: "memory");
	do {
		status = rd(ch + OBS_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	data = rd(ch + OBS_DATA0);
	hakios_spmi_unlock();
	if (!(status & STATUS_DONE) || (status & STATUS_BAD)) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data >> (8 * i));
	}
	return true;
}

static bool
read8(unsigned address, uint8_t *value)
{
	return read_regs(address, value, 1);
}

static bool
read16(unsigned address, uint16_t *value)
{
	uint8_t b[2];

	if (!read_regs(address, b, 2)) {
		return false;
	}
	*value = (uint16_t)(b[0] | b[1] << 8);
	return true;
}

/*
 * ---- bat_measure=T [bat_measure_s=N]: the phone's own draw, measured with the cable in ----
 * T seconds after boot the charger is told to take nothing from USB (USBIN_SUSPEND, bit 0 of USBIN_CMD_IL 0x1340, as
 * Linux's qcom smb5 driver does it) (or at any time: kern.hakios.bat_measure): the phone then runs from its battery, and the gauge's current is what the phone
 * draws. Logged every second for N s (default 60, at most 120), then the bit is cleared again -- always; and at the
 * driver's start it is cleared if a run before left it set. The only write to the charger, only with bat_measure.
 */
#define ARB_CHNLS_PA    0x0c600000UL    /* writes: 0x10000 per channel */
#define USBIN_CMD_IL    0x1340u
#define USBIN_SUSPEND   0x01u

static uint32_t measure_at, measure_for = 60;
static bool measure_done;
static int measure_mean;                /* mA: the last run's */

static LCK_GRP_DECLARE(mapped_group, "hakios-pm6150-battery");
static LCK_MTX_DECLARE(mapped_lock, &mapped_group);

static bool
write_once(unsigned address, uint8_t value, uint32_t *said)
{
	static struct { unsigned channel; vm_offset_t at; } mapped[6];  /* (mapped once: the blocks written to are four) */
	unsigned slot = 0;
	unsigned channel = channel_of(address >> 8);
	vm_offset_t ch;
	uint64_t start, interval;
	uint32_t status;

	*said = 0;

	if (channel == NO_CHANNEL || (rd(arb_cfg + 0x700u + 4u * channel) & 7u) != 0) {
		hakios_say("pm6150_battery: %#x: no channel this system may write through\n", address);
		return false;
	}
	lck_mtx_lock(&mapped_lock);
	while (slot < 6 && mapped[slot].at != 0 && mapped[slot].channel != channel) {
		slot++;
	}
	if (slot < 6 && mapped[slot].at == 0) {
		mapped[slot].channel = channel;
		mapped[slot].at = ml_io_map(ARB_CHNLS_PA + 0x10000UL * channel, 0x1000);
	}
	ch = slot < 6 ? mapped[slot].at : 0;
	lck_mtx_unlock(&mapped_lock);
	if (ch == 0) {
		return false;
	}
	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	start = mach_absolute_time();
	hakios_spmi_lock();
	*(volatile uint32_t *)(ch + 0x10) = value;                                     /* WDATA0 */
	*(volatile uint32_t *)(ch + OBS_COMMAND) = (address & 0xffu) << 4;             /* extended write, 1 byte */
	__asm__ volatile("dsb osh" ::: "memory");
	do {
		status = rd(ch + OBS_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	hakios_spmi_unlock();
	*said = status;
	return (status & STATUS_DONE) && !(status & STATUS_BAD);
}

static bool
write8(unsigned address, uint8_t value)
{
	uint32_t status;
	uint8_t back = 0xff;

	if (!write_once(address, value, &status) || !read8(address, &back) || back != value) {
		hakios_say("pm6150_battery: %#x <- %#x failed (status %#x, reads %#x)\n", address, value, status, back);
		return false;
	}
	return true;
}

/*
 * ---- the thermistors ----
 * One conversion of a PMIC's ADC5 (0x3100; the PM6150L's, slave 4: 0x43100), as Linux's qcom-spmi-adc5.c does it: 0x42 to 0x46 (decimation 840 and
 * ratiometric, one sample, the channel, 200 us for the input to settle, enabled), the request at 0x47, the end of it in
 * STATUS1, the code at 0x50. The code over the 1.875 V reference (full scale 0x70e4), then the table of the 100k thermistor
 * behind a 100k pull-up (qcom-vadc-common.c adcmap_100k_104ef_104fb_1875_vref). The channels are the phone's own device
 * tree's: bat_therm 0x4a, quiet_therm 0x50; and on the PM6150L nvm_therm 0x55, which Google calls skin-therm on this phone and
 * by which Android holds back the charging, the cores and the GPU. sweet_spmi.c of ios-sunfish did the battery's on this phone.
 */
#define ADC5_STATUS1            0x3108u
#define ADC5_DIG_PARAM          0x3142u
#define ADC5_CONV_REQ           0x3147u
#define ADC5_DATA0              0x3150u
#define ADC5_BAT_THERM          0x4au
#define ADC5_QUIET_THERM        0x50u
#define ADC5_SKIN_THERM         0x40055u        /* slave 4 << 16 | the channel */
#define NO_TEMPERATURE          (-27300)

static const struct { short mv, c; } ntc_100k[] = {
	{1831, -40}, {1814, -35}, {1791, -30}, {1761, -25}, {1723, -20}, {1675, -15}, {1616, -10}, {1545, -5}, {1463, 0},
	{1370, 5}, {1268, 10}, {1160, 15}, {1049, 20}, {937, 25}, {828, 30}, {726, 35}, {630, 40}, {544, 45}, {467, 50},
	{399, 55}, {340, 60}, {290, 65}, {247, 70}, {209, 75}, {179, 80}, {153, 85}, {130, 90}, {112, 95}, {96, 100},
	{82, 105}, {71, 110}, {62, 115}, {53, 120}, {46, 125},
};

/* hundredths of a degree, or NO_TEMPERATURE: off the table is a thermistor open or shorted */
static int
ntc_hundredths(unsigned code)
{
	const unsigned n = sizeof(ntc_100k) / sizeof(ntc_100k[0]);
	const int mv = code > 0x7fff ? 0 : (int)(code * 1875u / 0x70e4u);
	unsigned i = 0;

	while (i < n && ntc_100k[i].mv > mv) {
		i++;
	}
	if (i == 0 || i == n) {
		return NO_TEMPERATURE;
	}
	return ntc_100k[i - 1].c * 100 + 500 * (ntc_100k[i - 1].mv - mv) / (ntc_100k[i - 1].mv - ntc_100k[i].mv);
}

/*
 * The case's sensor is on GPIO10 of the PM6150L, which must not be driven as a GPIO (the device tree's nvm_therm_default,
 * bias-high-impedance: pinctrl-spmi-gpio.c then clears the pin's EN_CTL). As the bootloader leaves it, it read 71.8 C at 32.
 */
#define SKIN_PIN_ENABLE         0x4c946u
#define SKIN_BELIEVED           200             /* tenths above the warmest of the others: more is no temperature */

static void
skin_pin_free(void)
{
	uint8_t now;

	if (read8(SKIN_PIN_ENABLE, &now) && (now & 0x80u)) {
		hakios_say("pm6150_battery: the case's sensor: its pin was a GPIO (%#x), %s\n", now,
		    write8(SKIN_PIN_ENABLE, (uint8_t)(now & ~0x80u)) ? "now free" : "and COULD NOT BE FREED");
	}
}

static int
adc_temperature(uint32_t which)
{
	const uint32_t slave = which & 0xf0000u;
	const uint8_t channel = (uint8_t)which;
	uint8_t reg[5], status = 0;
	uint16_t code;
	uint32_t said;

	for (unsigned r = 0; r < 5; r++) {
		if (!read8(slave + ADC5_DIG_PARAM + r, &reg[r])) {
			return NO_TEMPERATURE;
		}
	}
	reg[0] = (uint8_t)((reg[0] & ~0x7cu) | 1u << 4 | 2u << 2);
	reg[1] = (uint8_t)(reg[1] & ~0x07u);
	reg[2] = channel;
	reg[3] = (uint8_t)((reg[3] & ~0x0fu) | 2u);
	reg[4] = (uint8_t)(reg[4] | 0x80u);
	for (unsigned r = 0; r < 5; r++) {
		if (!write_once(slave + ADC5_DIG_PARAM + r, reg[r], &said)) {
			return NO_TEMPERATURE;
		}
	}
	if (!write_once(slave + ADC5_CONV_REQ, 0x80u, &said)) {
		return NO_TEMPERATURE;
	}
	for (unsigned t = 0; t < 100 && (status & 3u) != 1u; t++) {
		delay(100);
		if (!read8(slave + ADC5_STATUS1, &status)) {
			return NO_TEMPERATURE;
		}
	}
	/* (done, no request left, no fault) */
	return (status & 0x83u) == 1u && read16(slave + ADC5_DATA0, &code) ? ntc_hundredths(code) : NO_TEMPERATURE;
}

extern void hakios_thermal_phone(int32_t tenths);

static int quiet_tenths = NO_TEMPERATURE / 10;
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, quiet_therm_tenths, CTLFLAG_RD | CTLFLAG_LOCKED, &quiet_tenths, 0,
    "the phone's own temperature (quiet_therm), tenths of a degree; -2730: not known");
static int skin_tenths = NO_TEMPERATURE / 10;
SYSCTL_INT(_kern_hakios, OID_AUTO, skin_therm_tenths, CTLFLAG_RD | CTLFLAG_LOCKED, &skin_tenths, 0,
    "the case's temperature (skin-therm), tenths of a degree; -2730: not known");

/*
 * Which battery it is: the pack's own chip (an M24C08 at 0x50 on the amplifiers' I2C bus) has Google's part number at
 * byte 3, ten digits (msm-4.14 drivers/misc/eeprom/at24.c, GBMS_TAG_BGPN; its batterydata-qcom-s5-SWD-*.dtsi are named by
 * it). It matters: Lishen's (LSN) is the one that can overheat, which Google's update of January 2025 charges to 3.95 V
 * instead of 4.45. Only read, and only this: the pack's serial number is there too.
 */
extern bool hakios_sunfish_i2c(uint8_t address, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
static char battery_type[32] = "not read";
SYSCTL_STRING(_kern_hakios, OID_AUTO, battery_type, CTLFLAG_RD | CTLFLAG_LOCKED, battery_type, 0,
    "the battery's part number and maker");

static void
type_look(void)
{
	static unsigned tries;
	const uint8_t at = 3;
	uint8_t text[11] = { 0 };

	if (tries >= 6 || !hakios_board_has(HAKIOS_HAS_HAPTIC_DRV2624)) {      /* (its bus: the Pixel 4a's) */
		return;
	}
	tries++;
	if (!hakios_sunfish_i2c(0x50, &at, 1, text, 10)) {
		return;
	}
	for (int i = 0; i < 10; i++) {
		if (text[i] < 0x20 || text[i] > 0x7e) {
			text[i] = '?';
		}
	}
	snprintf(battery_type, sizeof(battery_type), "%s %s", (const char *)text,
	    memcmp(text, "8230015901", 10) == 0 ? "ATL" : memcmp(text, "8230020501", 10) == 0 ? "LSN" : "unknown");
	hakios_say("pm6150_battery: the battery is %s\n", battery_type);
	tries = 6;
}

/* the last one read, for up to a minute of failed readings; then not known */
static int
temperature_kept(uint32_t channel, int *kept, unsigned *missed)
{
	int now = adc_temperature(channel);

	/* (the first conversion after the ADC was enabled gave nothing, 12-22) */
	for (unsigned again = 0; again < 2 && now == NO_TEMPERATURE; again++) {
		now = adc_temperature(channel);
	}

	if (now != NO_TEMPERATURE) {
		*kept = now;
		*missed = 0;
	} else if (++*missed > 60 / PERIOD_SECONDS) {
		*kept = NO_TEMPERATURE;
	}
	return *kept;
}

static bool
usb_suspend(bool on)
{
	uint8_t now;

	if (!read8(USBIN_CMD_IL, &now)) {
		return false;
	}
	if (((now & USBIN_SUSPEND) != 0) == on) {
		return true;
	}
	return write8(USBIN_CMD_IL, on ? (uint8_t)(now | USBIN_SUSPEND) : (uint8_t)(now & ~USBIN_SUSPEND));
}

/*
 * ---- the charging current by the case's warmth ----
 * As Android does it on this phone (thermal-engine-sunfish.conf's FCC-MONITOR, google,thermal-mitigation of the charger's device
 * tree): one step down at each of these, back up a degree lower. The fast charge current (0x1061: 50 mA a step, Linux's
 * qpnp-smb5.c) is only ever lowered from what the bootloader set. battery_warm=0: left alone.
 */
#define FAST_CHARGE_CURRENT     0x1061u
static const struct { short tenths, ma; } warm_steps[] = { {390, 2500}, {405, 2000}, {430, 1500}, {440, 1000}, {460, 500} };
#define WARM_STEPS              (sizeof(warm_steps) / sizeof(warm_steps[0]))
static int charge_most_ma = -1;
SYSCTL_INT(_kern_hakios, OID_AUTO, charge_most_ma, CTLFLAG_RD | CTLFLAG_LOCKED, &charge_most_ma, 0,
    "the charging current allowed now (the case's warmth lowers it), mA; -1: not known");

static void
warm_keep(int tenths)
{
	static unsigned step;
	static int full = -1;
	static uint32_t on = 1;
	uint8_t now, want;
	bool ok = true;

	if (on == 0 || !read8(FAST_CHARGE_CURRENT, &now)) {
		return;
	}
	if (full < 0) {
		PE_parse_boot_argn("battery_warm", &on, sizeof(on));
		full = now;
		hakios_say("pm6150_battery: charged with %d mA at most, less from %d.%d C of the case on\n", 50 * full,
		    warm_steps[0].tenths / 10, warm_steps[0].tenths % 10);
	}
	if (on == 0 || tenths == NO_TEMPERATURE / 10) {
		charge_most_ma = 50 * now;
		return;
	}
	const unsigned was = step;

	while (step < WARM_STEPS && tenths >= warm_steps[step].tenths) {
		step++;
	}
	while (step > 0 && tenths <= warm_steps[step - 1].tenths - 10) {
		step--;
	}
	want = step == 0 ? (uint8_t)full : (uint8_t)MIN(full, warm_steps[step - 1].ma / 50);
	if (now != want) {
		ok = write8(FAST_CHARGE_CURRENT, want);
	}
	charge_most_ma = 50 * (ok ? want : now);
	if (step != was) {
		hakios_say("pm6150_battery: the case %d.%d C: charged with %d mA at most%s\n", tenths / 10, tenths % 10, 50 * want,
		    ok ? "" : ": COULD NOT BE SET");
	}
}

/*
 * ---- battery_limit_mv=N (3600 to 4450): the battery charged to N mV and no further ----
 * For the Pixel 4a's Lishen battery (kern.hakios.battery_type says LSN), which Google charges to 3950 since January 2025
 * because it can overheat; it holds a bit more than half then. The PM6150's float voltage (0x1070: 3.6 V + 10 mV a step,
 * Linux's qpnp-smb5.c) is only ever lowered, and looked at again at each reading. A battery fuller than that is first let
 * down to it with the cable in: USB input suspended from 100 mV above, at rest, on again at the limit. The percentage
 * is then of what the limit leaves: 100 at the limit.
 */
#define FLOAT_VOLTAGE   0x1070u
static uint32_t limit_mv;
static bool limit_drains;
static _Atomic bool measure_runs;
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_limit_mv, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&limit_mv, 0,
    "the voltage the battery is charged to (boot-arg battery_limit_mv; 0: as the bootloader set the charger)");

/*
 * One reading is not enough to begin or to end it: voltage and current are not sampled at one moment, and with the load
 * jumping one said 3916 mV at rest and the next, 10 s later, 4074 (2026-12-22); and the cell comes up some 60 mV in the
 * seconds after a drain. Six in a row do. Up to 100 mV above it is left to the charger, which holds the battery at 3968 mV
 * then while that gives 140 to 160 mA: at 50 the drain began anew a minute after each end.
 */
static void
limit_keep(unsigned mv, int ma, bool external)
{
	const uint8_t want = (uint8_t)((limit_mv - 3600) / 10);
	const int rest = (int)mv - ma * (ma > 0 ? RESISTANCE_CHARGE_MOHM : RESISTANCE_MOHM) / 1000; /* without the load's sag */
	static bool told;
	static unsigned row;            /* readings in a row that ask for the other state */
	uint8_t now;
	bool ok;

	if (limit_mv == 0 || !read8(FLOAT_VOLTAGE, &now)) {
		return;
	}
	ok = now <= want || write8(FLOAT_VOLTAGE, want);
	if (!told) {
		told = true;
		hakios_say("pm6150_battery: charged to %u mV at most: %s (the charger was set to %u mV)\n", limit_mv,
		    ok ? "set" : "COULD NOT BE SET", 3600u + 10u * now);
	}
	if (measure_runs) {
		return;
	}
	if (limit_drains) {
		row = rest <= (int)limit_mv ? row + 1 : 0;
		if (row < 6) {
			(void)usb_suspend(true);        /* (it stays off, whatever else turned it on) */
		} else if (usb_suspend(false)) {
			limit_drains = false;
			row = 0;
			hakios_say("pm6150_battery: down to %d mV at rest: USB input on again\n", rest);
		}
	} else {
		row = external && rest > (int)limit_mv + 100 ? row + 1 : 0;
		if (row >= 6 && usb_suspend(true)) {
			limit_drains = true;
			row = 0;
			hakios_say("pm6150_battery: %d mV at rest: USB input off until it is down to %u\n", rest, limit_mv);
		}
	}
}

static int
current_ma(bool *ok)
{
	uint8_t subtype;
	uint16_t raw;

	*ok = read8(0x4805, &subtype) && (subtype == 3 || subtype == 4) && read16(0x48c2, &raw) && raw != 0x8000;
	if (!*ok) {
		return 0;
	}
	int signed_raw = (raw & 0x8000u) ? (int)raw - 65536 : (int)raw;

	return (int)(-((int64_t)signed_raw * (subtype == 3 ? 152588 : 305176)) / 1000000);
}

extern int (*hakios_sleep_current)(bool *ok);   /* osfmk/arm64/psci_smp.c: read once a second while the system sleeps */

static void
measure_run(__unused void *parameter, __unused wait_result_t result)
{
	int64_t sum = 0;
	unsigned n = 0;
	int low = 1 << 30, high = -(1 << 30);

	if (!usb_suspend(true)) {
		hakios_say("pm6150_battery: measure: USB input could not be suspended\n");
		measure_runs = false;
		thread_terminate(current_thread());
		return;
	}
	hakios_say("pm6150_battery: measure: USB input suspended for %u s, the phone on its battery\n", measure_for);
	delay_for_interval(3, NSEC_PER_SEC);    /* (the current settles) */
	for (unsigned i = 0; i < measure_for; i++) {
		bool ok;
		int ma = current_ma(&ok);

		if (ok) {
			sum += ma;
			n++;
			low = ma < low ? ma : low;
			high = ma > high ? ma : high;
			hakios_say("pm6150_battery: measure: %u s %d mA\n", i, ma);
		}
		delay_for_interval(1, NSEC_PER_SEC);
	}
	for (int tries = 0; tries < 5 && !limit_drains && !usb_suspend(false); tries++) { /* (draining: it stays off) */
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	measure_mean = n ? (int)(sum / n) : 0;
	measure_runs = false;
	hakios_say("pm6150_battery: measure: MEAN %lld mA over %u readings (%d to %d); USB input %s\n",
	    n ? (long long)(sum / n) : 0LL, n, low, high, limit_drains ? "stays off: the battery limit" : "back on");
	thread_terminate(current_thread());
}

/*
 * kern.hakios.bat_measure: writing N (5 to 120) measures now, for N s, as the boot-arg does at its time; reading says
 * the last run's mean (mA), 1 while one runs. Root only.
 */
static int
measure_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	int value = measure_runs ? 1 : measure_mean, changed = 0;
	int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	thread_t thread;

	if (error != 0 || !changed) {
		return error;
	}
	if (value < 5 || value > 120) {
		return EINVAL;
	}
	if (measure_runs) {
		return EBUSY;
	}
	measure_runs = true;
	measure_for = (uint32_t)value;
	if (kernel_thread_start(measure_run, NULL, &thread) != KERN_SUCCESS) {
		measure_runs = false;
		return ENOMEM;
	}
	thread_deallocate(thread);
	return 0;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, bat_measure, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, measure_sysctl, "I",
    "the phone's own draw, measured with the cable in: write the seconds, read mA");

static void
measure_check(void)
{
	uint64_t now;
	thread_t thread;

	if (measure_at == 0 || measure_done) {
		return;
	}
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	if (now / NSEC_PER_SEC < measure_at) {
		return;
	}
	measure_done = true;
	if (!measure_runs && (measure_runs = true, kernel_thread_start(measure_run, NULL, &thread)) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Boot-arg pmic_dump=1: every peripheral of the PM6150 (slave 1) and the PM6150L (slave 5), where PMIC5 keeps its
 * regulators, said once:
 * its type, whether it is ready (STATUS1 bit 7) and enabled (EN_CTL bit 7), and its voltage (VSET, mV). For the
 * battery: which supplies are on that Android leaves off (research/power, 2026-11-19). Reads only.
 */
static void
pmic_dump(void)
{
	static const unsigned slaves[2] = { 1, 5 };     /* (the regulators: the second address of each PMIC) */
	unsigned on = 0;

	for (unsigned s = 0; s < 2; s++) {
		for (unsigned periph = 0x10; periph < 0xc0; periph++) {
			unsigned base = (slaves[s] << 16) | (periph << 8);
			uint8_t type, subtype, status, enable, lo, hi;

			if (!read8(base + 0x04, &type) || type == 0 || type == 0xff || !read8(base + 0x05, &subtype) ||
			    !read8(base + 0x08, &status) || !read8(base + 0x46, &enable)) {
				continue;
			}
			/* PMIC5's regulators: types 0x04 (LDO, HF/FT SMPS on some), 0x1c, 0x1d, 0x21, 0x22, 0x2c (BOB) */
			/* (all of them: the regulators are told apart by their type afterwards) */
			lo = hi = 0;
			read8(base + 0x40, &lo);
			read8(base + 0x41, &hi);
			if ((enable & 0x80) || (status & 0x80)) {
				on++;
			}
			hakios_say("pmic_dump: sid %u periph 0x%02x type 0x%02x/0x%02x status 0x%02x enable 0x%02x %u mV%s\n", slaves[s], periph,
			    type, subtype, status, enable, (unsigned)(lo | hi << 8), (enable & 0x80) || (status & 0x80) ? "  ON" : "");
		}
	}
	hakios_say("pmic_dump: %u regulators on\n", on);
}

/*
 * With pmic_dump=1 too: the chip's power domains (GDSCs, msm-4.14 sdmmagpie-gdsc.dtsi) -- powered (bit 31) or not --
 * for the battery: what the boot loaders left on that Android switches off. A clock controller's registers are read
 * only when GCC says its bus clock runs (CLK_OFF, bit 31 of the branch, clear): reading one without it can hang the bus.
 */
static uint32_t
phys_read32(uint64_t pa)
{
	vm_offset_t page = ml_io_map((vm_offset_t)(pa & ~0x3fffULL), 0x4000);

	return page != 0 ? rd(page + (pa & 0x3fffULL)) : 0xffffffffu;
}

static void
gdsc_dump(void)
{
	static const struct { const char *name; uint64_t pa; uint32_t ahb; } domains[] = {
		{ "pcie_0", 0x16b004, 0 }, { "ufs_phy", 0x177004, 0 }, { "usb30_prim", 0x10f004, 0 },
		{ "vote audio_tbu", 0x17d030, 0 }, { "vote pcie_tbu", 0x17d03c, 0 }, { "vote tbu1", 0x17d034, 0 },
		{ "vote tbu2", 0x17d038, 0 }, { "vote mmnoc_hf0", 0x17d040, 0 }, { "vote mmnoc_hf1", 0x17d048, 0 },
		{ "vote mmnoc_sf", 0x17d044, 0 },
		{ "camera bps", 0xad07004, 0xb008 }, { "camera ife_0", 0xad0a004, 0xb008 }, { "camera ife_1", 0xad0b004, 0xb008 },
		{ "camera ipe_0", 0xad08004, 0xb008 }, { "camera ipe_1", 0xad09004, 0xb008 }, { "camera titan_top", 0xad0c1c4, 0xb008 },
		{ "display mdss_core", 0xaf03000, 0xb00c },
		{ "gpu cx", 0x509106c, 0 }, { "gpu gx", 0x509100c, 0 },
		{ "video mvsc", 0xab00814, 0xb004 }, { "video mvs0", 0xab00874, 0xb004 }, { "video mvs1", 0xab008b4, 0xb004 },
		{ "npu core", 0x9911028, 0x4d004 },
	};

	for (size_t i = 0; i < sizeof(domains) / sizeof(domains[0]); i++) {
		if (domains[i].ahb != 0) {
			uint32_t branch = phys_read32(0x100000 + domains[i].ahb);

			if (branch == 0xffffffffu || (branch & 0x80000000u)) {
				hakios_say("gdsc_dump: %-20s its controller's bus clock is off (GCC %#x = %#x): not read\n", domains[i].name,
				    domains[i].ahb, branch);
				continue;
			}
		}
		uint32_t v = phys_read32(domains[i].pa);

		hakios_say("gdsc_dump: %-20s 0x%08x %s\n", domains[i].name, v, (v & 0x80000000u) ? "POWERED" : "off");
	}
}

/* A curve, between its points. */
static unsigned
percent_at(const unsigned short *curve, unsigned mv)
{
	if (mv <= curve[0]) {
		return sunfish_soc[0];
	}
	for (unsigned i = 1; i < CURVE_POINTS; i++) {
		if (mv <= curve[i]) {
			unsigned low = curve[i - 1], high = curve[i];

			return sunfish_soc[i - 1] + (sunfish_soc[i] - sunfish_soc[i - 1]) * (mv - low) / (high - low);
		}
	}
	return 100;
}

static uint8_t port = 0xff;                     /* bit 4: USB input there; 0xff before the first look */
extern bool (*hakios_sleep_cable)(void);        /* psci_smp.c */
static bool cable_moved(void);

/* kern.hakios.battery_start: the gauge's own values and the first readings after a start (dmesg has lost them by the time one looks) */
#define START_READINGS  20
static char start_log[3200];
static unsigned start_used, start_readings;

static void __printflike(1, 2)
start_note(const char *format, ...)
{
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(start_log + start_used, sizeof(start_log) - start_used, format, arguments);
	va_end(arguments);
	start_used += (unsigned)strlen(start_log + start_used);
}
SYSCTL_STRING(_kern_hakios, OID_AUTO, battery_start, CTLFLAG_RD | CTLFLAG_LOCKED, start_log, 0,
    "the battery gauge's own values and the first readings after the start");

/*
 * Once, at the first reading: what the gauge (qcom,qgauge@4800) and its SDAM (qcom,qg-sdam@b600) hold besides the
 * last sample this driver goes by (msm-4.14 qg-reg.h): the open-circuit voltage the PMIC measured at power-on (S7 PON
 * OCV), the last "good" OCV from a rest (S3), the averaged sample, the percentage Android's gauge left in
 * QG_SOC_MONOTONIC and in the SDAM (valid, percent, OCV, the PMIC RTC's second it was written). Reads only; one line.
 */
static void
gauge_look(void)
{
	uint16_t pon_v = 0, pon_i = 0, good_v = 0, avg_v = 0, avg_i = 0;
	uint8_t status2 = 0, mono = 0xff, valid = 0, soc = 0xff, b[4] = { 0 }, r[4] = { 0 };
	uint32_t sdam_ocv = 0, sdam_time = 0, rtc = 0;

	(void)read16(0x4870, &pon_v);
	(void)read16(0x4872, &pon_i);
	(void)read16(0x4874, &good_v);
	(void)read8(0x4809, &status2);
	(void)read16(0x4880, &avg_v);
	(void)read16(0x4882, &avg_i);
	(void)read8(0x48bf, &mono);
	(void)read8(0xb646, &valid);
	(void)read8(0xb647, &soc);
	if (read_regs(0xb64c, b, 4)) {
		sdam_ocv = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	}
	if (read_regs(0xb654, b, 4)) {
		sdam_time = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
	}
	if (read_regs(0x6048, r, 4)) {          /* (the PM6150 RTC's RDATA0..3) */
		rtc = (uint32_t)r[0] | (uint32_t)r[1] << 8 | (uint32_t)r[2] << 16 | (uint32_t)r[3] << 24;
	}
#define QG_MV(raw)      ((unsigned)(((uint64_t)(raw) * 194637u) / 1000000u))
	start_note("gauge: PON OCV %u mV (%u%%, raw I %#x), S3 good OCV %u mV (%u%%, status2 %#x), average "
	    "%u mV (raw I %#x); Android left QG_SOC_MONOTONIC %u, SDAM valid %u %u%% OCV %u mV, %d s ago\n",
	    QG_MV(pon_v), percent_at(sunfish_mv, QG_MV(pon_v)), pon_i, QG_MV(good_v), percent_at(sunfish_mv, QG_MV(good_v)), status2, QG_MV(avg_v),
	    avg_i, mono, valid, soc, sdam_ocv / 1000, (int)(rtc - sdam_time));
	hakios_say("pm6150_battery: %s", start_log);
#undef QG_MV
}

/* What the screen shows: toward raw by at most 1% per 20 s, never up while discharging nor down while charging. */
static unsigned
smoothed(unsigned raw, int ma, uint64_t now)
{
	int difference;
	int64_t steps;

	if (shown < 0) {
		shown = (int)raw;
		shown_ms = now;
		return raw;
	}
	difference = (int)raw - shown;
	if (difference == 0 || (difference > 0 && ma < -10) || (difference < 0 && ma > 10)) {
		shown_ms = now;
		return (unsigned)shown;
	}
	steps = (int64_t)(now - shown_ms) / 20000;
	if (steps == 0) {
		return (unsigned)shown;
	}
	if (difference > steps) {
		difference = (int)steps;
	} else if (difference < -steps) {
		difference = -(int)steps;
	}
	shown += difference;
	shown_ms += (uint64_t)steps * 20000;
	return (unsigned)shown;
}

/*
 * The voltage and the current of one moment: the current before and after the voltage, until both agree. Read a few registers
 * apart they were not: the voltage under a burst of load with the current from beside it (3588 mV at "-331 mA", the cell at
 * 3.83 V) looked like an empty cell, and the percentage went from 100 to 5 in 45 minutes (2026-12-24). false: the load moved
 * all the time, and the voltage says nothing about the charge.
 */
#define PAIR_TRIES              8
#define PAIR_APART_MA           50
static uint32_t pairs_unsteady;

static bool
read_pair(uint8_t subtype, unsigned *mv, int *ma)
{
	const int unit = subtype == 3 ? 152588 : 305176;        /* nA a count */

	for (unsigned i = 0; i < PAIR_TRIES; i++) {
		uint16_t before, voltage, after;
		int64_t first, second;

		if (!read16(0x48c2, &before) || !read16(0x48c0, &voltage) || !read16(0x48c2, &after) || before == 0x8000 ||
		    after == 0x8000 || voltage == 0x8000) {
			return false;
		}
		/* the PMIC: negative is charging. Here: positive. */
		first = -(int64_t)(int16_t)before * unit / 1000000;
		second = -(int64_t)(int16_t)after * unit / 1000000;
		if (first - second <= PAIR_APART_MA && second - first <= PAIR_APART_MA) {
			*mv = (unsigned)(((uint64_t)voltage * 194637u) / 1000000u);
			*ma = (int)((first + second) / 2);
			return true;
		}
	}
	pairs_unsteady++;
	return false;
}

/* How long the system slept since the last call, ms: the continuous time goes on asleep, the absolute one does not. */
static uint64_t
slept_ms(void)
{
	static uint64_t before;
	uint64_t now, was = before;

	absolutetime_to_nanoseconds(mach_continuous_time() - mach_absolute_time(), &now);
	before = now /= 1000000ULL;
	return was == 0 || now < was ? 0 : now - was;
}

static void
poll_once(void)
{
	struct hakios_battery_state b = { .size = sizeof(b) };
	uint8_t type, present, usb, path, charger, error, temperature, subtype;
	uint16_t raw_voltage, raw_current;
	bool current_valid, external, capable, charging, full, steady = false;
	unsigned mv, state, percent, top;      /* top: what the limit leaves, percent of the whole */
	int ma = 0;

	polls++;
	if (!read8(0x4804, &type) || type != 0x0d || !read8(0x4808, &present) || !(present & 1u) ||
	    !read16(0x48c0, &raw_voltage) || raw_voltage == 0x8000 ||
	    !read8(0x1310, &usb) || !read8(0x110b, &path) || !read8(0x1006, &charger) ||
	    !read8(0x1007, &error) || !read8(0x100d, &temperature)) {
		failures++;
		return;         /* nothing reported: no reading must not look like an empty, or a full, battery */
	}
	mv = (unsigned)(((uint64_t)raw_voltage * 194637u) / 1000000u);
	if (mv < 2800 || mv > 4600) {
		failures++;
		return;
	}
	external = (usb & 0x10u) != 0;
	capable = external && (path & 0x10u) && (path & 1u) && !(path & 0x40u);
	state = charger & 7u;
	charging = capable && state >= 1 && state <= 4 && !(error & 2u) && !(temperature & 0x0cu);
	/* (inhibit, 0, does not by itself mean full; above the limit it does) */
	full = external && !(error & 2u) && (state == 5 || (limit_mv != 0 && state == 0 && mv + 30 >= limit_mv));
	current_valid = read8(0x4805, &subtype) && (subtype == 3 || subtype == 4) && read16(0x48c2, &raw_current) &&
	    raw_current != 0x8000;
	if (current_valid) {
		int signed_raw = (raw_current & 0x8000u) ? (int)raw_current - 65536 : (int)raw_current;

		/* The PMIC: negative is charging. Here: positive. */
		ma = (int)(-((int64_t)signed_raw * (subtype == 3 ? 152588 : 305176)) / 1000000);
		steady = read_pair(subtype, &mv, &ma);
	}
	if (current_valid) {
		hakios_sleep_current = current_ma;      /* (the bus is mapped and the gauge answers) */
		hakios_sleep_cable = cable_moved;
	}
	limit_keep(mv, ma, external);
	top = limit_mv != 0 ? percent_at(sunfish_mv, limit_mv) : 100;
	percent = MIN(100, percent_at(sunfish_mv, mv) * 100 / top);
	if (current_valid) {
		const int64_t full_uah = (int64_t)CAPACITY_MAH * 1000;
		int ocv = (int)mv - ma * (ma > 0 ? RESISTANCE_CHARGE_MOHM : RESISTANCE_MOHM) / 1000;
		const unsigned short *curve = ma > 0 ? sunfish_mv : sunfish_discharge_mv;
		/* (the limit read on the same curve as the cell: 59 and 61 %, a cell at its limit counted as 103) */
		unsigned raw = percent_at(curve, ocv > 0 ? (unsigned)ocv : 0) * top / (limit_mv != 0 ? percent_at(curve, limit_mv) : 100);
		int64_t ocv_uah = full_uah * raw / 100, dt;
		uint64_t now;

		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		now /= 1000000ULL;
		dt = (int64_t)(now - count_ms);
		if (!counting || dt > 10 * 60 * 1000) {
			charge_uah = ocv_uah;
			counting = true;
		} else {
			const uint64_t slept = slept_ms();

			/* asleep: ~150 mA from the battery (measured 2026-12-23), nothing with the cable in */
			if (slept != 0 && !external) {
				charge_uah -= 150000LL * (int64_t)slept / 3600000;
			}
			after_sleep = after_sleep || slept > 30 * 1000;
			charge_uah += (int64_t)ma * 1000 * dt / 3600000;
			/*
			 * Pulled towards what the voltage says (less the cell's resistance) at every reading, not only when the
			 * current is near 0: the phone never is (650-800 mA all night), so the count went its own way for hours
			 * and said 20 % at 2.85 V, the battery empty -- the power cut out with no warning, and Android then said
			 * 13 % (user, 2026-11-29/30). Slowly under load (the resistance is a guess), faster at rest, and hard
			 * near empty: below 10 % by the voltage the count may not stay far above it, so iOS warns and shuts down
			 * itself before the power goes. Under a heavy load the voltage says least, so there the count leads.
			 */
			if (!steady) {
				/* (the count alone, this time) */
			} else if (after_sleep) {
				/*
				 * The cell has rested, so its voltage says more now than at any other time: without a look at it
				 * seven sleeps in a row left the percentage at 56 where ~85 was right (2026-12-24).
				 */
				charge_uah += (ocv_uah - charge_uah) / 4;
				after_sleep = false;
			} else if (raw < 10 && charge_uah > ocv_uah) {
				charge_uah += (ocv_uah - charge_uah) / 4;
			} else {
				charge_uah += (ocv_uah - charge_uah) / (ma > -50 && ma < 50 ? 16 : ma < -900 ? 144 : 48);
			}
		}
		if (full) {
			/* (at the limit it is just that: a first reading under the start's load had it at 115 %, and 100 shown for as long) */
			charge_uah = limit_mv != 0 ? full_uah * top / 100 : MAX(charge_uah, full_uah);
		}
		charge_uah = charge_uah < 0 ? 0 : (charge_uah > full_uah ? full_uah : charge_uah);
		count_ms = now;
		percent = smoothed((unsigned)MIN(100, (charge_uah * 100 + full_uah / 2) / full_uah * 100 / top), ma, now);
		b.charge_uah = (int32_t)MIN(charge_uah, full_uah * top / 100);
		if (start_readings < START_READINGS) {
			start_readings++;
			start_note("%u s: %u mV, %d mA, charger state %u: by the voltage %u%%, counted %u%%, shown %u%%\n", (unsigned)(now / 1000), mv, ma,
			    state, MIN(100, raw * 100 / top), (unsigned)(charge_uah * 10000 / full_uah / top), percent);
		}
	}
	if (full) {
		percent = 100;
	}
	b.percent_hundredths = (int32_t)percent * 100;
	b.voltage_uv = (int32_t)mv * 1000;
	b.current_ua = ma * 1000;
	{
		static int battery = NO_TEMPERATURE, quiet = NO_TEMPERATURE, skin = NO_TEMPERATURE;
		static unsigned battery_missed, quiet_missed, skin_missed;
		static bool no_skin;            /* (never answered: a phone without it, or no channel to it) */

		b.temperature_hundredths = temperature_kept(ADC5_BAT_THERM, &battery, &battery_missed);
		quiet_tenths = temperature_kept(ADC5_QUIET_THERM, &quiet, &quiet_missed) / 10;
		static bool pin_free;

		if (!pin_free) {
			pin_free = true;
			skin_pin_free();
		}
		if (!no_skin) {
			skin_tenths = temperature_kept(ADC5_SKIN_THERM, &skin, &skin_missed) / 10;
			no_skin = skin == NO_TEMPERATURE && skin_missed >= 3;
			if (no_skin) {
				hakios_say("pm6150_battery: the case's sensor does not answer: quiet_therm is taken for it\n");
			}
		}
		const int others = MAX(quiet_tenths, b.temperature_hundredths / 10);
		const int warmth = skin_tenths > others + SKIN_BELIEVED && others != NO_TEMPERATURE / 10 ? others : MAX(skin_tenths, others);

		hakios_thermal_phone(warmth);
		warm_keep(warmth);
	}
	b.present = 1;
	b.external = external;
	b.status = full ? 4 : charging ? 1 : external ? 3 : 2;  /* POWER_SUPPLY_STATUS_* */
	b.full_uah = CAPACITY_MAH * 10 * (int32_t)top;
	b.design_uah = CAPACITY_MAH * 1000;
	hakios_battery_report(&b);
	if (polls % 6 == 1) {
		hakios_say("pm6150_battery: about %u%%, %u mV, %d mA%s, port %s, charger state %u, %s, battery %d C, phone %d C, case %d C (%u reads, %u failed)\n",
		    percent, mv, ma, current_valid ? "" : " (no current reading)", external ? "in use" : "free", state,
		    full ? "full" : charging ? "charging" : external ? "on the port, not charging" : "discharging",
		    b.temperature_hundredths / 100, quiet_tenths / 10, skin_tenths / 10,
		    polls, failures);
	}
}

static void
poll_again(void)
{
	uint64_t deadline;

	clock_interval_to_deadline(PORT_LOOK_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(poll_call, deadline);
}

extern void hakios_usb_port_changed(void);      /* sm7150_usb.c */

/* something feeds the port: a charger or a computer */
bool
hakios_pm6150_port_in_use(void)
{
	return port != 0xff && (port & 0x10u);
}

/* asleep, interrupts off: the port is not as the last look awake left it (reading_due() then finds the same and tells iOS) */
static bool
cable_moved(void)
{
	uint8_t usb;

	return port != 0xff && read8(0x1310, &usb) && (usb & 0x10u) != port;
}

/* Is a whole reading due now? (each half second) */
static bool
reading_due(void)
{
	static uint64_t next_ms, settled_ms;
	uint64_t now;
	uint8_t usb;

	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	now /= NSEC_PER_MSEC;
	if (read8(0x1310, &usb) && (usb & 0x10u) != port) {
		if (port != 0xff) {
			settled_ms = now + PORT_SETTLE_S * 1000;
		}
		port = usb & 0x10u;
		next_ms = now;
		hakios_usb_port_changed();
	}
	if (now < next_ms) {
		return false;
	}
	next_ms = now + (now < settled_ms ? 1000 : PERIOD_SECONDS * 1000);
	return true;
}

static void
poll_run(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	if (arb_core == 0) {
		uint32_t version;

		arb_core = ml_io_map(ARB_CORE_PA, 0x2000);
		arb_cfg = ml_io_map(ARB_CFG_PA, 0x1000);
		arb_obs = ml_io_map(ARB_OBS_PA, 0x10000);
		version = rd(arb_core);
		arb_channels = rd(arb_core + 4) & 0x7ffu;
		if (version < 0x50000000u || version >= 0x70000000u || arb_channels == 0 || arb_channels > 512) {
			hakios_say("pm6150_battery: PMIC arbiter version %#x, %u channels: not one this driver knows\n", version,
			    arb_channels);
			return;
		}
		hakios_say("pm6150_battery: reading the PM6150 every %d s\n", PERIOD_SECONDS);
		/* a run before this one may have stopped while measuring: USB input back on */
		uint8_t cmd;

		if (read8(USBIN_CMD_IL, &cmd) && (cmd & USBIN_SUSPEND)) {
			hakios_say("pm6150_battery: USB input was left suspended: %s\n", usb_suspend(false) ? "on again" : "COULD NOT BE TURNED ON");
		}

	}
	{
		static bool looked;

		if (!looked) {
			looked = true;
			gauge_look();
		}
	}
	if (!reading_due()) {
		poll_again();
		return;
	}
	poll_once();
	type_look();
	measure_check();
	{
		/* (at 90 s: what the kernel says before about a minute does not reach the run's log) */
		static bool dumped;
		uint32_t dump = 0;
		uint64_t now;

		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		if (!dumped && now / NSEC_PER_SEC >= 90 && PE_parse_boot_argn("pmic_dump", &dump, sizeof(dump)) && dump) {
			dumped = true;
			pmic_dump();
			gdsc_dump();
		}
	}
	poll_again();
}

void hakios_pm6150_battery_init(void);

void
hakios_pm6150_battery_init(void)
{
	uint32_t enabled = 0;

	PE_parse_boot_argn("bat_measure", &measure_at, sizeof(measure_at));
	if (!PE_parse_boot_argn("battery_limit_mv", &limit_mv, sizeof(limit_mv)) || limit_mv < 3600 || limit_mv > 4450) {
		limit_mv = 0;
	}
	PE_parse_boot_argn("bat_measure_s", &measure_for, sizeof(measure_for));
	measure_for = measure_for == 0 ? 60 : (measure_for > 120 ? 120 : measure_for);
	if (!PE_parse_boot_argn("pm6150_battery", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	poll_call = thread_call_allocate(poll_run, NULL);
	{
		uint64_t deadline;

		clock_interval_to_deadline(PERIOD_SECONDS, NSEC_PER_SEC, &deadline);     /* (the first one, as before) */
		thread_call_enter_delayed(poll_call, deadline);
	}
}
