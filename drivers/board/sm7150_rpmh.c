/*
 * SWEET PM6150L L11C bring-up; see report.md for DT and source evidence.
 * Sole XNU apps-DRV owner, called from thread context with deep idle disabled.
 * No SPMI writes, GIC handler, or timeout recovery; the sleep and wake sets only for the chip's sleep (sleep_drop).
 *
 * Also the memory's bandwidth vote (hakios_rpmh_ddr_vote, sunfish, boot-arg ddr): as HakiOS
 * (OOSEX GANG, hk_cpufreq.c ddr_raise(), "metal" branch, APSL 2.0), the most bandwidth there is on
 * the bus clock managers of the memory controller (MC0) and of the shared hub in front of it (SH0),
 * and the memory kept on for the application processor (ACV bit 3), as Linux's interconnect driver
 * votes for a busy GPU (icc-bcm-voter.c: commit, valid, 14-bit average and peak). The BCM takes the
 * highest of its levels the vote reaches. The same ACTIVE TCS sender as the L11C vote.
 */
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int hakios_rpmh_vreg_enable(const char *res, unsigned mv);
int hakios_rpmh_vreg_set(const char *res, unsigned mv);
int hakios_rpmh_vreg_off(const char *res);
int hakios_rpmh_rfclk_enable(const char *res);
int hakios_rpmh_ddr_vote(uint32_t vote, bool send);
int hakios_rpmh_crypto_vote(uint32_t vote);
int hakios_rpmh_arc_votes(const char *const *res, const uint32_t *level, unsigned n);

/* Live downstream DT has two positional reg entries, no reg-names. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_PA       0x18220d00u
#define RH_TCS_SIZE     0x3000u
#define RH_DICT_PA      0x0c3f000cu
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_READ         (8u | (1u << 8))        /* (no write bit: the answer is in RH_ANSWER) */
#define RH_ANSWER       0x40u
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_ARC          3u
#define RH_VRM          4u
#define RH_BCM          5u
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_dict, rh_db;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static unsigned rh_lock;
static bool rh_poisoned;

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("rpmh: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	if (!rh_rsc) {
		rh_rsc = ml_io_map(RH_RSC_PA, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map(RH_TCS_PA, RH_TCS_SIZE);
	}
	if (!rh_dict) {
		rh_dict = ml_io_map(RH_DICT_PA, 8);
	}
	if (!rh_rsc || !rh_tcs || !rh_dict) {
		printf("rpmh: RSC/locator mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("rpmh: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    RH_RSC_PA, RH_TCS_PA, RH_DRV, id, solver, config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("rpmh: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		uint32_t pa = rh_read(rh_dict, 0);
		uint32_t size = rh_read(rh_dict, 4);
		printf("rpmh: cmd-db locator=%#x pa=%#x size=%#x\n", RH_DICT_PA, pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("rpmh: invalid cmd-db locator\n");
			return EINVAL;
		}
		rh_db = ml_io_map(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("rpmh: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("rpmh: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

static int
rh_lookup(const char *res, unsigned type, uint32_t *address)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("rpmh: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if (slave != type || (addr >> 16) != type || (addr & (type == RH_VRM ? 15u : 3u)) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("rpmh: invalid %s entry for %s\n", type == RH_VRM ? "VRM" : "BCM", res);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("rpmh: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches != 1) {
		printf("rpmh: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	/* Idle alone is insufficient: a sleep/wake payload can be armed and idle. */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    rh_read(rh_tcs, b + RH_CONTROL) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

/* Up to rh_ncpt writes with response, or reads into ANSWERS, through one free ACTIVE TCS; waits for RPMh to complete them. */
static int
rh_transfer(const uint32_t *addresses, const uint32_t *values, uint32_t *answers, unsigned n, const char *what)
{
	const bool loud = answers == NULL;      /* (reads come forty at a time: only their failures are said) */
	int chosen = -1;

	if (n == 0 || n > rh_ncpt || n > 3) {
		return EINVAL;
	}
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		if (loud) {
			printf("rpmh: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
			    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
			    enabled, rh_read(rh_tcs, b + RH_WAIT));
		}
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			for (unsigned k = 0; k < n; ++k) {
				if ((enabled & (1u << c)) &&
				    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~3u) == (addresses[k] & ~3u)) {
					printf("rpmh: conflicting inherited %s request in TCS%u\n", what, t);
					return EBUSY;
				}
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("rpmh: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	uint32_t mask = (1u << n) - 1u;
	if (loud) {
		printf("rpmh: TCS%u ACTIVE %s: %u commands, irq-enable=%#x\n", t, what, n, irq_en);
	}
	for (unsigned c = 0; c < n; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (loud) {
			printf("rpmh:   addr=%#x data=%#x\n", addresses[c], values[c]);
		}
		if (!rh_sync(cmd + RH_MSGID, answers != NULL ? RH_READ : RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, addresses[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, mask) || !rh_sync(b + RH_ENABLE, mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	(void)rh_read(rh_tcs, b + RH_CONTROL);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < n; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/*
		 * A fresh IRQ or observed execution transition excludes stale CMD_STATUS. So does time: the set is at work
		 * at once after the trigger (read back above), and an answer that was there before the first look here was
		 * taken for a stale one until the timeout, and no vote went out any more (Pixel 4a, 2026-12-23).
		 */
		progress |= idle == 0 || !complete || us >= 50;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	if (loud || !done) printf("rpmh: TCS%u done=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("rpmh: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	for (unsigned c = 0; answers != NULL && c < n; ++c) {
		answers[c] = rh_read(rh_tcs, b + RH_ANSWER + c * RH_CMD_STRIDE);
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	if (loud) {
		printf("rpmh: %s ACTIVE vote complete\n", what);
	}
	return 0;
}

static int
rh_send(const uint32_t *addresses, const uint32_t *values, unsigned n, const char *what)
{
	return rh_transfer(addresses, values, NULL, n, what);
}

/* a rail's levels as RPMh lists them (cmd-db's data for it, up to 16): a vote is the PLACE of a level in this list */
static unsigned
rh_levels(const char *res, uint16_t levels[16])
{
	uint32_t key[2] = {0, 0};

	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	for (unsigned i = 0; i < 8; ++i) {
		const uint32_t h = 8u + 16u * i;

		if (rh_db16(h) != RH_ARC) {
			continue;
		}
		for (unsigned j = 0; j < rh_db16(h + 6); ++j) {
			const uint32_t e = RH_DB_HEADER + rh_db16(h + 2) + RH_DB_ENTRY * j;
			const uint32_t data = RH_DB_HEADER + rh_db16(h + 4) + rh_db16(e + 22);
			unsigned n = 0;

			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			for (; n < 16 && n < rh_db16(e + 20) / 2u; n++) {
				levels[n] = (uint16_t)rh_db16(data + 2 * n);
				if (n > 0 && levels[n] == 0) {
					break;          /* (padding) */
				}
			}
			return n;
		}
	}
	return 0;
}

/*
 * When the chip has to be awake again, for the states in which the processors' own timers and the GIC are off too: the
 * RSC gives it to the PDC as the last processor goes down (vendor drivers/soc/qcom/system_pm.c setup_wakeup and
 * qcom-rpmh-mailbox.c __tcs_write_hidden: the words beside the addresses of the PDC's timer, 0x4514 and 0x4510). In the
 * system counter's ticks; 0: none. EIO: these are not the registers they are taken for, and nothing was written.
 * For the last processor up, interrupts off; the first call maps, so it comes before that (hakios_rpmh_wake_at(0)).
 */
#define RH_WAKE_HI_ADDR 0x34u
#define RH_WAKE_HI      0x38u
#define RH_WAKE_LO_ADDR 0x3cu
#define RH_WAKE_LO      0x40u
#define RH_WAKE_VALID   (1u << 31)

int
hakios_rpmh_wake_at(uint64_t ticks)
{
	static vm_offset_t rsc;

	if (rsc == 0 && (rsc = ml_io_map(RH_RSC_PA, 0x100)) == 0) {
		return EIO;
	}
	if ((rh_read(rsc, RH_WAKE_HI_ADDR) & 0xffffu) != 0x4514u || (rh_read(rsc, RH_WAKE_LO_ADDR) & 0xffffu) != 0x4510u) {
		return EIO;
	}
	rh_write(rsc, RH_WAKE_HI, ticks == 0 ? 0 : ((uint32_t)(ticks >> 32) & 0xffffffu) | RH_WAKE_VALID);
	rh_write(rsc, RH_WAKE_LO, (uint32_t)ticks);
	return rh_read(rsc, RH_WAKE_LO) == (uint32_t)ticks ? 0 : EIO;
}

int
hakios_rpmh_vreg_enable(const char *res, unsigned mv)
{
	/* Board-specific helper: do not apply PMIC5-LDO policy to arbitrary resources. */
	if (!res || strcmp(res, "ldoc11") || mv < 2950 || mv > 3400) {
		printf("rpmh: expected ldoc11 and 2950..3400 mV\n");
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_poisoned) {
		printf("rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, RH_VRM, &address);
	}
	if (!error) {
		/* HPM (raw 7) is supported by this PMIC5 LDO; enable comes last. */
		const uint32_t addresses[3] = {address, address + 8, address + 4};
		const uint32_t values[3] = {mv, 7, 1};
		error = rh_send(addresses, values, 3, "L11C");
	}
out:
	if (error) {
		printf("rpmh: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * The same PMIC5 LDO vote for any LDO (the WCN3990's rails: Wi-Fi died after a minute or two without the host
 * owning them): voltage, HPM, enable. Names are cmd-db's ("ldoc1", "ldoc2", "ldoc10", "ldoc11", ...).
 */
int
hakios_rpmh_vreg_set(const char *res, unsigned mv)
{
	int error = EIO;
	uint32_t address = 0;

	if (!res || strncmp(res, "ldo", 3) || mv < 500 || mv > 3400) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (rh_poisoned) {
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, RH_VRM, &address);
	}
	if (!error) {
		const uint32_t addresses[3] = {address, address + 8, address + 4};
		const uint32_t values[3] = {mv, 7, 1};

		error = rh_send(addresses, values, 3, res);
	}
out:
	printf("rpmh: %s %u mV: %s (errno %d)\n", res, mv, error ? "FAILED" : "on", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* the opposite: just the enable word at +4 set to 0 (the WCN3990's rails are power cycled before a modem restart) */
int
hakios_rpmh_vreg_off(const char *res)
{
	int error = EIO;
	uint32_t address = 0;

	if (!res || strncmp(res, "ldo", 3)) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (rh_poisoned) {
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, RH_VRM, &address);
	}
	if (!error) {
		const uint32_t addresses[1] = {address + 4};
		const uint32_t values[1] = {0};

		error = rh_send(addresses, values, 1, res);
	}
out:
	printf("rpmh: %s off: %s (errno %d)\n", res, error ? "FAILED" : "done", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* a clk-rpmh VRM clock (the WCN3990's RF reference clock "rfclka2"): value 1 at the resource's address + 4 */
int
hakios_rpmh_rfclk_enable(const char *res)
{
	int error = EIO;
	uint32_t address = 0;

	if (!res || strncmp(res, "rfclk", 5)) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (rh_poisoned) {
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, RH_VRM, &address);
	}
	if (!error) {
		const uint32_t addresses[1] = {address + 4};
		const uint32_t values[1] = {1};

		error = rh_send(addresses, values, 1, res);
	}
out:
	printf("rpmh: clock %s: %s (errno %d)\n", res, error ? "FAILED" : "on", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * Rail (ARC) votes, as Linux's rpmhpd does for a remote processor's power domains (qcom_q6v5_pas
 * adsp_pds_enable): the resource's cmd-db address gets the level (the "vlvl" of the resource: 64
 * low SVS, 128 SVS, 192 SVS L1, 256 nominal, ...). Up to three resources in one ACTIVE request.
 */
static const char *const rail_names[] = { "cx.lvl", "mx.lvl", "lcx.lvl", "lmx.lvl", "mss.lvl", "gfx.lvl", "xo.lvl" };
#define RAILS   (sizeof(rail_names) / sizeof(rail_names[0]))
static int rail_sent[RAILS] = { -1, -1, -1, -1, -1, -1, -1 };   /* the last word sent for each; -1: none */
/*
 * kern.hakios.rail_places=1: a level is sent as its place in the rail's list, as Linux and the vendor do. 0: the level's
 * number itself (384), as this did until 12-23: no place in any list, and RPMh takes it for 0 (kern.hakios.rails). The
 * remote processors' start votes then asked for nothing, and cx lost the nominal level the boot loader had left.
 */
static int rail_places = 1;
static void rail_handover_soon(void);

int
hakios_rpmh_arc_votes(const char *const *res, const uint32_t *level, unsigned n)
{
	uint32_t addresses[3], words[3];
	int error;

	if (n == 0 || n > 3) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	error = EIO;
	if (rh_poisoned) {
		printf("rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	for (unsigned i = 0; !error && i < n; i++) {
		error = rh_lookup(res[i], RH_ARC, &addresses[i]);
		words[i] = level[i];
		if (!error && rail_places) {
			uint16_t levels[16];
			const unsigned count = rh_levels(res[i], levels);

			for (words[i] = 0; words[i] + 1 < count && levels[words[i]] < level[i]; words[i]++) {
			}
			error = count == 0 ? ENODEV : 0;
		}
	}
	if (!error) {
		error = rh_send(addresses, words, n, "rail levels");
	}
	for (unsigned i = 0; !error && i < n; i++) {
		for (unsigned r = 0; r < RAILS; r++) {
			if (strcmp(res[i], rail_names[r]) == 0) {
				rail_sent[r] = (int)words[i];
			}
		}
	}
out:
	printf("rpmh: rail votes (%s %u, ...): %s (errno %d)\n", res[0], level[0], error ? "FAILED" : "ok", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	if (!error && level[0] > 256u) {
		rail_handover_soon();   /* a remote processor's start: given back once it has had the time */
	}
	return error;
}

#define BCM_COMMIT      (1u << 30)
#define BCM_VALID       (1u << 29)
#define BCM_VOTE(x, y)  (BCM_COMMIT | BCM_VALID | ((uint32_t)(x) & 0x3fffu) << 14 | ((uint32_t)(y) & 0x3fffu))
#define BCM_ACV_APPS    8u

static int ddr_voted;           /* the last memory vote sent (kern.hakios.ddr_vote) */
extern void (*hakios_sleep_memory)(bool asleep);        /* osfmk/arm64/psci_smp.c */
extern void sm7150_ufs_clocks_setup(void);              /* sleep_stats.c */
#define DDR_VOTE_ASLEEP 100u    /* what the modem, the storage's core and the sleeping processor ran on (2026-12-23) */

extern uint32_t hakios_sleep_ddr_least;
uint32_t hakios_sleep_ddr_least;        /* who works on in the sleep and needs more than that (sm7150_mpss.c: Wi-Fi that is to wake us) */

/*
 * For the system's sleep, by its last processor with interrupts off: the vote down to DDR_VOTE_ASLEEP, and after it back
 * to what it was. A thread stopped inside RPMh keeps rh_lock: then neither is sent, nothing was lowered.
 */
static void
ddr_vote_sleep(bool asleep)
{
	static int before;

	if (asleep) {
		const uint32_t least = MAX(DDR_VOTE_ASLEEP, hakios_sleep_ddr_least);
		int was = ddr_voted;

		before = was > (int)least && hakios_rpmh_ddr_vote(least, true) == 0 ? was : 0;
	} else if (before != 0) {
		int error = EIO;

		for (int tries = 0; tries < 5 && error != 0; tries++) {
			error = hakios_rpmh_ddr_vote((uint32_t)before, true);
		}
		if (error != 0) {
			printf("rpmh: the memory's vote did not come back after the sleep: %d\n", error);
		}
		before = 0;
	}
}

/*
 * The memory bandwidth vote: `vote` (1..16383, in the BCMs' own units; 16383 the most) as average and
 * peak on MC0 and SH0, and ACV's bit for the application processor. send=false only looks the BCMs up
 * in cmd-db and says where they are.
 */
int
hakios_rpmh_ddr_vote(uint32_t vote, bool send)
{
	uint32_t mc0 = 0, sh0 = 0, acv = 0;
	int error;

	if (vote == 0 || vote > 0x3fffu) {
		return EINVAL;
	}
	/*
	 * Boot-arg ddr_cap=N: no vote above N. The GPU and the audio DSP both vote the most there is (0x3fff) as they start and
	 * leave it: the memory then runs at its top clock all the time, the battery's biggest suspect (the phone drew about
	 * 600 mA idle, screen off or on, 2026-11-19). A test of what the memory costs and what the screen loses with less.
	 */
	{
		uint32_t cap = 0;

		if (PE_parse_boot_argn("ddr_cap", &cap, sizeof(cap)) && cap >= 1 && cap < vote) {
			printf("rpmh: DDR vote %u capped at %u (ddr_cap)\n", vote, cap);
			vote = cap;
		}
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	error = EIO;
	if (rh_poisoned) {
		printf("rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup("MC0", RH_BCM, &mc0);
	}
	if (!error) {
		error = rh_lookup("SH0", RH_BCM, &sh0);
	}
	if (!error) {
		error = rh_lookup("ACV", RH_BCM, &acv);
	}
	if (!error && send) {
		ddr_voted = (int)vote;
		hakios_sleep_memory = ddr_vote_sleep;
		sm7150_ufs_clocks_setup();
		const uint32_t addresses[3] = {mc0, sh0, acv};
		const uint32_t values[3] = {BCM_VOTE(vote, vote), BCM_VOTE(vote, vote), BCM_VOTE(0, BCM_ACV_APPS)};
		error = rh_send(addresses, values, 3, "DDR bandwidth");
	}
out:
	printf("rpmh: DDR bandwidth %s %u on MC0 %#x, SH0 %#x, ACV %#x: %s (errno %d)\n",
	    send ? "vote" : "look-up for a vote of", vote, mc0, sh0, acv, error ? "FAILED" : "ok", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}
/*
 * The crypto engine's path to memory, which TrustZone uses for the PAS calls (zap shader): linux
 * qcom_scm.c votes it around every one (qcom_scm_bw_enable: icc_set_bw(path, 0, UINT_MAX) on the
 * sm7150.dtsi scm "interconnects", MASTER_CRYPTO_CORE_0 -> SLAVE_EBI_CH0). In sm7150.c that path's
 * BCMs are CE0 (qxm_crypto), SN11 (the aggre2 NoC to the system NoC), SN0 (to the GEM NoC), then
 * SH0, MC0 and ACV, which hakios_rpmh_ddr_vote() votes. Without it, our PAS_MEM_SETUP came back
 * -3145798 while the same call works for Linux.
 */
int
hakios_rpmh_crypto_vote(uint32_t vote)
{
	uint32_t ce0 = 0, sn11 = 0, sn0 = 0;
	int error;

	if (vote == 0 || vote > 0x3fffu) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	error = EIO;
	if (rh_poisoned) {
		printf("rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup("CE0", RH_BCM, &ce0);
	}
	if (!error) {
		error = rh_lookup("SN11", RH_BCM, &sn11);
	}
	if (!error) {
		error = rh_lookup("SN0", RH_BCM, &sn0);
	}
	if (!error) {
		const uint32_t addresses[3] = {ce0, sn11, sn0};
		const uint32_t values[3] = {BCM_VOTE(vote, vote), BCM_VOTE(vote, vote), BCM_VOTE(vote, vote)};
		error = rh_send(addresses, values, 3, "crypto bandwidth");
	}
out:
	printf("rpmh: crypto bandwidth vote %u on CE0 %#x, SN11 %#x, SN0 %#x: %s (errno %d)\n", vote, ce0, sn11, sn0,
	    error ? "FAILED" : "ok", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * A bandwidth vote on named BCMs (the video engine's MM2 and MM3): `vote` (0..16383, the BCMs' own units) as average and
 * peak on each; 0 takes the vote back (commit, not valid: Linux tcs_cmd_gen with x = y = 0). Never an ARC (MX, CX):
 * those are hakios_rpmh_arc_votes(), and a wrong one of them resets the phone.
 */
int
hakios_rpmh_bcm_votes(const char *const *names, unsigned n, uint32_t vote)
{
	uint32_t addresses[4] = {0}, values[4];
	int error;

	if (n == 0 || n > 4 || vote > 0x3fffu) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	error = EIO;
	if (rh_poisoned) {
		printf("rpmh: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	for (unsigned i = 0; i < n && !error; i++) {
		error = rh_lookup(names[i], RH_BCM, &addresses[i]);
		values[i] = vote ? BCM_VOTE(vote, vote) : BCM_COMMIT;
	}
	if (!error) {
		error = rh_send(addresses, values, n, "BCM bandwidth");
	}
out:
	printf("rpmh: bandwidth vote %u on %s%s%s: %s (errno %d)\n", vote, names[0], n > 1 ? " and " : "", n > 1 ? names[1] : "",
	    error ? "FAILED" : "ok", error);
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/*
 * Boot-arg rail_release=S: S seconds after boot the votes made for the remote processors' start dropped, as Linux drops
 * its proxy votes once a remote processor has handed over (qcom_q6v5 handover): cx and mss (the modem, TURBO 384),
 * lcx and lmx (the audio DSP, 384) and the crypto engine's path (CE0, SN11, SN0, for the PAS calls). cx is not dropped
 * to nothing but to CX_AWAKE: the storage's, USB's and the serial engines' clocks run at rates the vendor's clock driver
 * holds cx nominal for (gcc-sdmmagpie.c, VDD_NOMINAL), which is also what the boot loader leaves. Without the boot-arg:
 * RAIL_HANDOVER_S after the last start vote, a restart of the modem's included (the vendor's proxy timeout is 10 s).
 */
#define CX_AWAKE                256u
#define RAIL_HANDOVER_S         30u
#include <kern/thread_call.h>
#include <kern/startup.h>

static thread_call_t rail_release_call;

static void
rail_release(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static const char *const modem[2] = { "cx.lvl", "mss.lvl" }, *const dsp[2] = { "lcx.lvl", "lmx.lvl" };
	static const uint32_t none[2] = { 0, 0 }, awake[2] = { CX_AWAKE, 0 };
	uint32_t addresses[3] = { 0, 0, 0 }, values[3];
	int error = 0;

	for (int tries = 0; tries < 20; tries++) {
		if ((error = hakios_rpmh_arc_votes(modem, awake, 2)) != EBUSY) {
			break;
		}
		delay_for_interval(50, NSEC_PER_MSEC);
	}
	printf("rpmh: rail_release: the modem's rails given back (cx to %u, mss): %d\n", CX_AWAKE, error);
	for (int tries = 0; tries < 20; tries++) {
		if ((error = hakios_rpmh_arc_votes(dsp, none, 2)) != EBUSY) {
			break;
		}
		delay_for_interval(50, NSEC_PER_MSEC);
	}
	printf("rpmh: rail_release: the audio DSP's rails (lcx, lmx) given back: %d\n", error);
	/* and mx (the memories' rail), which the boot loaders may have voted on this channel and nothing here ever set */
	{
		uint32_t mx_none = 0;
		uint32_t release_mx = 0;

		if (PE_parse_boot_argn("rail_release_mx", &release_mx, sizeof(release_mx)) && release_mx) {
			static const char *const mx[1] = { "mx.lvl" };

			error = hakios_rpmh_arc_votes(mx, &mx_none, 1);
			printf("rpmh: rail_release: mx given back: %d\n", error);
		}
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		printf("rpmh: rail_release: busy, the crypto path left as it is\n");
		return;
	}
	error = rh_poisoned ? EIO : rh_map();
	if (!error) {
		error = rh_lookup("CE0", RH_BCM, &addresses[0]);
	}
	if (!error) {
		error = rh_lookup("SN11", RH_BCM, &addresses[1]);
	}
	if (!error) {
		error = rh_lookup("SN0", RH_BCM, &addresses[2]);
	}
	if (!error) {
		values[0] = values[1] = values[2] = BCM_VOTE(0, 0);
		error = rh_send(addresses, values, 3, "crypto path released");
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	printf("rpmh: rail_release: the crypto engine's path given back: %d\n", error);
}

static void
rail_handover_soon(void)
{
	uint64_t deadline;

	if (rail_release_call == NULL) {
		return;                 /* (rail_handover=0) */
	}
	clock_interval_to_deadline(RAIL_HANDOVER_S, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(rail_release_call, deadline);
}

/*
 * The same two by hand on a running phone, to measure what they cost (kern.hakios.bat_measure): kern.hakios.ddr_vote
 * (1 to 16383, the memory's bandwidth vote) and kern.hakios.rail_release (1: the start votes dropped now, 0: the rails' made again). Root only.
 */
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <kern/kalloc.h>

static int
ddr_vote_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	int value = ddr_voted, changed = 0, error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	return value < 1 || value > 0x3fff ? EINVAL : hakios_rpmh_ddr_vote((uint32_t)value, true);
}

static int
rail_release_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	static int released;
	int value = released, changed = 0, error = sysctl_io_number(req, value, sizeof(value), &value, &changed);

	if (error != 0 || !changed) {
		return error;
	}
	if (value == 1) {
		rail_release(NULL, NULL);
	} else if (value == 0 && released) {
		/* the rails up again as the starts voted them (to compare; the crypto path only a PAS call needs, which votes it) */
		static const char *const rails[4] = { "cx.lvl", "mss.lvl", "lcx.lvl", "lmx.lvl" };
		static const uint32_t top[2] = { 384, 384 };

		if ((error = hakios_rpmh_arc_votes(rails, top, 2)) != 0 || (error = hakios_rpmh_arc_votes(rails + 2, top, 2)) != 0) {
			return error;
		}
	} else {
		return EINVAL;
	}
	released = value;
	return 0;
}

/* the bus clock managers this side has a vote on, as RPMh answers (up to BUS_VOTES of them) */
#define BUS_VOTES       32u
struct bus_vote {
	uint32_t id[2], address, word;
};

static int
rh_bus_votes(struct bus_vote *found, unsigned *n)
{
	*n = 0;
	for (unsigned i = 0; i < 8; i++) {
		const uint32_t h = 8u + 16u * i;

		if (rh_db16(h) != RH_BCM) {
			continue;
		}
		for (unsigned j = 0; j < rh_db16(h + 6); j++) {
			const uint32_t e = RH_DB_HEADER + rh_db16(h + 2) + RH_DB_ENTRY * j;
			uint32_t address, answer = 0;
			int error;

			if (!rh_range(e, RH_DB_ENTRY)) {
				return EIO;
			}
			address = rh_read(rh_db, e + 16);
			if (address >> 16 != RH_BCM || (address & 3u)) {
				continue;
			}
			if ((error = rh_transfer(&address, &answer, &answer, 1, "a look")) != 0) {
				printf("rpmh: no answer to the read of %#x\n", address);
				return error;
			}
			if (answer != 0 && *n < BUS_VOTES) {
				found[(*n)++] = (struct bus_vote){ { rh_read(rh_db, e), rh_read(rh_db, e + 4) }, address, answer };
			}
		}
	}
	return 0;
}

/*
 * What the RSC sends by itself as the last processor goes down (its sleep sets, command sets 2-4) and before the first is
 * back (5-7, wake): the votes this side holds, dropped and made again (vendor rpmh.c rpmh_flush(); the sleep's without an
 * answer asked for, the wake's with). kern.hakios.sleep_drop says which: 1 cx, 2 mx, 4 the crystal (xo), 8 the memory's
 * and its hub's bandwidth; 16, a test: mx comes back a
 * step higher; 32 every bus vote there is. What comes back is what RPMh says there is, asked just before; the memory's, ddr_voted. By the
 * last processor up, interrupts off; with nothing written the chip's votes simply stay.
 */
#define RH_SLEEP_SET    2u
#define RH_WAKE_SET     5u
#define RH_SLEEP_WRITE  (8u | (1u << 16))
static int sleep_drop;
static uint32_t sleep_sets_written, sleep_sets_failed;

static bool
rh_set_write(unsigned set, uint32_t msgid, const uint32_t *addresses, const uint32_t *values, unsigned n)
{
	const uint32_t b = set * RH_TCS_STRIDE, mask = (1u << n) - 1u;

	if (!rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return false;
	}
	for (unsigned c = 0; c < n; c++) {
		const uint32_t cmd = b + c * RH_CMD_STRIDE;

		if (!rh_sync(cmd + RH_MSGID, msgid) || !rh_sync(cmd + RH_ADDR, addresses[c]) || !rh_sync(cmd + RH_DATA, values[c])) {
			return false;
		}
	}
	return rh_sync(b + RH_ENABLE, mask);
}

/* (the sleep's first: one without its wake must never be there) */
static bool
rh_sets_off(void)
{
	bool off = true;

	for (unsigned t = RH_SLEEP_SET; t < RH_NORMAL_N; t++) {
		off &= rh_sync(t * RH_TCS_STRIDE + RH_ENABLE, 0);
	}
	return off;
}

int
hakios_rpmh_sleep_sets(bool on)
{
	static const char *const rails[3] = { "cx.lvl", "mx.lvl", "xo.lvl" }, *const buses[3] = { "MC0", "SH0", "ACV" };
	uint32_t addresses[6], asleep[6], awake[6];
	unsigned n = 0;
	int error = 0;

	if (on && sleep_drop == 0) {
		return 0;
	}
	if (rh_tcs == 0 || __atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	if (!on) {
		error = rh_sets_off() ? 0 : EIO;
		goto out;
	}
	error = rh_poisoned ? EIO : 0;
	for (unsigned r = 0; r < 3 && !error; r++) {
		if (sleep_drop & (1 << r)) {
			awake[n] = 0;
			error = rh_lookup(rails[r], RH_ARC, &addresses[n]);
			if (!error) {
				error = rh_transfer(&addresses[n], &awake[n], &awake[n], 1, rails[r]);
			}
			if (!error && awake[n] > 15) {
				error = EIO;
			}
			if (r == 1 && (sleep_drop & 16) && awake[n] == 3) {
				awake[n] = 4;   /* (a step up on this rail's list, its last: seen in kern.hakios.rails after, the sets were sent) */
			}
			asleep[n++] = 0;
		}
	}
	for (unsigned r = 0; r < 3 && !error && (sleep_drop & 8) && ddr_voted > 0; r++) {
		error = rh_lookup(buses[r], RH_BCM, &addresses[n]);
		awake[n] = r == 2 ? BCM_VOTE(0, BCM_ACV_APPS) : BCM_VOTE(ddr_voted, ddr_voted);
		asleep[n++] = BCM_COMMIT;
	}
	/*
	 * 32: every bus vote there is, in the second and third sets, as they were on waking. Only if RPMh's answer is a vote's
	 * own form: the memory's is known here, and has to be in it.
	 */
	if (!error && (sleep_drop & 32)) {
		static struct bus_vote buses_now[BUS_VOTES];
		uint32_t to[BUS_VOTES], down[BUS_VOTES], up[BUS_VOTES];
		unsigned m = 0;
		bool known = false;

		error = rh_bus_votes(buses_now, &m);
		for (unsigned k = 0; k < m; k++) {
			to[k] = buses_now[k].address;
			down[k] = BCM_COMMIT;
			up[k] = BCM_COMMIT | BCM_VALID | (buses_now[k].word & 0x0fffffffu);
			known |= ddr_voted > 0 && buses_now[k].id[0] == 0x0030434du /* "MC0" */ &&
			    up[k] == (uint32_t)BCM_VOTE(ddr_voted, ddr_voted);
		}
		if (!error && !known) {
			error = ENOTSUP;
		}
		for (unsigned t = 0; !error && t * 16 < m; t++) {
			const unsigned some = MIN(m - t * 16, 16u);

			if (!rh_set_write(RH_WAKE_SET + 1 + t, RH_WRITE_ACK, to + t * 16, up + t * 16, some) ||
			    !rh_set_write(RH_SLEEP_SET + 1 + t, RH_SLEEP_WRITE, to + t * 16, down + t * 16, some)) {
				error = EIO;
			}
		}
		if (error) {
			(void)rh_sets_off();
		}
	}
	if (!error && n != 0) {
		if (!rh_set_write(RH_WAKE_SET, RH_WRITE_ACK, addresses, awake, n) ||
		    !rh_set_write(RH_SLEEP_SET, RH_SLEEP_WRITE, addresses, asleep, n)) {
			(void)rh_sets_off();
			error = EIO;
		}
	}
out:
	if (on) {
		*(error ? &sleep_sets_failed : &sleep_sets_written) += 1;
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

/* kern.hakios.rails: each rail's levels, what was last sent for it, and what RPMh answers when asked. For looking; root only. */
static int
rails_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	const size_t size = 2048;
	size_t at = 0;
	char *text;
	int error;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, size);
	}
	if ((text = kalloc_data(size, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	for (unsigned r = 0; r < RAILS; r++) {
		uint32_t address = 0, answer = 0;
		uint16_t levels[16];
		unsigned count = 0;

		if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
			kfree_data(text, size);
			return EBUSY;
		}
		error = rh_poisoned ? EIO : rh_map();
		if (!error) {
			error = rh_lookup(rail_names[r], RH_ARC, &address);
		}
		if (!error) {
			count = rh_levels(rail_names[r], levels);
			error = rh_transfer(&address, &answer, &answer, 1, rail_names[r]);
		}
		__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
		at += (size_t)scnprintf(text + at, size - at, "%s %#x: sent %d, RPMh says %#x (errno %d); levels", rail_names[r], address,
		    rail_sent[r], answer, error);
		for (unsigned l = 0; l < count; l++) {
			at += (size_t)scnprintf(text + at, size - at, " %u", levels[l]);
		}
		at += (size_t)scnprintf(text + at, size - at, "\n");
	}
	at += (size_t)scnprintf(text + at, size - at, "sleep sets: written %u times, failed %u\n", sleep_sets_written, sleep_sets_failed);
	error = SYSCTL_OUT(req, text, at + 1);
	kfree_data(text, size);
	return error;
}

/*
 * kern.hakios.votes: the bus clock managers of RPMh's list with a vote of ours, as RPMh answers: the boot loaders', and
 * what nobody gave back. Not the clock buffers (VRM): RPMh never answered the read of one's enable word (0x45b04, Pixel
 * 4a, 2026-12-23), no vote after it went through, and the modem crashed.
 */
static int
votes_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2, oidp)
	const size_t size = 4096;
	size_t at = 0;
	struct bus_vote *found;
	unsigned n = 0;
	char *text;
	int error;

	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->oldptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, NULL, size);
	}
	if ((text = kalloc_data(size, Z_WAITOK | Z_ZERO)) == NULL) {
		return ENOMEM;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		kfree_data(text, size);
		return EBUSY;
	}
	found = (struct bus_vote *)(void *)(text + size - sizeof(*found) * BUS_VOTES);
	error = rh_poisoned ? EIO : rh_map();
	if (!error) {
		error = rh_bus_votes(found, &n);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	for (unsigned k = 0; k < n; k++) {
		at += (size_t)scnprintf(text + at, size - sizeof(*found) * BUS_VOTES - at, "%.8s %#x: %#x\n", (const char *)found[k].id, found[k].address, found[k].word);
	}
	at += (size_t)scnprintf(text + at, size - sizeof(*found) * BUS_VOTES - at, "%u of them; errno %d; the memory's last vote %d\n", n, error, ddr_voted);
	error = SYSCTL_OUT(req, text, at + 1);
	kfree_data(text, size);
	return error;
}
SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, votes_sysctl, "A",
    "the bus and clock buffer votes of this side that RPMh holds");
SYSCTL_PROC(_kern_hakios, OID_AUTO, rails, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, rails_sysctl, "A",
    "the power rails' levels, votes and what RPMh says of them");
SYSCTL_INT(_kern_hakios, OID_AUTO, sleep_drop, CTLFLAG_RW | CTLFLAG_LOCKED, &sleep_drop, 0,
    "votes dropped while the chip sleeps (sleep_deep 1090528068): 1 cx, 2 mx, 4 xo, 8 memory; 16 a test: mx back a step higher; 32 every bus");
SYSCTL_INT(_kern_hakios, OID_AUTO, rail_places, CTLFLAG_RW | CTLFLAG_LOCKED, &rail_places, 0,
    "1: rail votes sent as the level's place in the rail's list");
SYSCTL_PROC(_kern_hakios, OID_AUTO, ddr_vote, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, ddr_vote_sysctl, "I",
    "the memory bandwidth vote (1 to 16383)");
SYSCTL_PROC(_kern_hakios, OID_AUTO, rail_release, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, rail_release_sysctl, "I",
    "1: the remote processors' start votes dropped");

/*
 * Boot-arg bcm_zero=NAME,NAME,...: at 150 s our channel's vote on those BCMs set to nothing (average and peak 0), as
 * Linux's interconnect does at the end of boot (sync_state) with every path no driver claimed: the boot loaders' votes
 * otherwise stay. A test, one group at a time (the system and config NoCs, the storage's path and QUP are not for it).
 */
static thread_call_t bcm_zero_call;
static char bcm_zero_names[96];

static void
bcm_zero(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	char *name = bcm_zero_names, *comma;

	while (name && *name) {
		uint32_t address = 0, value = BCM_VOTE(0, 0);
		int error;

		comma = strchr(name, ',');
		if (comma) {
			*comma = 0;
		}
		if (strncmp(name, "SN", 2) == 0 || strncmp(name, "CN", 2) == 0 || strncmp(name, "QUP", 3) == 0 ||
		    strncmp(name, "ACV", 3) == 0) {
			printf("rpmh: bcm_zero: %s is not for this test\n", name);
		} else if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
			printf("rpmh: bcm_zero: busy at %s\n", name);
		} else {
			error = rh_poisoned ? EIO : rh_map();
			if (!error) {
				error = rh_lookup(name, RH_BCM, &address);
			}
			if (!error) {
				error = rh_send(&address, &value, 1, "bcm_zero");
			}
			__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
			printf("rpmh: bcm_zero: %s (%#x) to nothing: %d\n", name, address, error);
		}
		name = comma ? comma + 1 : NULL;
	}
}

/* Boot-arg rpmh_list=1: the names and addresses of cmd-db's bus clock managers (BCMs), at 95 s. Reads only. */
static thread_call_t rpmh_list_call;

static void
rpmh_list(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	char line[512];
	size_t at = 0;

	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		printf("rpmh: rpmh_list: busy\n");
		return;
	}
	if (rh_poisoned || rh_map() != 0) {
		__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
		return;
	}
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);

		if (!slave) {
			break;
		}
		if (slave != RH_BCM) {
			continue;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		unsigned count = rh_db16(h + 6);

		for (unsigned j = 0; j < count && j < 128; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j, k[2] = { rh_read(rh_db, e), rh_read(rh_db, e + 4) };
			char name[9];

			for (unsigned b = 0; b < 8; b++) {
				name[b] = (char)(k[b / 4] >> (8 * (b % 4)));
			}
			name[8] = 0;
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %s=%#x", name, rh_read(rh_db, e + 16));
			if (at > 400) {
				printf("rpmh: BCMs:%s\n", line);
				at = 0;
			}
		}
	}
	if (at) {
		printf("rpmh: BCMs:%s\n", line);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
}

__startup_func
static void
rail_release_init(void)
{
	uint32_t seconds = 0, list = 0, handover = 1;
	uint64_t deadline;

	if (PE_parse_boot_arg_str("bcm_zero", bcm_zero_names, sizeof(bcm_zero_names)) && bcm_zero_names[0]) {
		bcm_zero_call = thread_call_allocate(bcm_zero, NULL);
		clock_interval_to_deadline(150, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(bcm_zero_call, deadline);
	}
	if (PE_parse_boot_argn("rpmh_list", &list, sizeof(list)) && list) {
		rpmh_list_call = thread_call_allocate(rpmh_list, NULL);
		clock_interval_to_deadline(95, NSEC_PER_SEC, &deadline);
		thread_call_enter_delayed(rpmh_list_call, deadline);
	}

	if (!PE_parse_boot_argn("rail_handover", &handover, sizeof(handover)) || handover != 0) {
		rail_release_call = thread_call_allocate(rail_release, NULL);
	}
	if (!PE_parse_boot_argn("rail_release", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	if (rail_release_call == NULL) {
		rail_release_call = thread_call_allocate(rail_release, NULL);
	}
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(rail_release_call, deadline);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, rail_release_init);
