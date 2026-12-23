/*
 * Deep idle on sm7150 (boot-arg cpuidle=MASK, off by default): an idle core whose next timer is far enough away is
 * powered down by the firmware (PSCI CPU_SUSPEND, the stock device tree's core power collapse 0x40000003) instead
 * of waiting in WFI, which keeps it clocked and powered. MASK: the XNU cores (cpu numbers) allowed, e.g. 0x40 one
 * core, 0x7f all.
 *
 * Every stock idle state is local-timer-stop: a powered-down core loses its generic timer, so each core has a wake
 * timer of its own, a frame of the SoC's memory-mapped timer (timer-mem 0x17c20000, frames 0-6 at 0x17c21000 +
 * 0x2000 n, physical timer on SPI 8, 9-14), its interrupt routed to that core (the GIC wakes a powered-down core
 * for an interrupt routed to it).
 *
 * The way back (osfmk/arm64/psci_smp.c psci_smp_cpu_suspend): the firmware starts the core at the loader's stub
 * (its keys), then the kernel's reset vector, resume_idle_cpu, arm_init_idle_cpu (timer, event stream), our
 * resumed half (GIC CPU interface, the frame disarmed) and cpu_idle_exit(TRUE) -- back into machine_idle's caller.
 *
 * The next timer alone is not enough: a core is woken for much else (another core's IPI for a thread made runnable,
 * a device), and powered down then it pays the exit (about 1 ms) for nothing. Measured 12-18: cpu2 powered down
 * 10488 times for 0.71 ms each, against 3.2 ms to be worth it, and a mach message round trip between two threads
 * took 143 us (41 us with the other cores kept busy). So, as Linux's menu governor does, each core keeps how long its
 * last IDLE_HISTORY idles really lasted (WFI ones too) and powers down only while fewer than half of them were too
 * short to be worth it.
 *
 * kern.hakios.cpuidle: per core, the idles seen, those powered down (and for how long), those the firmware ended
 * early or refused, those too short to be worth it by the next timer, and those kept in WFI by the core's recent
 * idles. Nothing is logged per idle.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/input.h>

#include "board.h"
#include "log.h"

#define tell hakios_say

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern kern_return_t gic_v3_spi_route_cpu(uint32_t intid, int cpu);
extern void gic_v3_irq_cpu_resume(void);
extern int64_t psci_smp_cpu_suspend(uint32_t power_state);
extern int64_t psci_smp_features(uint32_t function);
/* osfmk/arm64/cpu.c cpu_idle and osfmk/arm/arm_init.c arm_init_idle_cpu: this core's number, its next timer, big or not */
extern void (*hakios_idle_enter)(int cpu, uint64_t deadline, bool big);
extern void (*hakios_idle_resumed)(int cpu);
extern void hakios_cpu_wakes(int cpu, uint64_t *irq, uint64_t *timer, uint64_t sigp[13]);

#define IDLE_CORES              7
#define TIMER_CTL_BASE          0x17c20000ul
#define TIMER_FRAME(n)          (0x17c21000ul + 0x2000ul * (n))
#define CNTACR(n)               (0x40 + 4 * (n))
#define CNTP_CVAL_LO            0x20
#define CNTP_CVAL_HI            0x24
#define CNTP_TVAL               0x28
#define CNTP_CTL                0x2c
#define CNTP_CTL_ENABLE         1u
#define FRAME_HZ                19200000ull
#define POWER_COLLAPSE          0x40000003u     /* little-/big-power-collapse (ACK sm7150.dtsi idle-states) */
#define PSCI_CPU_SUSPEND_FN     0xC4000001u

/* entry + exit latency + minimum residency of the stock states, us; and the exit latency woken ahead by */
#define LITTLE_WORTH_US         (549 + 901 + 1774)
#define LITTLE_EXIT_US          901
#define BIG_WORTH_US            (523 + 1244 + 2207)
#define BIG_EXIT_US             1244

struct idle_core {
	uint64_t idles, downs, early, refused, short_ones, recent_short;
	uint64_t down_ns, down_at;
	uint64_t recent[8];                     /* the last IDLE_HISTORY idles' lengths, mach time */
	unsigned recent_at;
	int64_t last_rc;
	uint64_t gap[8];                        /* idles by the time to the next timer (HIST_US) */
	vm_offset_t frame;
	bool ready;
} __attribute__((aligned(64)));

#define IDLE_HISTORY            8

static struct idle_core idle_cores[IDLE_CORES];
static uint32_t idle_mask;
static uint64_t little_worth_abs, big_worth_abs;
static const uint32_t HIST_US[7] = { 250, 500, 1000, 2000, 4000, 10000, 50000 };
static uint64_t hist_abs[7];

static inline void
frame_disarm(struct idle_core *c)
{
	*(volatile uint32_t *)(c->frame + CNTP_CTL) = 0;
	(void)*(volatile uint32_t *)(c->frame + CNTP_CTL);
}

/* the wake timer's interrupt, should it be taken (the core woke for something else first and it fired after) */
static void
frame_interrupt(void *context, uint32_t intid __unused)
{
	frame_disarm(context);
}

static inline void
recent_note(struct idle_core *c, uint64_t length)
{
	c->recent[c->recent_at++ % IDLE_HISTORY] = length;
}

/* whether at least half of the core's last idles were shorter than WORTH */
static inline bool
recent_short(const struct idle_core *c, uint64_t worth)
{
	unsigned n = 0;

	for (unsigned i = 0; i < IDLE_HISTORY; i++) {
		n += c->recent[i] < worth;
	}
	return n >= IDLE_HISTORY / 2;
}

static void
idle_enter(int cpu, uint64_t deadline, bool big)
{
	struct idle_core *c;
	uint64_t now, ns, ticks;
	int64_t rc;

	if (cpu < 0 || cpu >= IDLE_CORES || !(idle_mask & (1u << cpu)) || !idle_cores[cpu].ready) {
		__builtin_arm_wfi();
		return;
	}
	c = &idle_cores[cpu];
	c->idles++;
	now = mach_absolute_time();
	{
		const uint64_t gap = deadline > now ? deadline - now : 0;
		unsigned b = 0;

		while (b < 7 && gap >= hist_abs[b]) {
			b++;
		}
		c->gap[b]++;
	}
	if (deadline <= now || deadline - now < (big ? big_worth_abs : little_worth_abs)) {
		c->short_ones++;
		__builtin_arm_wfi();
		recent_note(c, mach_absolute_time() - now);
		return;
	}
	if (recent_short(c, big ? big_worth_abs : little_worth_abs)) {
		c->recent_short++;
		__builtin_arm_wfi();
		recent_note(c, mach_absolute_time() - now);
		return;
	}
	absolutetime_to_nanoseconds(deadline - now, &ns);
	ns -= (big ? BIG_EXIT_US : LITTLE_EXIT_US) * 1000ull;
	ticks = ns / 1000ull * (FRAME_HZ / 1000000ull) + (ns % 1000ull) * (FRAME_HZ / 1000000ull) / 1000ull;
	if (ticks > 0x7fffffffull) {
		ticks = 0x7fffffffull;
	}
	*(volatile uint32_t *)(c->frame + CNTP_TVAL) = (uint32_t)ticks;
	*(volatile uint32_t *)(c->frame + CNTP_CTL) = CNTP_CTL_ENABLE;
	__builtin_arm_dsb(15);   /* dsb sy */
	c->down_at = now;
	rc = psci_smp_cpu_suspend(POWER_COLLAPSE);
	/* here only when the core did not power down: ended early (0) or refused (< 0) */
	frame_disarm(c);
	recent_note(c, mach_absolute_time() - now);
	if (rc == 0) {
		c->early++;
	} else {
		c->refused++;
		c->last_rc = rc;
	}
}

/*
 * The system's sleep (osfmk/arm64/psci_smp.c psci_smp_sleep_boot_cpu(), hakios_sleep_core): the boot processor powered down
 * between its looks. Its frame of the timer is 0, the one the cores' idle leaves alone (it is not in cpuidle's mask). It
 * goes down from the middle of a loop and has to come back to it: what the loop's code expects a call to leave alone
 * (x19-x30, sp, d8-d15) is put into memory, the reset path brings the processor up as after an idle -- on a stack
 * of its own, the loop is on the interrupt stack (hakios_sleep_reset_handler()) -- and idle_resumed() goes back into the loop from there, as if the call returned 1.
 */
extern int64_t hakios_sleep_suspend(uint64_t *context, uint32_t power_state);
extern void hakios_sleep_resume(uint64_t *context) __attribute__((noreturn));
__asm__ (
	".text\n"
	".p2align 2\n"
	".globl _hakios_sleep_suspend\n"
	"_hakios_sleep_suspend:\n"
	"	stp x19, x20, [x0]\n"
	"	stp x21, x22, [x0, #16]\n"
	"	stp x23, x24, [x0, #32]\n"
	"	stp x25, x26, [x0, #48]\n"
	"	stp x27, x28, [x0, #64]\n"
	"	stp x29, x30, [x0, #80]\n"
	"	mov x9, sp\n"
	"	str x9, [x0, #96]\n"
	"	stp d8, d9, [x0, #112]\n"
	"	stp d10, d11, [x0, #128]\n"
	"	stp d12, d13, [x0, #144]\n"
	"	stp d14, d15, [x0, #160]\n"
	"	mov w0, w1\n"
	"	b _psci_smp_cpu_suspend\n"
	".p2align 2\n"
	".globl _hakios_sleep_resume\n"
	"_hakios_sleep_resume:\n"
	"	ldp x19, x20, [x0]\n"
	"	ldp x21, x22, [x0, #16]\n"
	"	ldp x23, x24, [x0, #32]\n"
	"	ldp x25, x26, [x0, #48]\n"
	"	ldp x27, x28, [x0, #64]\n"
	"	ldp x29, x30, [x0, #80]\n"
	"	ldr x9, [x0, #96]\n"
	"	ldp d8, d9, [x0, #112]\n"
	"	ldp d10, d11, [x0, #128]\n"
	"	ldp d12, d13, [x0, #144]\n"
	"	ldp d14, d15, [x0, #160]\n"
	"	mov sp, x9\n"
	"	mov x0, #1\n"
	"	ret\n"
);

extern int64_t (*hakios_sleep_core)(uint64_t ticks);
extern uint32_t hakios_sleep_deep, hakios_sleep_brought_by;
extern void hakios_sleep_reset_handler(bool idle);
extern void gic_v3_irq_sleep_only(uint32_t intid);
extern void gic_v3_irq_sleep_all(void);
#define SLEEP_CORE              0
#define SLEEP_INTID             (32 + 8 + SLEEP_CORE)

/*
 * And the core the loader watches from (sleep_deep's SLEEP_LOADER_TOO): it powers itself down, every five seconds up again
 * for a look at this kernel's signs of life. Its timer is the frame of cpu 1, which is switched off then; the frame's
 * interrupt goes to that core for as long. Run out early, the frame brings the core back at once.
 */
#define SLEEP_LOADER_TOO        0x00000100u     /* (not a bit of any power state here) */
#define LOADER_FRAME            1
#define LOADER_MPIDR            0
extern void hakios_sleep_park(uint64_t timer, uint64_t state);
extern bool hakios_sleep_parked(void);
extern void hakios_sleep_parks(uint64_t *parks, uint64_t *misses, int64_t *rc);
extern void hakios_sleep_loader(bool asleep);
extern void gic_v3_spi_route_mpidr(uint32_t intid, uint32_t mpidr);
#define SLEEP_GROUP             0x01000000u     /* a power state's: of the group of cores, not of the core alone */
#define PSCI_DENIED             (-3)
#define SLEEP_CHIP              0x00002000u     /* ... and the chip may follow ("cx-off"): the RSC has to know when to be back */
extern int hakios_rpmh_wake_at(uint64_t ticks);         /* sm7150_rpmh.c */
extern int hakios_rpmh_sleep_sets(bool on);
static uint32_t group_downs, group_denied, wake_untold;
static bool loader_parked;
static uint32_t loader_late;            /* wakes after which it still held the frame, 100 ms on */

static uint64_t sleep_context[22] __attribute__((aligned(16)));
static volatile bool sleep_is_down;
static bool sleep_begun;

static void
loader_park(void)
{
	if (!(hakios_sleep_deep & SLEEP_LOADER_TOO) || !idle_cores[LOADER_FRAME].ready) {
		return;
	}
	frame_disarm(&idle_cores[LOADER_FRAME]);
	gic_v3_spi_route_mpidr(SLEEP_INTID + LOADER_FRAME, LOADER_MPIDR);
	hakios_sleep_park(TIMER_FRAME(LOADER_FRAME), POWER_COLLAPSE + 1);       /* (with its rail) */
	hakios_sleep_loader(true);
	loader_parked = true;
}

static void
loader_unpark(void)
{
	struct idle_core *c = &idle_cores[LOADER_FRAME];
	uint64_t until;

	if (!loader_parked) {
		return;
	}
	loader_parked = false;
	hakios_sleep_loader(false);
	__builtin_arm_dsb(15);
	*(volatile uint32_t *)(c->frame + CNTP_TVAL) = 0;
	*(volatile uint32_t *)(c->frame + CNTP_CTL) = CNTP_CTL_ENABLE;
	__builtin_arm_dsb(15);
	until = __builtin_arm_rsr64("CNTVCT_EL0") + FRAME_HZ / 10;
	while (hakios_sleep_parked() && __builtin_arm_rsr64("CNTVCT_EL0") < until) {
		__builtin_arm_isb(15);
	}
	if (hakios_sleep_parked()) {
		loader_late++;
	}
	hakios_sleep_park(0, 0);
	frame_disarm(c);
	(void)gic_v3_spi_route_cpu(SLEEP_INTID + LOADER_FRAME, LOADER_FRAME);
}

/* for kern.hakios.sleep_deep_loader */
static int
sysctl_sleep_loader SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[320];
	uint64_t parks, misses;
	int64_t rc;

	hakios_sleep_parks(&parks, &misses, &rc);
	snprintf(out, sizeof(out), "the loader's core: powered down %llu times, not %llu (the last answer then %lld); late back %u times; "
	    "the group asked down %u times, denied %u; not asked for the chip %u times (no wake time)", parks, misses, rc, loader_late,
	    group_downs, group_denied, wake_untold);
	return SYSCTL_OUT(req, out, strlen(out) + 1);
}

static uint64_t
frame_until(const struct idle_core *c)
{
	return (uint64_t)*(volatile uint32_t *)(c->frame + CNTP_CVAL_HI) << 32 | *(volatile uint32_t *)(c->frame + CNTP_CVAL_LO);
}

/* the first of the two wake timers, this processor's (just set) and the loader's core's (its next look), as the chip's time to be back */
static bool
chip_wake_at(const struct idle_core *c, uint64_t ticks)
{
	const struct idle_core *l = &idle_cores[LOADER_FRAME];
	const uint64_t own = frame_until(c), now = own - MIN(ticks, 0x7fffffffull);
	uint64_t at = own;

	if (loader_parked && (*(volatile uint32_t *)(l->frame + CNTP_CTL) & CNTP_CTL_ENABLE)) {
		at = MIN(at, frame_until(l));
	}
	/* (too close to be worth the way down, 3.6 ms, or no way to tell it: not that state) */
	return at > now + FRAME_HZ / 50 && hakios_rpmh_wake_at(at) == 0;
}

static int64_t
sleep_core(uint64_t ticks)
{
	struct idle_core *c = &idle_cores[SLEEP_CORE];
	uint32_t state = hakios_sleep_deep & ~SLEEP_LOADER_TOO;
	int64_t rc;

	if (ticks == 0) {
		if (sleep_begun) {
			sleep_begun = false;
			loader_unpark();
			if (state & SLEEP_CHIP) {
				(void)hakios_rpmh_sleep_sets(false);
				(void)hakios_rpmh_wake_at(0);
			}
			frame_disarm(c);
			gic_v3_irq_sleep_all();
			hakios_sleep_reset_handler(false);
		}
		return 0;
	}
	if (!sleep_begun) {
		sleep_begun = true;
		gic_v3_irq_sleep_only(SLEEP_INTID);
		hakios_sleep_reset_handler(true);
		if (state & SLEEP_CHIP) {
			(void)hakios_rpmh_sleep_sets(true);
		}
		loader_park();
	}
	/* (the processor's own timer quiet: the way back switches it on again, and what it was last set for is long past) */
	__builtin_arm_wsr64("CNTV_CTL_EL0", 2);
	__builtin_arm_isb(15);
	*(volatile uint32_t *)(c->frame + CNTP_TVAL) = ticks > 0x7fffffffull ? 0x7fffffffu : (uint32_t)ticks;
	*(volatile uint32_t *)(c->frame + CNTP_CTL) = CNTP_CTL_ENABLE;
	if ((state & SLEEP_CHIP) && !chip_wake_at(c, ticks)) {
		wake_untold++;
		state = POWER_COLLAPSE + 1;
	}
	sleep_is_down = true;
	__builtin_arm_dsb(15);   /* dsb sy */
	rc = hakios_sleep_suspend(sleep_context, state);
	if (rc == PSCI_DENIED && (state & SLEEP_GROUP)) {
		/*
		 * The group's state is for the last core up only, and the loader's is up for a look, or not yet down: this
		 * one alone then, and the group the next time.
		 */
		group_denied++;
		rc = hakios_sleep_suspend(sleep_context, POWER_COLLAPSE + 1);
	} else if (rc == 1 && (state & SLEEP_GROUP)) {
		group_downs++;
	}
	sleep_is_down = false;
	frame_disarm(c);
	return rc;
}

static void
idle_resumed(int cpu)
{
	struct idle_core *c;
	uint64_t ns;

	gic_v3_irq_cpu_resume();
	if (cpu == SLEEP_CORE && sleep_is_down) {
		hakios_sleep_brought_by = __builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xffffff;
		hakios_sleep_resume(sleep_context);
	}
	if (cpu < 0 || cpu >= IDLE_CORES || !idle_cores[cpu].ready) {
		return;
	}
	c = &idle_cores[cpu];
	frame_disarm(c);
	c->downs++;
	recent_note(c, mach_absolute_time() - c->down_at);
	absolutetime_to_nanoseconds(mach_absolute_time() - c->down_at, &ns);
	c->down_ns += ns;
}

/* Each core's frame, its interrupt attached (level, as the device tree has it) and then routed to that core. */
static void
idle_core_setup(int cpu)
{
	struct idle_core *c = &idle_cores[cpu];
	const uint32_t intid = 32 + 8 + (uint32_t)cpu;         /* frame 0: SPI 8; frames 1-6: SPI 9-14 */
	kern_return_t kr;

	c->frame = ml_io_map(TIMER_FRAME(cpu), 0x1000);
	frame_disarm(c);
	kr = gic_v3_spi_attach(intid, false, frame_interrupt, c);
	if (kr == KERN_SUCCESS) {
		kr = gic_v3_spi_route_cpu(intid, cpu);
	}
	if (kr != KERN_SUCCESS) {
		tell("cpuidle: cpu %d: its wake timer's interrupt %u not attached (%d): it stays in WFI\n", cpu, intid, kr);
		return;
	}
	c->ready = true;
}

void
hakios_cpuidle_start(void)
{
	const struct hakios_board *board = hakios_board();
	vm_offset_t ctl;
	int64_t features;
	int cpus = ml_get_max_cpu_number() + 1;

	PE_parse_boot_argn("cpuidle", &idle_mask, sizeof(idle_mask));
	if (idle_mask == 0) {
		return;
	}
	if (board == NULL || board->soc == NULL || strcmp(board->soc, "sm7150") != 0) {
		tell("cpuidle: only on sm7150 (its timer-mem and idle states): off\n");
		idle_mask = 0;
		return;
	}
	features = psci_smp_features(PSCI_CPU_SUSPEND_FN);
	if (features < 0 || !(features & 2)) {
		tell("cpuidle: the firmware's CPU_SUSPEND: features %lld (wanted: there, extended StateID): off\n", features);
		idle_mask = 0;
		return;
	}
	nanoseconds_to_absolutetime(LITTLE_WORTH_US * 1000ull, &little_worth_abs);
	nanoseconds_to_absolutetime(BIG_WORTH_US * 1000ull, &big_worth_abs);
	for (int b = 0; b < 7; b++) {
		nanoseconds_to_absolutetime(HIST_US[b] * 1000ull, &hist_abs[b]);
	}
	ctl = ml_io_map(TIMER_CTL_BASE, 0x1000);
	if (cpus > IDLE_CORES) {
		cpus = IDLE_CORES;
	}
	for (int cpu = 0; cpu < cpus; cpu++) {
		*(volatile uint32_t *)(ctl + CNTACR(cpu)) = 0x3f;
		if (idle_mask & (1u << cpu)) {
			idle_core_setup(cpu);
		}
	}
	if (!(idle_mask & (1u << SLEEP_CORE)) && !idle_cores[SLEEP_CORE].ready) {
		idle_core_setup(SLEEP_CORE);            /* (its frame alone: idle_enter() goes by the mask) */
		if (idle_cores[SLEEP_CORE].ready) {
			hakios_sleep_core = sleep_core;
		}
	}
	hakios_idle_resumed = idle_resumed;
	__builtin_arm_dmb(11);   /* dmb ish */
	hakios_idle_enter = idle_enter;
	tell("cpuidle: on for cores %#x of %d (CPU_SUSPEND features %#llx): power collapse when the next timer is %u/%u us away\n",
	    idle_mask, ml_get_max_cpu_number() + 1, features, LITTLE_WORTH_US, BIG_WORTH_US);
}

static int
sysctl_cpuidle SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char out[IDLE_CORES * 400];
	size_t at = 0;

	out[0] = 0;
	for (int cpu = 0; cpu < IDLE_CORES && at < sizeof(out); cpu++) {
		const struct idle_core *c = &idle_cores[cpu];

		if (!c->ready) {
			continue;
		}
		at += (size_t)snprintf(out + at, sizeof(out) - at, "cpu%d idles %llu down %llu (%llu ms) early %llu refused %llu (%lld) short %llu recent %llu\n",
		    cpu, c->idles, c->downs, c->down_ns / 1000000, c->early, c->refused, c->last_rc, c->short_ones,
		    c->recent_short);
		if (at < sizeof(out)) {
			at += (size_t)snprintf(out + at, sizeof(out) - at,
			    "  next timer <0.25 %llu <0.5 %llu <1 %llu <2 %llu <4 %llu <10 %llu <50 %llu more %llu (ms)\n",
			    c->gap[0], c->gap[1], c->gap[2], c->gap[3], c->gap[4], c->gap[5], c->gap[6], c->gap[7]);
		}
		if (at < sizeof(out)) {
			uint64_t irq, timer, sg[13];

			hakios_cpu_wakes(cpu, &irq, &timer, sg);
			at += (size_t)snprintf(out + at, sizeof(out) - at,
			    "  interrupts %llu timer %llu; from other cores: none %llu maint %llu xcall %llu ast %llu imm %llu timerlocal %llu deferred %llu\n",
			    irq, timer, sg[12], sg[0], sg[2], sg[3], sg[9], sg[10], sg[11]);
		}
	}
	return SYSCTL_OUT(req, out, strlen(out) + 1);
}

SYSCTL_DECL(_kern_hakios);

/* kern.hakios.sleep_deep: the power state the boot processor sleeps in: 0 WFI, or one of the stock device tree's for a core */
static int
sysctl_sleep_deep SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	unsigned value = hakios_sleep_deep;
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	/* (0x41000044: the group's L3 cache too, "l3-pc"; only with the loader's core down as well) */
	if (value != 0 && (value & ~SLEEP_LOADER_TOO) != 0x40000003u && (value & ~SLEEP_LOADER_TOO) != 0x40000004u &&
	    value != (0x41000044u | SLEEP_LOADER_TOO) && value != (0x41000244u | SLEEP_CHIP | SLEEP_LOADER_TOO)) {
		return EINVAL;
	}
	/* (0x41002244: "cx-off"; here, not in the sleep, the registers are mapped and looked at) */
	if ((value & SLEEP_CHIP) && hakios_rpmh_wake_at(0) != 0) {
		return ENOTSUP;
	}
	if (value != 0 && hakios_sleep_core == NULL) {
		return ENOTSUP;
	}
	hakios_sleep_deep = value;
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_deep, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sleep_deep, "IU",
    "the boot processor powered down in the system's sleep: 0 no (WFI), 1073741827 power collapse, 1073741828 with its rail; + 256 the loader's core too; 1090519364 all of them and the L3 cache; 1090528068 and the chip may follow");
SYSCTL_PROC(_kern_hakios, OID_AUTO, sleep_deep_loader, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_sleep_loader, "A",
    "how the loader's core did in the system's sleeps");

extern size_t hakios_wakewho_print(char *out, size_t size);     /* osfmk/kern/timer_call.c, boot-arg wakewho=1 */

static int
sysctl_wakewho SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t size = 32768;
	char *out = kalloc_data(size, Z_WAITOK | Z_ZERO);
	int error;

	if (out == NULL) {
		return ENOMEM;
	}
	hakios_wakewho_print(out, size - 1);
	error = SYSCTL_OUT(req, out, strlen(out) + 1);
	kfree_data(out, size);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, wakewho, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_wakewho, "A",
    "boot-arg wakewho=1: the timer callouts that ran most on each core (unslid addresses)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpuidle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_cpuidle, "A",
    "deep idle per core: idles, powered down (time), ended early, refused (last error), too short");
